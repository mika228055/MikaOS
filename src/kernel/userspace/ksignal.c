#include "userspace/ksignal.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"
#include "term/term.h"
#include "mem/utils.h"
#include "kabi.h"
#include <stddef.h>

#define STOP_KILL_MASK ((1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1)))     // both live in word 0

struct sigframe {
    uint32_t pretcode;                  // return address: the restorer
    int32_t  sig;
    uint32_t pinfo, puc;                // arguments for an SA_SIGINFO handler
    uint8_t  info[128];                 // siginfo
    uint32_t uc_flags, uc_link;         // ucontext
    uint32_t uc_stack[3];
    uint32_t sc[22];                    // sigcontext, Linux i386 order: gs fs es ds edi esi ebp esp ebx edx ecx eax trapno err eip cs eflags esp_at_signal ss fpstate oldmask cr2
    uint32_t uc_sigmask[2];
    uint8_t  retcode[8];                // mov $173,%eax; int $0x80: used when the program gives no restorer
};

static void copy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void zero(void *d, uint32_t n)                { uint8_t *a = d; while (n--) *a++ = 0; }

static int default_ignored(int sig) { return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH; }
static int is_stop(int sig)         { return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU; }

int signal_pending(const struct process *p)
{
    return ((p->pending.w[0] & ~p->blocked.w[0]) | (p->pending.w[1] & ~p->blocked.w[1])) != 0;
}

int sig_take(struct process *p, const struct ksigset *m)         // consume the lowest pending signal that is in m
{
    for (int w = 0; w < 2; w++) {
        uint32_t x = p->pending.w[w] & m->w[w];
        if (!x) continue;
        int b = 0;
        while (!(x & (1u << b))) b++;
        p->pending.w[w] &= ~(1u << b);
        return w * 32 + b + 1;
    }
    return 0;
}

int sig_pending_in(const struct process *p, const struct ksigset *m)
{
    return ((p->pending.w[0] & m->w[0]) | (p->pending.w[1] & m->w[1])) != 0;
}

int sig_send(struct process *p, int sig)
{
    if (sig < 1 || sig > NSIG) return -EINVAL;
    if (p->state == P_UNUSED || p->state == P_ZOMBIE) return 0;

    if (sig == SIGCONT) {                                    // SIGCONT cancels pending stops and resumes a stopped process
        SET_DEL(p->pending, SIGSTOP); SET_DEL(p->pending, SIGTSTP);
        SET_DEL(p->pending, SIGTTIN); SET_DEL(p->pending, SIGTTOU);
        if (p->state == P_STOPPED) { p->state = P_READY; p->cont_pending = 1; proc_wake_parent(p); }
    } else if (is_stop(sig)) {
        SET_DEL(p->pending, SIGCONT);
    }

    struct ksigaction *sa = &p->sigact[sig];
    if (sig != SIGKILL && sig != SIGSTOP && !SET_HAS(p->blocked, sig)) {
        if (sa->handler == SIG_IGN) return 0;
        if (sa->handler == SIG_DFL && (default_ignored(sig) || sig == SIGCONT)) return 0;
    }
    SET_ADD(p->pending, sig);

    if (!SET_HAS(p->blocked, sig)) {                         // deliverable now: interrupt a sleeper
        if (p->state == P_SLEEPING || p->state == P_WAITING || p->state == P_TTYWAIT || p->state == P_BLOCKED)
            p->state = P_READY;
        else if (p->state == P_STOPPED && sig == SIGKILL)
            p->state = P_READY;
    } else {
        proc_wakeup(&p->pending);                              // signalfd readers sleep on this channel
    }
    return 0;
}

void sig_send_pgrp(int pgid, int sig)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *p = proc_slot(i);
        if (p->state != P_UNUSED && p->state != P_ZOMBIE && p->pgid == pgid) sig_send(p, sig);
    }
}

void sig_force(int sig, uint32_t code, uint32_t addr)
{
    struct process *p = current;
    struct ksigaction *sa = &p->sigact[sig];
    if (sa->handler == SIG_IGN || SET_HAS(p->blocked, sig)) {      // a fault can't be ignored: fall back to the fatal default
        sa->handler = SIG_DFL;
        SET_DEL(p->blocked, sig);
    }
    p->fault_code = code;
    p->fault_addr = addr;
    SET_ADD(p->pending, sig);
}

static int dequeue(struct process *p)                        // lowest-numbered deliverable signal, or 0
{
    for (int w = 0; w < 2; w++) {
        uint32_t m = p->pending.w[w] & ~p->blocked.w[w];
        if (!m) continue;
        int b = 0;
        while (!(m & (1u << b))) b++;
        p->pending.w[w] &= ~(1u << b);
        return w * 32 + b + 1;
    }
    return 0;
}

