#include "tty/tty.h"
#include "userspace/proc.h"
#include "term/term.h"
#include "kabi.h"
#include "userspace/ksignal.h"
#include "term/grubfb.h"
#include "term/font.h"
#include "mem/kheap.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/uaccess.h"

#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef SIGHUP
#define SIGHUP 1
#endif
#ifndef SIGCONT
#define SIGCONT 18
#endif
#define SIGWINCH_ 28

#define ISIG    0000001
#define ICANON  0000002
#define ECHO    0000010
#define ICRNL   0000400
#define VMIN    6
#define TTY_BUF 1024
#define VINTR 0
#define VQUIT 1
#define VSUSP 10
#define OPOST 0000001
#define ONLCR 0000004
#define O_NB  04000

struct tty {
    char line[256]; int len;                          // canonical mode: the line being edited
    char ready[TTY_BUF]; int head, tail, count;       // bytes ready for read()
    int eof;
    int kd_mode, kbd_mode, gfx_owner;                 // console only
    struct ktermios t;
    int fg_pgrp, session;
    /* pty only */
    int pty, index, locked, master_open, slave_opens, slave_seen;
    char outq[TTY_BUF]; int ohead, otail, ocount;     // slave -> master
    uint16_t ws[4];
    char wq_s, wq_m, wq_w, wq_r;                      // wait channels: slave readers, master readers, slave writers, master writers
};

static struct tty console;
static struct tty *ptys[MAX_PTYS];

struct process *proc_find(int pid);

/* ---------- line discipline ---------- */

static void put_out(struct tty *t, char c)
{
    if (!t->pty) { printc(c); return; }
    if (t->ocount < TTY_BUF) { t->outq[t->ohead] = c; t->ohead = (t->ohead + 1) % TTY_BUF; t->ocount++; }
}
static void out(struct tty *t, char c)  { if (c == '\n') put_out(t, '\r'); put_out(t, c); }
static void echo(struct tty *t, char c) { if (t->t.c_lflag & ECHO) out(t, c); }

static void ready_put(struct tty *t, char c)
{
    if (t->count < TTY_BUF) { t->ready[t->head] = c; t->head = (t->head + 1) % TTY_BUF; t->count++; }
}

static void erase_one(struct tty *t)
{
    if (!t->len) return;
    t->len--;
    if (t->t.c_lflag & ECHO) { out(t, '\b'); out(t, ' '); out(t, '\b'); }
}

static void wake_readers(struct tty *t)
{
    if (t->pty) { proc_wakeup(&t->wq_s); proc_wakeup(&t->wq_m); }   // slave reader, and the master (echo)
    else proc_wake_tty();
}

static void tty_defaults(struct tty *t)
{
    static const uint8_t cc[19] = { 3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22, 0, 0, 0 };
    t->t.c_iflag = 0002400;                           // ICRNL | IXON
    t->t.c_oflag = 0000005;                           // OPOST | ONLCR
    t->t.c_cflag = 0x000000BF;                        // B38400 | CS8 | CREAD
    t->t.c_lflag = ISIG | ICANON | ECHO | 0000020 | 0000040 | 0100000;
    for (int i = 0; i < 19; i++) t->t.c_cc[i] = cc[i];
}

static void ldisc_input(struct tty *t, char c)
{
    if (!t->pty) {
        if (t->kbd_mode == 0 || t->kbd_mode == 4) return;     // a program reads the keyboard itself
        if (t->gfx_owner || t->kd_mode) return;               // X owns the screen: it also owns the keyboard
    }
    uint8_t u = (uint8_t)c;
    if (u == '\r' && (t->t.c_iflag & ICRNL)) { c = '\n'; u = '\n'; }

    if (t->t.c_lflag & ISIG) {
        int sig = u == t->t.c_cc[VINTR] ? SIGINT : u == t->t.c_cc[VQUIT] ? SIGQUIT : u == t->t.c_cc[VSUSP] ? SIGTSTP : 0;
        if (sig) {
            t->len = 0; t->count = 0; t->head = t->tail = 0;
            if (t->t.c_lflag & ECHO) { out(t, '^'); out(t, sig == SIGINT ? 'C' : sig == SIGQUIT ? '\\' : 'Z'); out(t, '\n'); }
            if (t->fg_pgrp > 0) sig_send_pgrp(t->fg_pgrp, sig);
            wake_readers(t);
            return;
        }
    }
    if (!(t->t.c_lflag & ICANON)) { ready_put(t, c); echo(t, c); wake_readers(t); return; }

    if (u == 127 || u == '\b') { erase_one(t); wake_readers(t); return; }
    if (u == 21) { while (t->len) erase_one(t); wake_readers(t); return; }               // ^U
    if (u == 4) {                                                                        // ^D
        if (t->len == 0) t->eof = 1;
        else { for (int i = 0; i < t->len; i++) ready_put(t, t->line[i]); t->len = 0; }
        wake_readers(t);
        return;
    }
    if (u == '\n') {
        echo(t, '\n');
        for (int i = 0; i < t->len; i++) ready_put(t, t->line[i]);
        ready_put(t, '\n');
        t->len = 0;
        wake_readers(t);
        return;
    }
    if ((u >= 32 || u == '\t') && t->len < 255) { t->line[t->len++] = c; echo(t, c); wake_readers(t); }
}

