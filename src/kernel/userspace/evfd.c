#include "ksys.h"
#include "fs/file.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"
#include "mem/kheap.h"
#include "kabi.h"

#ifndef EAGAIN
#define EAGAIN 11
#endif
#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK  04000
#define EFD_CLOEXEC   02000000
#define EV_MAX        0xFFFFFFFFFFFFFFFEull

struct evfd { uint64_t count; int semaphore; };

static int ev_read(struct file *f, void *buf, uint32_t n)
{
    struct evfd *e = f->priv;
    if (n < 8) return -EINVAL;
    for (;;) {
        if (e->count) {
            uint64_t v = e->semaphore ? 1 : e->count;
            e->count -= v;
            ((uint32_t *)buf)[0] = (uint32_t)v;
            ((uint32_t *)buf)[1] = (uint32_t)(v >> 32);
            proc_wakeup((char *)e + 1);                          // writers: there is room again
            return 8;
        }
        if (f->flags & EFD_NONBLOCK) return -EAGAIN;
        proc_sleep_on(e);                                        // readers wait on e, writers on e+1
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

static int ev_write(struct file *f, const void *buf, uint32_t n)
{
    struct evfd *e = f->priv;
    if (n < 8) return -EINVAL;
    uint64_t v = ((const uint32_t *)buf)[0] | ((uint64_t)((const uint32_t *)buf)[1] << 32);
    if (v == 0xFFFFFFFFFFFFFFFFull) return -EINVAL;
    for (;;) {
        if (v <= EV_MAX - e->count) { e->count += v; proc_wakeup(e); return 8; }
        if (f->flags & EFD_NONBLOCK) return -EAGAIN;
        proc_sleep_on((char *)e + 1);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

static uint32_t ev_poll(struct file *f)
{
    struct evfd *e = f->priv;
    return (e->count ? POLLIN : 0) | (e->count < EV_MAX ? POLLOUT : 0);
}

static void ev_close(struct file *f) { kfree(f->priv); }

static const struct file_ops ev_ops = { .read = ev_read, .write = ev_write, .close = ev_close, .poll = ev_poll };

int sys_eventfd2(uint32_t init, uint32_t flags)
{
    if (flags & ~(uint32_t)(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    struct evfd *e = kzalloc(sizeof *e);
    if (!e) return -ENOMEM;
    e->count = init;
    e->semaphore = (flags & EFD_SEMAPHORE) != 0;
    struct file *f = file_alloc(F_EVENT);
    if (!f) { kfree(e); return -ENOMEM; }
    f->ops = &ev_ops;
    f->priv = e;
    f->flags = 2 | (flags & EFD_NONBLOCK);                       // O_RDWR
    int fd = fd_alloc(f, 0, (flags & EFD_CLOEXEC) != 0);
    if (fd < 0) file_put(f);
    return fd;
}