static void setup_frame(struct regs *r, int sig, const struct ksigaction *sa)
{
    struct process *p = current;
    struct sigframe f;
    zero(&f, sizeof f);

    uint32_t addr = ((r->useresp - sizeof f) & ~15u) - 4;          // esp+4 is 16-byte aligned at handler entry (i386 ABI)

    f.sig   = sig;
    f.pinfo = addr + offsetof(struct sigframe, info);
    f.puc   = addr + offsetof(struct sigframe, uc_flags);
    uint32_t *info = (uint32_t *)f.info;
    info[0] = (uint32_t)sig;                                       // si_signo
    info[2] = p->fault_code;                                       // si_code
    info[3] = p->fault_addr;                                       // si_addr

    f.sc[0]  = r->gs;  f.sc[1]  = r->fs;  f.sc[2]  = r->es;  f.sc[3]  = r->ds;
    f.sc[4]  = r->edi; f.sc[5]  = r->esi; f.sc[6]  = r->ebp; f.sc[7]  = r->useresp;
    f.sc[8]  = r->ebx; f.sc[9]  = r->edx; f.sc[10] = r->ecx; f.sc[11] = r->eax;
    f.sc[12] = r->int_no; f.sc[13] = r->err_code; f.sc[14] = r->eip; f.sc[15] = r->cs;
    f.sc[16] = r->eflags; f.sc[17] = r->useresp;  f.sc[18] = r->ss;  f.sc[21] = p->fault_addr;

    struct ksigset *old = p->has_saved_mask ? &p->saved_mask : &p->blocked;   // sigsuspend: restore the mask from before it
    f.uc_sigmask[0] = old->w[0];
    f.uc_sigmask[1] = old->w[1];

    if (sa->flags & SA_RESTORER) {
        f.pretcode = sa->restorer;
    } else {
        static const uint8_t code[7] = { 0xB8, 0xAD, 0, 0, 0, 0xCD, 0x80 };
        for (int i = 0; i < 7; i++) f.retcode[i] = code[i];
        f.pretcode = addr + offsetof(struct sigframe, retcode);
    }

    if (addr < p->mm->stack_low) stack_grow(r, addr);
    if (!uok_w((void *)addr, sizeof f)) proc_kill(SIGSEGV);        // no room on the user stack
    copy((void *)addr, &f, sizeof f);

    r->useresp = addr;
    r->eip = sa->handler;
    r->eflags &= ~0x500u;                                          // clear TF and DF

    p->blocked.w[0] |= sa->mask.w[0];
    p->blocked.w[1] |= sa->mask.w[1];
    if (!(sa->flags & SA_NODEFER)) SET_ADD(p->blocked, sig);
    p->blocked.w[0] &= ~STOP_KILL_MASK;
    p->has_saved_mask = 0;
    p->fault_code = p->fault_addr = 0;
    if (sa->flags & SA_RESETHAND) p->sigact[sig].handler = SIG_DFL;
}

void signal_deliver(struct regs *r)
{
    struct process *p = current;
    int restart = (r->int_no == 128 && (int32_t)r->eax == -ERESTARTSYS);
    int sig;

    while ((sig = dequeue(p)) != 0) {
        struct ksigaction *sa = &p->sigact[sig];

        if (sa->handler == SIG_IGN) continue;                      // ignored after it was queued
        if (sa->handler == SIG_DFL) {
            if (default_ignored(sig) || sig == SIGCONT) continue;
            if (is_stop(sig)) {
                p->stop_sig = sig;
                p->stop_reported = 0;
                p->state = P_STOPPED;
                struct process *par = proc_find(p->ppid);
                if (par && !(par->sigact[SIGCHLD].flags & SA_NOCLDSTOP)) sig_send(par, SIGCHLD);
                proc_wake_parent(p);
                schedule();                                        // returns after SIGCONT (or SIGKILL)
                continue;
            }
            if (sig == SIGSEGV || sig == SIGILL || sig == SIGFPE || sig == SIGBUS)
                print("[pid %u killed by signal %u at eip=%X, address %X]\n", p->pid, sig, r->eip, p->fault_addr);
            proc_kill(sig);                                        // default action: terminate
        }

        if (restart) {                                             // a handler interrupts the syscall
            if (sa->flags & SA_RESTART) { r->eax = p->syscall_nr; r->eip -= 2; }   // re-run it after the handler (int 0x80 is 2 bytes)
            else r->eax = (uint32_t)-EINTR;
            restart = 0;
        }
        setup_frame(r, sig, sa);
        return;                                                    // one handler per return; the rest after sigreturn
    }

    if (p->has_saved_mask) {                                       // sigsuspend() that ended without running a handler
        p->blocked = p->saved_mask;
        p->has_saved_mask = 0;
    }
    if (restart) { r->eax = p->syscall_nr; r->eip -= 2; }          // woken but nothing to run: just retry the syscall
}

static uint32_t user_seg(uint32_t s)
{
    return (s == 0 || s == 0x23 || s == 0x33 || s == 0x3B || s == 0x43) ? s : 0x23;   // never accept a kernel selector
}