static int tty_read_t(struct tty *t, char *buf, uint32_t n, int nb)
{
    if (n == 0) return 0;
    if (current->sid == t->session && current->pgid != t->fg_pgrp) {
        if (current->sigact[SIGTTIN].handler == SIG_IGN || SET_HAS(current->blocked, SIGTTIN)) return -EIO;
        sig_send_pgrp(current->pgid, SIGTTIN);
        return -ERESTARTSYS;
    }
    for (;;) {
        if (t->count > 0) {
            uint32_t got = 0;
            while (got < n && t->count > 0) {
                char c = t->ready[t->tail];
                t->tail = (t->tail + 1) % TTY_BUF;
                t->count--;
                buf[got++] = c;
                if ((t->t.c_lflag & ICANON) && c == '\n') break;
            }
            if (t->pty) proc_wakeup(&t->wq_r);
            return (int)got;
        }
        if (t->eof) { t->eof = 0; return 0; }
        if (t->pty && !t->master_open) return 0;                                   // hangup: EOF
        if (!(t->t.c_lflag & ICANON) && t->t.c_cc[VMIN] == 0) return 0;
        if (nb) return -EAGAIN;
        if (t->pty) proc_sleep_on(&t->wq_s); else proc_block_tty();
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

/* ---------- ioctls (shared by the console and every pty) ---------- */

static void term_size(uint16_t *rows, uint16_t *cols, uint16_t *xpix, uint16_t *ypix)
{
    uint32_t r, c, xp, yp;
    term_get_size(&r, &c, &xp, &yp);
    *rows = (uint16_t)r; *cols = (uint16_t)c; *xpix = (uint16_t)xp; *ypix = (uint16_t)yp;
}

static void copy_termios(struct ktermios *d, const struct ktermios *s)
{
    d->c_iflag = s->c_iflag; d->c_oflag = s->c_oflag; d->c_cflag = s->c_cflag; d->c_lflag = s->c_lflag; d->c_line = s->c_line;
    volatile uint8_t *dc = d->c_cc;
    for (int i = 0; i < 19; i++) dc[i] = s->c_cc[i];
}

static int tty_ioctl_t(struct tty *t, uint32_t cmd, uint32_t arg)
{
    switch (cmd) {
    case 0x5401:                                                                     // TCGETS
        if (!uok_w((void *)arg, sizeof(struct ktermios))) return -EFAULT;
        copy_termios((struct ktermios *)arg, &t->t);
        return 0;
    case 0x5402: case 0x5403: case 0x5404:                                           // TCSETS, TCSETSW, TCSETSF
        if (!uok_r((void *)arg, sizeof(struct ktermios))) return -EFAULT;
        copy_termios(&t->t, (const struct ktermios *)arg);
        if (cmd == 0x5404) { t->len = 0; t->count = 0; t->head = t->tail = 0; }
        return 0;
    case 0x5413: {                                                                   // TIOCGWINSZ
        uint16_t *ws = (uint16_t *)arg;
        if (!uok_w(ws, 8)) return -EFAULT;
        if (t->pty) { ws[0] = t->ws[0]; ws[1] = t->ws[1]; ws[2] = t->ws[2]; ws[3] = t->ws[3]; }
        else term_size(&ws[0], &ws[1], &ws[2], &ws[3]);
        return 0;
    }
    case 0x5414: {                                                                   // TIOCSWINSZ
        if (!t->pty) return 0;
        const uint16_t *ws = (const uint16_t *)arg;
        if (!uok_r(ws, 8)) return -EFAULT;
        int changed = ws[0] != t->ws[0] || ws[1] != t->ws[1];
        for (int i = 0; i < 4; i++) t->ws[i] = ws[i];
        if (changed && t->fg_pgrp > 0) sig_send_pgrp(t->fg_pgrp, SIGWINCH_);
        return 0;
    }
    case 0x540F:                                                                     // TIOCGPGRP
        if (!uok_w((void *)arg, 4)) return -EFAULT;
        if (current->sid != t->session) return -ENOTTY;
        *(int *)arg = t->fg_pgrp;
        return 0;
    case 0x5410: {                                                                   // TIOCSPGRP
        if (!uok_r((void *)arg, 4)) return -EFAULT;
        int pg = *(int *)arg;
        if (current->sid != t->session) return -ENOTTY;
        if (pg <= 0) return -EINVAL;
        t->fg_pgrp = pg;
        return 0;
    }
    case 0x540E:                                                                     // TIOCSCTTY
        if (current->sid != current->pid) return -EPERM;
        t->session = current->sid; t->fg_pgrp = current->pgid;
        return 0;
    case 0x5429:                                                                     // TIOCGSID
        if (!uok_w((void *)arg, 4)) return -EFAULT;
        *(int *)arg = t->session;
        return 0;
    case 0x540B:                                                                     // TCFLSH
        if (arg == 0 || arg == 2) { t->len = 0; t->count = 0; t->head = t->tail = 0; }
        return 0;
    case 0x5409: case 0x540A: return 0;                                              // TCSBRK / TCXONC
    case 0x540C: case 0x540D: case 0x5422: return 0;                                 // TIOCEXCL, TIOCNXCL, TIOCNOTTY
    case 0x541B:                                                                     // FIONREAD / TIOCINQ
        if (!uok_w((void *)arg, 4)) return -EFAULT;
        *(int *)arg = t->count;
        return 0;
    case 0x5411:                                                                     // TIOCOUTQ
        if (!uok_w((void *)arg, 4)) return -EFAULT;
        *(int *)arg = 0;
        return 0;
    }

    if (t->pty) {
        switch (cmd) {
        case 0x80045430:                                                             // TIOCGPTN
            if (!uok_w((void *)arg, 4)) return -EFAULT;
            *(int *)arg = t->index;
            return 0;
        case 0x40045431:                                                             // TIOCSPTLCK
            if (!uok_r((void *)arg, 4)) return -EFAULT;
            t->locked = *(int *)arg != 0;
            return 0;
        case 0x80045439:                                                             // TIOCGPTLCK
            if (!uok_w((void *)arg, 4)) return -EFAULT;
            *(int *)arg = t->locked;
            return 0;
        case 0x5420: return -EINVAL;                                                 // TIOCPKT: packet mode not supported
        }
        return -ENOTTY;
    }

    switch (cmd) {                                                                   // console only
    case 0x4B3A:                                                                     // KDSETMODE
        if (arg > 1) return -EINVAL;
        t->kd_mode = (int)arg;
        t->gfx_owner = arg ? current->tgid : 0;
        term_set_graphics((int)arg);
        return 0;
    case 0x4B3B: if (!uok_w((void *)arg, 4)) return -EFAULT; *(int *)arg = t->kd_mode; return 0;
    case 0x4B44: if (!uok_w((void *)arg, 4)) return -EFAULT; *(int *)arg = t->kbd_mode; return 0;
    case 0x4B45: t->kbd_mode = (int)arg; return 0;
    case 0x5600: if (!uok_w((void *)arg, 4)) return -EFAULT; *(int *)arg = 1; return 0;
    case 0x5601: { if (!uok_w((void *)arg, 8)) return -EFAULT; uint32_t *m = (uint32_t *)arg; m[0] = m[1] = 0; return 0; }
    case 0x5602: case 0x5605: case 0x5606: case 0x5607: return 0;
    case 0x5603: { if (!uok_w((void *)arg, 6)) return -EFAULT; uint16_t *s = (uint16_t *)arg; s[0] = 1; s[1] = 0; s[2] = 2; return 0; }
    }
    return -ENOTTY;
}

/* ---------- the console: the old public API, unchanged for callers ---------- */

void tty_init(void)
{
    tty_defaults(&console);
    console.kbd_mode = 3;                             // K_UNICODE
    console.session = 1; console.fg_pgrp = 1;
}

void tty_release_owner(int pid)                       // the program that took the screen exited or crashed: give it back
{
    if (console.gfx_owner && console.gfx_owner == pid) {
        console.gfx_owner = 0; console.kd_mode = 0; console.kbd_mode = 3;
        term_set_graphics(0);
    }
}

void tty_set_gfx_owner(int pid)                       // called when /dev/fb0 gets mapped: whoever maps it owns the screen
{
    console.gfx_owner = pid;
    term_set_graphics(1);
}

void tty_emergency_reset(void)                        // Ctrl+Alt+Backspace, from the keyboard IRQ
{
    int owner = console.gfx_owner;
    console.gfx_owner = 0; console.kd_mode = 0; console.kbd_mode = 3;
    tty_defaults(&console);
    console.len = 0; console.count = 0; console.head = console.tail = 0; console.eof = 0;
    term_set_graphics(0);                             // the text console is visible again immediately
    if (owner) { struct process *p = proc_find(owner); if (p) sig_send(p, SIGKILL); }
}

void tty_input_char(char c) { ldisc_input(&console, c); }

void tty_input_seq(const char *s)
{
    if (console.gfx_owner || console.kd_mode) return;
    if (console.t.c_lflag & ICANON) return;
    while (*s) ready_put(&console, *s++);
    proc_wake_tty();
}

void tty_write(const char *s, uint32_t n)
{
    int cook = (console.t.c_oflag & OPOST) && (console.t.c_oflag & ONLCR);
    term_batch_begin();
    for (uint32_t i = 0; i < n; i++) {
        if (s[i] == '\n' && cook) printc('\r');
        printc(s[i]);
    }
    term_batch_end();
}

int  tty_ioctl(uint32_t cmd, uint32_t arg)       { return tty_ioctl_t(&console, cmd, arg); }
int  tty_read(char *buf, uint32_t n)              { return tty_read_t(&console, buf, n, 0); }
uint32_t tty_poll(void)                           { return ((console.count > 0 || console.eof) ? POLLIN : 0) | POLLOUT; }
void tty_get_termios(struct ktermios *t)          { copy_termios(t, &console.t); }
void tty_set_termios(const struct ktermios *t)    { copy_termios(&console.t, t); }

/* ---------- pseudo-terminals ---------- */

int pty_active(int i) { return i >= 0 && i < MAX_PTYS && ptys[i] && ptys[i]->master_open; }

static void pty_release(struct tty *t)
{
    if (!t->master_open && t->slave_opens == 0) { ptys[t->index] = 0; kfree(t); }
}

static int ptmx_open(struct file *f, struct inode *in)
{
    (void)in;
    int i = 0;
    while (i < MAX_PTYS && ptys[i]) i++;
    if (i == MAX_PTYS) return -EAGAIN;
    struct tty *t = kzalloc(sizeof *t);
    if (!t) return -ENOMEM;
    tty_defaults(t);
    t->pty = 1; t->index = i; t->master_open = 1;
    t->ws[0] = 24; t->ws[1] = 80;
    ptys[i] = t;
    f->priv = t;
    return 0;
}

static int pts_open(struct file *f, struct inode *in)
{
    uint32_t i = in->rdev & 0xFF;
    struct tty *t = i < MAX_PTYS ? ptys[i] : 0;
    if (!t || !t->master_open || t->locked) return -EIO;
    t->slave_opens++; t->slave_seen = 1;
    f->priv = t;
    return 0;
}

static void ptmx_close(struct file *f)
{
    struct tty *t = f->priv;
    if (!t) return;
    t->master_open = 0;
    if (t->session && t->fg_pgrp > 0) { sig_send_pgrp(t->fg_pgrp, SIGHUP); sig_send_pgrp(t->fg_pgrp, SIGCONT); }
    proc_wakeup(&t->wq_s); proc_wakeup(&t->wq_w); proc_wakeup(&t->wq_r);
    pty_release(t);
}

static void pts_close(struct file *f)
{
    struct tty *t = f->priv;
    if (!t) return;
    t->slave_opens--;
    proc_wakeup(&t->wq_m);                            // the master sees EIO once the data is drained
    pty_release(t);
}

static int ptmx_read(struct file *f, void *buf, uint32_t n)
{
    struct tty *t = f->priv;
    if (!t) return -EIO;
    if (n == 0) return 0;
    uint8_t *o = buf;
    for (;;) {
        if (t->ocount) {
            uint32_t c = 0;
            while (c < n && t->ocount) { o[c++] = (uint8_t)t->outq[t->otail]; t->otail = (t->otail + 1) % TTY_BUF; t->ocount--; }
            proc_wakeup(&t->wq_w);
            return (int)c;
        }
        if (t->slave_seen && t->slave_opens == 0) return -EIO;      // the shell is gone
        if (f->flags & O_NB) return -EAGAIN;
        proc_sleep_on(&t->wq_m);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

static int ptmx_write(struct file *f, const void *b, uint32_t n)
{
    struct tty *t = f->priv;
    if (!t) return -EIO;
    const uint8_t *p = b;
    uint32_t i = 0;
    while (i < n) {
        if (t->count >= TTY_BUF - 2) {                               // the slave isn't reading: back-pressure
            proc_wakeup(&t->wq_s);
            if (f->flags & O_NB) return i ? (int)i : -EAGAIN;
            proc_sleep_on(&t->wq_r);
            if (signal_pending(current)) return i ? (int)i : -ERESTARTSYS;
            continue;
        }
        ldisc_input(t, (char)p[i++]);
    }
    proc_wakeup(&t->wq_m);
    return (int)n;
}

static int pts_read(struct file *f, void *buf, uint32_t n)
{
    struct tty *t = f->priv;
    return t ? tty_read_t(t, buf, n, (f->flags & O_NB) != 0) : -EIO;
}

static int pts_write(struct file *f, const void *b, uint32_t n)
{
    struct tty *t = f->priv;
    if (!t || !t->master_open) return -EIO;
    const char *s = b;
    int cook = (t->t.c_oflag & OPOST) && (t->t.c_oflag & ONLCR);
    uint32_t i = 0;
    while (i < n) {
        uint32_t need = (s[i] == '\n' && cook) ? 2 : 1;
        if ((uint32_t)(TTY_BUF - t->ocount) < need) {
            if (!t->master_open) return i ? (int)i : -EIO;
            proc_wakeup(&t->wq_m);
            if (f->flags & O_NB) return i ? (int)i : -EAGAIN;
            proc_sleep_on(&t->wq_w);
            if (signal_pending(current)) return i ? (int)i : -ERESTARTSYS;
            continue;
        }
        if (need == 2) put_out(t, '\r');
        put_out(t, s[i++]);
    }
    proc_wakeup(&t->wq_m);
    return (int)n;
}

static int pty_ioctl(struct file *f, uint32_t cmd, uint32_t arg)
{
    struct tty *t = f->priv;
    if (!t) return -EIO;
    if (cmd == 0x5421) {                                             // FIONBIO
        if (!uok_r((void *)arg, 4)) return -EFAULT;
        if (*(int *)arg) f->flags |= O_NB; else f->flags &= ~(uint32_t)O_NB;
        return 0;
    }
    return tty_ioctl_t(t, cmd, arg);
}

static uint32_t ptmx_poll(struct file *f)
{
    struct tty *t = f->priv;
    if (!t) return POLLHUP;
    uint32_t m = 0;
    if (t->ocount) m |= POLLIN;
    if (t->count < TTY_BUF - 2) m |= POLLOUT;
    if (t->slave_seen && t->slave_opens == 0 && !t->ocount) m |= POLLIN | POLLHUP;
    return m;
}

static uint32_t pts_poll(struct file *f)
{
    struct tty *t = f->priv;
    if (!t) return POLLHUP;
    uint32_t m = 0;
    if (t->count > 0 || t->eof) m |= POLLIN;
    if (t->ocount < TTY_BUF) m |= POLLOUT;
    if (!t->master_open) m |= POLLIN | POLLHUP;
    return m;
}

const struct file_ops ptmx_ops = { .open = ptmx_open, .read = ptmx_read, .write = ptmx_write, .ioctl = pty_ioctl, .close = ptmx_close, .poll = ptmx_poll };
const struct file_ops pts_ops  = { .open = pts_open,  .read = pts_read,  .write = pts_write,  .ioctl = pty_ioctl, .close = pts_close,  .poll = pts_poll };