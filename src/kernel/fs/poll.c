#include "ksys.h"
#include "fs/file.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"
#include "idt/ktime.h"
#include "term/term.h"
#include "net/net.h"
#include "kabi.h"

typedef short int16_t;

struct pollfd { int32_t fd; int16_t events, revents; };

static int scan(struct pollfd *p, uint32_t n)
{
    int ready = 0;

    for (uint32_t i = 0; i < n; i++) {
        p[i].revents = 0;

        if (p[i].fd < 0)
            continue;

        struct file *f = get_file((uint32_t)p[i].fd);

        if (!f) {
            p[i].revents = POLLNVAL;
            ready++;
            continue;
        }

        uint32_t m = file_poll(f);
        uint32_t want = (uint16_t)p[i].events | POLLERR | POLLHUP;

        p[i].revents = (int16_t)(m & want);

        /*/print("POLL: fd=%d events=%x returned=%x revents=%x\n",
              p[i].fd, (uint16_t)p[i].events, m,
              (uint16_t)p[i].revents); */

        if (p[i].revents)
            ready++;
    }

    return ready;
}

static uint32_t ms_to_ticks(int32_t ms) { return ms <= 0 ? 0 : ((uint32_t)ms * TIMER_HZ + 999) / 1000; }

static int do_poll(uint32_t ufds, uint32_t n, int32_t timeout_ms)       // timeout_ms < 0: forever
{
    struct pollfd p[64];
    if (n > 64) return -EINVAL;
    if (n && (!uok_r((void *)ufds, n * 8) || !uok_w((void *)ufds, n * 8))) return -EFAULT;
    ncopy(p, (void *)ufds, n * 8);
    if (timeout_ms > 3600000) timeout_ms = 3600000;

    uint32_t start = ticks, limit = ms_to_ticks(timeout_ms);
    for (;;) {
        int ready = scan(p, n);
        int expired = timeout_ms >= 0 && (uint32_t)(ticks - start) >= limit;
        if (ready || expired) { ncopy((void *)ufds, p, n * 8); return ready; }
        if (signal_pending(current)) return -EINTR;
        proc_sleep_ticks(1);
    }
}

static int ts_ms(uint32_t uts, int is64, int32_t *ms)
{
    if (!uts) { *ms = -1; return 0; }
    uint32_t sec, nsec;
    if (is64) {
        const struct ts64 *t = (const struct ts64 *)uts;
        if (!uok_r(t, sizeof *t)) return -EFAULT;
        sec = t->sec_hi ? 0xFFFFFFu : t->sec_lo;
        nsec = t->nsec;
    } else {
        const struct timespec *t = (const struct timespec *)uts;
        if (!uok_r(t, sizeof *t)) return -EFAULT;
        if (t->sec < 0 || t->nsec < 0) return -EINVAL;
        sec = (uint32_t)t->sec;
        nsec = (uint32_t)t->nsec;
    }
    if (nsec >= 1000000000u) return -EINVAL;
    *ms = sec > 3600 ? 3600000 : (int32_t)(sec * 1000 + (nsec + 999999) / 1000000);
    return 0;
}

int sys_poll(uint32_t ufds, uint32_t n, int32_t timeout_ms) { return do_poll(ufds, n, timeout_ms); }

int sys_ppoll(uint32_t ufds, uint32_t n, uint32_t uts, int is64)         // the signal mask argument is ignored
{
    int32_t ms;
    int r = ts_ms(uts, is64, &ms);
    return r < 0 ? r : do_poll(ufds, n, ms);
}

static int do_select(int n, uint32_t up_r, uint32_t up_w, uint32_t up_e, int32_t timeout_ms)
{
    uint32_t in[3][32], out[3][32], up[3] = { up_r, up_w, up_e };
    if (n < 0 || n > 1024) return -EINVAL;
    uint32_t words = ((uint32_t)n + 31) / 32;
    if (timeout_ms > 3600000) timeout_ms = 3600000;

    for (int k = 0; k < 3; k++) {
        nzero(in[k], sizeof in[k]);
        if (!up[k]) continue;
        if (!uok_r((void *)up[k], words * 4) || !uok_w((void *)up[k], words * 4)) return -EFAULT;
        ncopy(in[k], (void *)up[k], words * 4);
    }
    for (int fd = 0; fd < n; fd++) {
        uint32_t bit = 1u << (fd & 31), w = (uint32_t)fd >> 5;
        if (((in[0][w] | in[1][w] | in[2][w]) & bit) && !get_file((uint32_t)fd)) return -EBADF;
    }

    uint32_t start = ticks, limit = ms_to_ticks(timeout_ms);
    for (;;) {
        int ready = 0;
        nzero(out, sizeof out);
        for (int fd = 0; fd < n; fd++) {
            uint32_t bit = 1u << (fd & 31), w = (uint32_t)fd >> 5;
            if (!((in[0][w] | in[1][w] | in[2][w]) & bit)) continue;
            struct file *f = get_file((uint32_t)fd);
            if (!f) continue;
            uint32_t m = file_poll(f);
            if ((in[0][w] & bit) && (m & (POLLIN | POLLHUP | POLLERR))) { out[0][w] |= bit; ready++; }
            if ((in[1][w] & bit) && (m & (POLLOUT | POLLERR)))          { out[1][w] |= bit; ready++; }
            if ((in[2][w] & bit) && (m & POLLPRI))                      { out[2][w] |= bit; ready++; }
        }
        int expired = timeout_ms >= 0 && (uint32_t)(ticks - start) >= limit;
        if (ready || expired) {
            for (int k = 0; k < 3; k++) if (up[k]) ncopy((void *)up[k], out[k], words * 4);
            return ready;
        }
        if (signal_pending(current)) return -EINTR;
        proc_sleep_ticks(1);
    }
}

int sys_newselect(int n, uint32_t r, uint32_t w, uint32_t e, uint32_t utv)
{
    int32_t ms = -1;
    if (utv) {
        const struct timeval *tv = (const struct timeval *)utv;
        if (!uok_r(tv, sizeof *tv)) return -EFAULT;
        if (tv->sec < 0 || tv->usec < 0 || tv->usec >= 1000000) return -EINVAL;
        ms = tv->sec > 3600 ? 3600000 : tv->sec * 1000 + (tv->usec + 999) / 1000;
    }
    return do_select(n, r, w, e, ms);
}

int sys_pselect6(int n, uint32_t r, uint32_t w, uint32_t e, uint32_t uts, int is64)
{
    int32_t ms;
    int rc = ts_ms(uts, is64, &ms);
    return rc < 0 ? rc : do_select(n, r, w, e, ms);
}