int sys_rt_sigreturn(struct regs *r, int old_style)
{
    uint32_t addr = r->useresp - (old_style ? 8 : 4);              // the handler's ret (and the restorer's pop) consumed some stack
    struct sigframe f;
    if (!uok_r((void *)addr, sizeof f)) proc_kill(SIGSEGV);
    copy(&f, (void *)addr, sizeof f);

    r->gs = user_seg(f.sc[0]); r->fs = user_seg(f.sc[1]); r->es = user_seg(f.sc[2]); r->ds = user_seg(f.sc[3]);
    r->edi = f.sc[4]; r->esi = f.sc[5]; r->ebp = f.sc[6];
    r->ebx = f.sc[8]; r->edx = f.sc[9]; r->ecx = f.sc[10]; r->eax = f.sc[11];
    r->eip = f.sc[14];
    r->eflags = 0x202 | (f.sc[16] & 0xDD5);                        // user-modifiable flags only; IF stays on, IOPL stays 0
    r->useresp = f.sc[17];
    r->cs = 0x1B;                                                  // user segments are forced: a forged frame can't escalate
    r->ss = 0x23;

    current->blocked.w[0] = f.uc_sigmask[0] & ~STOP_KILL_MASK;
    current->blocked.w[1] = f.uc_sigmask[1];
    return (int)r->eax;                                            // the dispatcher stores this back: eax is preserved
}

static void copy_words(void *d, const void *s, uint32_t nwords)
{
    volatile uint32_t *dd = d;
    const uint32_t *ss = s;
    for (uint32_t i = 0; i < nwords; i++) dd[i] = ss[i];
}

int sys_rt_sigaction(int sig, const struct ksigaction *act, struct ksigaction *old, uint32_t size)
{
    if (size != 8 || sig < 1 || sig > NSIG) return -EINVAL;
    struct process *p = current;
    struct ksigaction *sa = &p->sigact[sig];

    if (old) {                                              // NULL = "don't report the old action"
        if (!uok_w(old, sizeof *old)) return -EFAULT;
        copy_words(old, sa, sizeof *old / 4);
    }
    if (act) {                                              // NULL = "just query"
        if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
        if (!uok_r(act, sizeof *act)) return -EFAULT;
        copy_words(sa, act, sizeof *sa / 4);
        sa->mask.w[0] &= ~STOP_KILL_MASK;
        if (sa->handler == SIG_IGN || (sa->handler == SIG_DFL && (default_ignored(sig) || sig == SIGCONT)))
            SET_DEL(p->pending, sig);
    }
    if (act) sigact_propagate(sig);
    return 0;
}

int sys_rt_sigprocmask(int how, const struct ksigset *set, struct ksigset *old, uint32_t size)
{
    if (size != 8) return -EINVAL;
    struct process *p = current;
    if (old) {
        if (!uok_w(old, sizeof *old)) return -EFAULT;
        old->w[0] = p->blocked.w[0]; old->w[1] = p->blocked.w[1];
    }
    if (set) {
        if (!uok_r(set, sizeof *set)) return -EFAULT;
        uint32_t w0 = set->w[0] & ~STOP_KILL_MASK, w1 = set->w[1];     // SIGKILL and SIGSTOP can't be blocked
        switch (how) {
        case 0: p->blocked.w[0] |= w0;  p->blocked.w[1] |= w1;  break;       // SIG_BLOCK
        case 1: p->blocked.w[0] &= ~w0; p->blocked.w[1] &= ~w1; break;       // SIG_UNBLOCK
        case 2: p->blocked.w[0] = w0;   p->blocked.w[1] = w1;   break;       // SIG_SETMASK
        default: return -EINVAL;
        }
    }
    return 0;                                                      // anything unblocked is delivered on the way out
}

int sys_rt_sigpending(struct ksigset *set, uint32_t size)
{
    if (size != 8) return -EINVAL;
    if (!uok_w(set, sizeof *set)) return -EFAULT;
    set->w[0] = current->pending.w[0] & current->blocked.w[0];
    set->w[1] = current->pending.w[1] & current->blocked.w[1];
    return 0;
}

int sys_rt_sigsuspend(const struct ksigset *mask, uint32_t size)
{
    if (size != 8) return -EINVAL;
    if (!uok_r(mask, sizeof *mask)) return -EFAULT;
    struct process *p = current;
    p->saved_mask = p->blocked;                                    // restored by sigreturn, or by signal_deliver if no handler runs
    p->has_saved_mask = 1;
    p->blocked.w[0] = mask->w[0] & ~STOP_KILL_MASK;
    p->blocked.w[1] = mask->w[1];
    while (!signal_pending(p)) proc_sleep_on(&p->pending);
    return -EINTR;
}

int sys_pause(void)
{
    while (!signal_pending(current)) proc_sleep_on(&current->pending);
    return -EINTR;
}

void sig_exec_reset(struct process *p)                              // caught signals go back to the default across execve
{
    for (int s = 1; s <= NSIG; s++)
        if (p->sigact[s].handler > SIG_IGN) { p->sigact[s].handler = SIG_DFL; p->sigact[s].restorer = 0; p->sigact[s].flags = 0; }
    p->has_saved_mask = 0;
}