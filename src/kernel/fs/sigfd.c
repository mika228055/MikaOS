#include "ksys.h"
#include "fs/file.h"
#include "userspace/proc.h"
#include "userspace/ksignal.h"
#include "fs/uaccess.h"
#include "mem/kheap.h"
#include "kabi.h"

#define SFD_NONBLOCK 04000
#define SFD_CLOEXEC  02000000
#define STOPKILL ((1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1)))

struct sigfd { struct ksigset mask; };
int sig_take(struct process *p, const struct ksigset *m);
int sig_pending_in(const struct process *p, const struct ksigset *m);

static int sf_read(struct file *f, void *buf, uint32_t n)
{
    struct sigfd *s = f->priv;
    if (n < 128) return -EINVAL;                                    // one struct signalfd_siginfo is 128 bytes
    uint8_t *out = buf;
    for (;;) {
        uint32_t got = 0;
        int sig;
        while (n - got >= 128 && (sig = sig_take(current, &s->mask)) != 0) {      // signals of the READER, like Linux
            uint32_t *rec = (uint32_t *)(out + got);
            for (int i = 0; i < 32; i++) rec[i] = 0;
            rec[0] = (uint32_t)sig;                                 // ssi_signo; code (SI_USER) and pid stay 0
            got += 128;
        }
        if (got) return (int)got;
        if (f->flags & SFD_NONBLOCK) return -EAGAIN;
        proc_sleep_on(&current->pending);
        if (signal_pending(current)) return -ERESTARTSYS;           // an unblocked signal arrived: run its handler first
    }
}

static uint32_t sf_poll(struct file *f)
{
    struct sigfd *s = f->priv;
    return sig_pending_in(current, &s->mask) ? POLLIN : 0;
}
static void sf_close(struct file *f) { kfree(f->priv); }
static const struct file_ops sf_ops = { .read = sf_read, .close = sf_close, .poll = sf_poll };

int sys_signalfd4(int fd, const struct ksigset *umask, uint32_t size, uint32_t flags)
{
    if (flags & ~(uint32_t)(SFD_NONBLOCK | SFD_CLOEXEC)) return -EINVAL;
    if (size != 8) return -EINVAL;
    if (!uok_r(umask, sizeof *umask)) return -EFAULT;
    struct ksigset m;
    m.w[0] = umask->w[0] & ~STOPKILL;                               // SIGKILL and SIGSTOP can't be taken
    m.w[1] = umask->w[1];

    if (fd != -1) {                                                 // update the mask of an existing signalfd
        struct file *f = get_file((uint32_t)fd);
        if (!f) return -EBADF;
        if (f->type != F_SIGNAL) return -EINVAL;
        ((struct sigfd *)f->priv)->mask = m;
        return fd;
    }
    struct sigfd *s = kzalloc(sizeof *s);
    if (!s) return -ENOMEM;
    s->mask = m;
    struct file *f = file_alloc(F_SIGNAL);
    if (!f) { kfree(s); return -ENOMEM; }
    f->ops = &sf_ops;
    f->priv = s;
    f->flags = 2 | (flags & SFD_NONBLOCK);
    int nfd = fd_alloc(f, 0, (flags & SFD_CLOEXEC) != 0);
    if (nfd < 0) file_put(f);
    return nfd;
}