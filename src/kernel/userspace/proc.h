// proc.h
#ifndef PROC_H
#define PROC_H
#include "common.h"
#include "idt/idt.h"
#include "fs/file.h"
#include "userspace/ksignal.h"
#include "userspace/elf.h"
#include "mem/kheap.h"

#include "mem/shobj.h"

#define MAX_PROCS     128
#define KSTACK_SIZE   16384
#define TIMER_HZ      100
#define NGROUPS_MAX 16
#define SLICE_TICKS   5                  // 50 ms
#define PIE_BASE 0x08048000u  
#define MMAP_TOP      0xB8000000u        // anonymous mmap grows down from here...
#define MMAP_BOTTOM   0x60000000u        // ...to here; brk grows up to here
#define CLOEXEC_GET(p, i) (((p)->files->cloexec[(i) >> 5] >> ((i) & 31)) & 1)
#define CLOEXEC_SET(p, i) ((p)->files->cloexec[(i) >> 5] |=  (1u << ((i) & 31)))
#define CLOEXEC_CLR(p, i) ((p)->files->cloexec[(i) >> 5] &= ~(1u << ((i) & 31)))

enum { P_UNUSED, P_READY, P_RUNNING, P_SLEEPING, P_WAITING, P_ZOMBIE, P_TTYWAIT, P_BLOCKED, P_STOPPED };

struct tls_slot { uint32_t base, limit; uint8_t pages, present; };

struct mntns;
#define CLONE_NEWNS     0x00020000
#define CLONE_NEWCGROUP 0x02000000
#define CLONE_NEWUTS    0x04000000
#define CLONE_NEWIPC    0x08000000
#define CLONE_NEWUSER   0x10000000
#define CLONE_NEWPID    0x20000000
#define CLONE_NEWNET    0x40000000
#define NS_FLAGS (CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET)

struct exec_args {                     // argv strings followed by envp strings, packed
    int argc, envc;
    uint32_t total;
    char *buf;
    uint32_t ruid, euid, rgid, egid;      // what the process will have after exec
    int      secure;    
};

struct vma {
    struct vma   *next;
    uint32_t      start, end;       // page aligned, [start, end)
    uint32_t      flags;            // PG_USER | PG_RW as from prot_flags(); 0 = PROT_NONE
    char path[48];
    struct shobj *shm;
    struct inode *file;             // NULL = anonymous (zero-filled)
    uint32_t      off;              // file offset of `start`
};

struct mm {
    int       refs;
    uint32_t *pd;
    uint32_t  brk_start, brk, mmap_base, stack_low;
    struct vma *vmas;
};

struct files {
    int          refs;
    uint32_t     cloexec[MAX_FDS / 32];
    struct file *fds[MAX_FDS];
};

extern struct mm dead_mm;         /* stand-ins for zombies and idle, so scans of procs[] never see NULL */
extern struct files dead_files;

#define STACK_MAX (8u * 1024 * 1024)

struct process {
    int       pid, ppid, state;
    uint32_t  ksp, kstack_top;
    int       slice;
    uint32_t  wake_tick;
    int       status;                    // wait()-style: (code << 8) or signal number
    int       wait_pid;
    uint32_t  clear_child_tid;
    struct tls_slot tls[3];
    char cmdline[256];                    // argv, NUL-separated, for /proc/N/cmdline
    uint32_t userns;
    int  cmdlen;
    char exe[128];                        // the path passed to execve, for /proc/N/exe
    char      name[16];
    struct mm    *mm;
    struct mntns *ns;                  // NULL = the initial namespace
    int           ns_admin;            // "root of its own user namespace": may mount inside its own mount namespace
    struct files *files;
    int           tgid;
    uint32_t umask;
    void *wchan;
    uint32_t uid, euid, suid, gid, egid, sgid;
    int      ngroups;
    uint32_t groups[NGROUPS_MAX];
    char cwd[128];
    int pgid, sid;
    uint8_t fpu[512] __attribute__((aligned(16)));
    struct ksigset pending, blocked, saved_mask;
    int has_saved_mask;
    struct ksigaction sigact[NSIG + 1];
    uint32_t syscall_nr;                  // the syscall in progress, for restarting
    uint32_t fault_code, fault_addr;      // for the siginfo of a forced signal
    int stop_sig, stop_reported, cont_pending;
    uint32_t alarm_tick, itimer_interval;
    uint32_t sleep_left_ms;    
};

extern struct process *current;
extern volatile uint32_t ticks;

struct mm    *mm_new(uint32_t *pd);   struct mm    *mm_get(struct mm *m);   void mm_put(struct mm *m);   struct mm    *mm_fork(struct mm *m);
struct files *files_new(void);        struct files *files_get(struct files *f); void files_put(struct files *f); struct files *files_fork(struct files *f);

void sched_init(void);
void sched_tick(struct regs *r);
void schedule(void);
void timer_init(void);
int vma_add(struct mm *m, uint32_t start, uint32_t end, uint32_t flags, struct inode *file, uint32_t off, struct shobj *shm);
int  vma_remove_range(struct mm *m, uint32_t start, uint32_t end);
int  vma_protect(struct mm *m, uint32_t start, uint32_t end, uint32_t flags);
struct vma *vma_find(struct mm *m, uint32_t addr);
int  vma_fault(uint32_t addr, int write);
int  vma_clone(struct mm *dst, struct mm *src);
void vma_free_all(struct mm *m);
int proc_exec(struct regs *r, const uint8_t *elf, uint32_t size, const char *path, const struct exec_args *ea);
int  proc_spawn_init(const uint8_t *elf, uint32_t size, const char *name);
void creds_inherit(struct process *dst, const struct process *src);
int  proc_may_signal(const struct process *target);
int  proc_fork(struct regs *r);
int proc_fork_ns(struct regs *r, uint32_t flags, uint32_t stack);   
int proc_ns_setup(struct process *p, uint32_t flags);
int  proc_wait4(int pid, int *status, int options);
void vma_set_path(struct vma *v, const char *p);
int  proc_kill_pid(int pid, int sig);
void proc_sleep_ticks(uint32_t t);
void proc_exit(int code) __attribute__((noreturn));
void proc_kill(int sig)  __attribute__((noreturn));   // current process dies from a signal
void apply_tls(struct process *p);
void proc_block_tty(void);
void proc_wake_tty(void);
int stack_grow(struct regs *r, uint32_t addr);
int stack_grow_to(uint32_t addr);
void proc_sleep_on(void *chan);
void proc_wakeup(void *chan);
void sigact_propagate(int sig);
struct process *proc_slot(int i);
struct process *proc_find(int pid);
void proc_wake_parent(struct process *child);
int  proc_setpgid(int pid, int pgid);
int  proc_getpgid(int pid);
int  proc_getsid(int pid);
int  proc_setsid(void);
int  proc_can_sleep(void);
int  proc_clone(struct regs *r, uint32_t flags, uint32_t stack, uint32_t ptid, uint32_t tls, uint32_t ctid);
void proc_exit_group(int code);
int  proc_getppid(void);
void futex_cancel(struct process *p);
int  futex_wake_user(uint32_t *pd, uint32_t uaddr, int n);
#endif