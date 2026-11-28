#include "fs/file.h"
#include "mem/kheap.h"
#include "userspace/ksignal.h"
#include "kabi.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"

#define PIPE_SIZE   4096
#define PIPE_ATOMIC 4096                 // writes up to this size are never split
#define O_NONBLOCK  04000
#define EAGAIN      11

struct pipe {
    uint8_t  buf[PIPE_SIZE];
    uint32_t head, tail, count;
    int readers, writers;                // open file objects per end
};

static int pipe_read(struct file *f, void *vbuf, uint32_t n)
{
    struct pipe *p = f->priv;
    uint8_t *buf = vbuf;
    if (n == 0) return 0;

    for (;;) {
        if (p->count > 0) {
            uint32_t got = 0;
            while (got < n && p->count > 0) {
                buf[got++] = p->buf[p->tail];
                p->tail = (p->tail + 1) % PIPE_SIZE;
                p->count--;
            }
            proc_wakeup(p);                                  // there is room now: wake blocked writers
            return (int)got;
        }
        if (p->writers == 0) return 0;                       // nobody can ever write again: EOF
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        if (signal_pending(current)) return -ERESTARTSYS;
        proc_sleep_on(p);
    }
}

static int pipe_write(struct file *f, const void *vbuf, uint32_t n)
{
    struct pipe *p = f->priv;
    const uint8_t *buf = vbuf;
    uint32_t done = 0;
    if (n == 0) return 0;

    while (done < n) {
        if (p->readers == 0) { sig_send(current, SIGPIPE); return done ? (int)done : -EPIPE; }                 // SIGPIPE: default action is to terminate
        uint32_t room = PIPE_SIZE - p->count;
        uint32_t need = (n <= PIPE_ATOMIC) ? n - done : 1;   // small writes wait until they fit entirely
        if (room < need) {
            if (f->flags & O_NONBLOCK) return done ? (int)done : -EAGAIN;
            proc_sleep_on(p);
            if (signal_pending(current)) return done ? (int)done : -ERESTARTSYS;
            continue;
        }
        while (done < n && p->count < PIPE_SIZE) {
            p->buf[p->head] = buf[done++];
            p->head = (p->head + 1) % PIPE_SIZE;
            p->count++;
        }
        proc_wakeup(p);                                      // data for blocked readers
    }
    return (int)done;
}

static int pipe_ioctl(struct file *f, uint32_t cmd, uint32_t arg)
{
    if (cmd == 0x541B) {                                     // FIONREAD
        if (!uok_w((void *)arg, 4)) return -14;
        *(int *)arg = (int)((struct pipe *)f->priv)->count;
        return 0;
    }
    return -25;                                              // ENOTTY
}

static void pipe_close_r(struct file *f)
{
    struct pipe *p = f->priv;
    p->readers--;
    proc_wakeup(p);                                          // blocked writers must notice "no readers"
    if (!p->readers && !p->writers) kfree(p);
}

static void pipe_close_w(struct file *f)
{
    struct pipe *p = f->priv;
    p->writers--;
    proc_wakeup(p);                                          // blocked readers must notice EOF
    if (!p->readers && !p->writers) kfree(p);
}

static uint32_t pipe_poll_r(struct file *f)
{
    struct pipe *p = f->priv;
    return (p->count ? POLLIN : 0) | (p->writers ? 0 : POLLHUP);
}
static uint32_t pipe_poll_w(struct file *f)
{
    struct pipe *p = f->priv;
    return (p->count < PIPE_SIZE ? POLLOUT : 0) | (p->readers ? 0 : POLLERR);
}

static const struct file_ops pipe_read_ops  = { .read  = pipe_read,  .ioctl = pipe_ioctl, .close = pipe_close_r, .poll = pipe_poll_r };
static const struct file_ops pipe_write_ops = { .write = pipe_write, .ioctl = pipe_ioctl, .close = pipe_close_w, .poll = pipe_poll_w };

int pipe_create(struct file **rf, struct file **wf)
{
    struct pipe *p = kzalloc(sizeof *p);
    if (!p) return -12;
    struct file *r = file_alloc(F_PIPE), *w = file_alloc(F_PIPE);
    if (!r || !w) { if (r) kfree(r); if (w) kfree(w); kfree(p); return -12; }

    p->readers = p->writers = 1;
    r->priv = w->priv = p;
    r->ops = &pipe_read_ops;   r->flags = 0;                 // O_RDONLY
    w->ops = &pipe_write_ops;  w->flags = 1;                 // O_WRONLY
    *rf = r; *wf = w;
    return 0;
}