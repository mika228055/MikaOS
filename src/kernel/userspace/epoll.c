#include "ksys.h"
#include "fs/file.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"
#include "mem/kheap.h"
#include "net/net.h"
#include "kabi.h"

#define EP_MAX 64
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLIN      0x001u
#define EPOLLOUT     0x004u
#define EPOLLERR     0x008u
#define EPOLLHUP     0x010u
#define EPOLLRDHUP   0x2000u
#define EPOLLONESHOT 0x40000000u
#define EPOLL_CLOEXEC 02000000

struct epoll_event { uint32_t events, data_lo, data_hi; } __attribute__((packed));     // the i386 ABI packs it: 12 bytes
_Static_assert(sizeof(struct epoll_event) == 12, "epoll_event");

struct epitem { int used, disabled, fd; struct file *file; uint32_t events, data_lo, data_hi; };
struct epoll  { struct epitem it[EP_MAX]; };

static uint32_t ready(struct epitem *e)
{
    struct file *f = get_file((uint32_t)e->fd);
    if (!f || f != e->file) { e->used = 0; return 0; }                // closed, or the descriptor number was reused: forget it
    uint32_t m = file_poll(f), r = 0;
    if (m & POLLIN)  r |= EPOLLIN;
    if (m & POLLOUT) r |= EPOLLOUT;
    if (m & POLLERR) r |= EPOLLERR;
    if (m & POLLHUP) r |= EPOLLHUP | EPOLLRDHUP;
    return r & ((e->events & (EPOLLIN | EPOLLOUT | EPOLLRDHUP)) | EPOLLERR | EPOLLHUP);
}

static uint32_t ep_poll(struct file *f)
{
    struct epoll *ep = f->priv;
    for (int i = 0; i < EP_MAX; i++)
        if (ep->it[i].used && !ep->it[i].disabled && ready(&ep->it[i])) return POLLIN;
    return 0;
}

static void ep_close(struct file *f) { kfree(f->priv); }

static const struct file_ops ep_ops = { .close = ep_close, .poll = ep_poll };

int sys_epoll_create1(uint32_t flags)
{
    if (flags & ~(uint32_t)EPOLL_CLOEXEC) return -EINVAL;
    struct epoll *ep = kzalloc(sizeof *ep);
    if (!ep) return -ENOMEM;
    struct file *f = file_alloc(F_EPOLL);
    if (!f) { kfree(ep); return -ENOMEM; }
    f->ops = &ep_ops;
    f->priv = ep;
    f->flags = 2;
    int fd = fd_alloc(f, 0, (flags & EPOLL_CLOEXEC) != 0);
    if (fd < 0) file_put(f);
    return fd;
}

static struct epitem *ep_find(struct epoll *ep, int fd, struct file *file)
{
    for (int i = 0; i < EP_MAX; i++)
        if (ep->it[i].used && ep->it[i].fd == fd && ep->it[i].file == file) return &ep->it[i];
    return 0;
}

int sys_epoll_ctl(int epfd, int op, int fd, const void *uev)
{
    struct file *ef = get_file((uint32_t)epfd), *tf = get_file((uint32_t)fd);
    if (!ef || !tf) return -EBADF;
    if (ef->type != F_EPOLL || tf == ef) return -EINVAL;
    struct epoll *ep = ef->priv;

    struct epoll_event ev;
    nzero(&ev, sizeof ev);
    if (op != EPOLL_CTL_DEL) {
        if (!uok_r(uev, sizeof ev)) return -EFAULT;
        ncopy(&ev, uev, sizeof ev);
    }
    struct epitem *e = ep_find(ep, fd, tf);
    switch (op) {
    case EPOLL_CTL_ADD:
        if (e) return -EEXIST;
        for (int i = 0; i < EP_MAX; i++) {
            if (ep->it[i].used) continue;
            e = &ep->it[i];
            e->used = 1; e->disabled = 0; e->fd = fd; e->file = tf;
            e->events = ev.events; e->data_lo = ev.data_lo; e->data_hi = ev.data_hi;
            return 0;
        }
        return -ENOSPC;
    case EPOLL_CTL_MOD:
        if (!e) return -ENOENT;
        e->events = ev.events; e->data_lo = ev.data_lo; e->data_hi = ev.data_hi; e->disabled = 0;
        return 0;
    case EPOLL_CTL_DEL:
        if (!e) return -ENOENT;
        e->used = 0;
        return 0;
    }
    return -EINVAL;
}

int sys_epoll_wait(int epfd, uint32_t uevents, int maxevents, int timeout_ms)
{
    struct file *ef = get_file((uint32_t)epfd);
    if (!ef || ef->type != F_EPOLL) return -EBADF;
    if (maxevents <= 0) return -EINVAL;
    if (maxevents > EP_MAX) maxevents = EP_MAX;
    if (!uok_w((void *)uevents, (uint32_t)maxevents * sizeof(struct epoll_event))) return -EFAULT;
    struct epoll *ep = ef->priv;

    uint32_t start = ticks;
    uint32_t limit = timeout_ms > 0 ? ((uint32_t)timeout_ms * TIMER_HZ + 999) / 1000 : 0;
    for (;;) {
        int n = 0;
        for (int i = 0; i < EP_MAX && n < maxevents; i++) {
            struct epitem *e = &ep->it[i];
            if (!e->used || e->disabled) continue;
            uint32_t r = ready(e);
            if (!e->used || !r) continue;
            struct epoll_event ev = { r, e->data_lo, e->data_hi };
            ncopy((uint8_t *)uevents + (uint32_t)n * sizeof ev, &ev, sizeof ev);
            n++;
            if (e->events & EPOLLONESHOT) e->disabled = 1;
        }
        if (n) return n;
        if (timeout_ms == 0 || (timeout_ms > 0 && (uint32_t)(ticks - start) >= limit)) return 0;
        if (signal_pending(current)) return -EINTR;
        proc_sleep_ticks(1);
    }
}