#pragma once
#include "common.h"
#include "idt/idt.h"

#define NSIG 64
#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGILL   4
#define SIGTRAP  5
#define SIGABRT  6
#define SIGBUS   7
#define SIGFPE   8
#define SIGKILL  9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG  23
#define SIGWINCH 28

#define SIG_DFL 0u
#define SIG_IGN 1u
#define SA_NOCLDSTOP 0x00000001u
#define SA_NOCLDWAIT 0x00000002u
#define SA_SIGINFO   0x00000004u
#define SA_RESTORER  0x04000000u
#define SA_ONSTACK   0x08000000u
#define SA_RESTART   0x10000000u
#define SA_NODEFER   0x40000000u
#define SA_RESETHAND 0x80000000u

struct ksigset    { uint32_t w[2]; };
struct ksigaction { uint32_t handler, flags, restorer; struct ksigset mask; };   // kernel i386 layout (20 bytes)

#define SET_HAS(s, sig) ((s).w[((sig) - 1) >> 5] & (1u << (((sig) - 1) & 31)))
#define SET_ADD(s, sig) ((s).w[((sig) - 1) >> 5] |= (1u << (((sig) - 1) & 31)))
#define SET_DEL(s, sig) ((s).w[((sig) - 1) >> 5] &= ~(1u << (((sig) - 1) & 31)))

struct process;
int  sig_send(struct process *p, int sig);
void sig_send_pgrp(int pgid, int sig);
void sig_force(int sig, uint32_t code, uint32_t addr);       // synchronous fault: can't be blocked or ignored
int  signal_pending(const struct process *p);                 // an unblocked signal is waiting
void signal_deliver(struct regs *r);                          // call when returning to user mode
void sig_exec_reset(struct process *p);

int  sys_rt_sigreturn(struct regs *r, int old_style);
int  sys_rt_sigaction(int sig, const struct ksigaction *act, struct ksigaction *old, uint32_t size);
int  sys_rt_sigprocmask(int how, const struct ksigset *set, struct ksigset *old, uint32_t size);
int  sys_rt_sigpending(struct ksigset *set, uint32_t size);
int  sys_rt_sigsuspend(const struct ksigset *mask, uint32_t size);
int  sys_pause(void);