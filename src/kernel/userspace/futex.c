// futex.c
#include "userspace/proc.h"
#include "mem/vmm.h"
#include "idt/ktime.h"
#include "kabi.h"

#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef EINTR
#define EINTR 4
#endif

#define FUTEX_WAIT         0
#define FUTEX_WAKE         1
#define FUTEX_REQUEUE      3
#define FUTEX_CMP_REQUEUE  4
#define FUTEX_WAIT_BITSET  9
#define FUTEX_WAKE_BITSET  10

struct fwait { struct fwait *next; uint32_t key, bitset; volatile int woken; struct process *owner; };
static struct fwait *fq_head, *fq_tail;

static void fq_add(struct fwait *w) {
    w->next = 0;
    if (fq_tail) fq_tail->next = w; else fq_head = w;
    fq_tail = w;
}
static void fq_remove(struct fwait *w) {
    struct fwait *prev = 0;
    for (struct fwait *p = fq_head; p; prev = p, p = p->next)
        if (p == w) {
            if (prev) prev->next = p->next; else fq_head = p->next;
            if (fq_tail == p) fq_tail = prev;
            return;
        }
}

static uint32_t fkey(uint32_t uaddr) {
    uint32_t page = vmm_virt_to_phys(current->mm->pd, uaddr & ~0xFFFu);
    return page ? page + (uaddr & 0xFFF) : 0;
}

static int fwake(uint32_t key, int n, uint32_t bitset) {
    int woken = 0;
    struct fwait *p = fq_head, *prev = 0;
    while (p && woken < n) {
        struct fwait *next = p->next;
        if (p->key == key && (p->bitset & bitset)) {
            if (prev) prev->next = next; else fq_head = next;
            if (fq_tail == p) fq_tail = prev;
            p->woken = 1;
            proc_wakeup(p);
            woken++;
        } else prev = p;
        p = next;
    }
    return woken;
}

static int fwait(uint32_t uaddr, uint32_t val, uint32_t bitset, int has_to, uint32_t to_ms) {
    if ((uaddr & 3) || !bitset) return -EINVAL;
    if (!vmm_user_range_ok(current->mm->pd, uaddr, 4, 0)) return -EFAULT;
    uint32_t key = fkey(uaddr);
    if (!key) return -EFAULT;
    if (*(volatile uint32_t *)uaddr != val) return -EAGAIN;

    struct fwait w = { 0, key, bitset, 0, current };
    fq_add(&w);
    uint32_t deadline = ticks + (to_ms * TIMER_HZ + 999) / 1000 + 1;
    int r = 0;
    while (!w.woken) {
        if (signal_pending(current)) { r = -EINTR; break; }
        if (has_to) {
            if ((int32_t)(deadline - ticks) <= 0) { r = -ETIMEDOUT; break; }
            proc_sleep_ticks(1);                  // timed waits poll at 100 Hz
        } else {
            proc_sleep_on(&w);
        }
    }
    if (w.woken) return 0;
    fq_remove(&w);
    return r;
}

void futex_cancel(struct process *p) {           /* the thread died while sleeping: its fwait lives on a dead kernel stack */
    struct fwait *prev = 0, *q = fq_head;
    while (q) {
        struct fwait *next = q->next;
        if (q->owner == p) {
            if (prev) prev->next = next; else fq_head = next;
            if (fq_tail == q) fq_tail = prev;
        } else prev = q;
        q = next;
    }
}

int futex_wake_user(uint32_t *pd, uint32_t uaddr, int n) {
    uint32_t page = vmm_virt_to_phys(pd, uaddr & ~0xFFFu);
    if (!page || (uaddr & 3)) return 0;
    *(volatile uint32_t *)((uint8_t *)kmap(KM_A, page) + (uaddr & 0xFFF)) = 0;
    return fwake(page + (uaddr & 0xFFF), n, 0xFFFFFFFFu);
}

int sys_futex(uint32_t uaddr, uint32_t cmd, uint32_t val, int has_to, uint32_t to_ms,
              uint32_t val2, uint32_t uaddr2, uint32_t val3)
{
    switch (cmd) {
    case FUTEX_WAIT:        return fwait(uaddr, val, 0xFFFFFFFFu, has_to, to_ms);
    case FUTEX_WAIT_BITSET: return fwait(uaddr, val, val3, has_to, to_ms);
    case FUTEX_WAKE:        { uint32_t k = fkey(uaddr); return k ? fwake(k, (int)val, 0xFFFFFFFFu) : -EFAULT; }
    case FUTEX_WAKE_BITSET: { uint32_t k = fkey(uaddr); return k ? fwake(k, (int)val, val3) : -EFAULT; }
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        if ((uaddr | uaddr2) & 3) return -EINVAL;
        if (!vmm_user_range_ok(current->mm->pd, uaddr, 4, 0) || !vmm_user_range_ok(current->mm->pd, uaddr2, 4, 0)) return -EFAULT;
        uint32_t k1 = fkey(uaddr), k2 = fkey(uaddr2);
        if (!k1 || !k2) return -EFAULT;
        if (cmd == FUTEX_CMP_REQUEUE && *(volatile uint32_t *)uaddr != val3) return -EAGAIN;
        int n = fwake(k1, (int)val, 0xFFFFFFFFu), moved = 0;
        for (struct fwait *p = fq_head; p && moved < (int)val2; p = p->next)
            if (p->key == k1) { p->key = k2; moved++; }
        return n + moved;
    }
    }
    return -ENOSYS;
}