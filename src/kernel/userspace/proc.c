// proc.c
#include "userspace/proc.h"
#include "userspace/elf.h"
#include "mem/vmm.h"
#include "fs/vfs.h"
#include "tty/tty.h"
#include "mem/pmm.h"
#include "userspace/ksignal.h"
#include "fs/mount.h"
#include "kabi.h"
#include "mem/gdt.h"
#include "term/term.h"
#include "idt/idt.h"

struct process *current;
static struct process procs[MAX_PROCS];
static struct process idle;              // the boot thread turns into this
static uint8_t kstacks[MAX_PROCS][KSTACK_SIZE] __attribute__((aligned(16)));
static int next_pid = 1;

struct image {
    struct elf_info prog;
    uint32_t entry_point;                           // where user mode starts: the interpreter's entry if there is one
    uint32_t at_base;                               // AT_BASE: the interpreter's load bias (0 = none)
    uint32_t mmap_base;                             // first free address below the loaded interpreter
};

extern void switch_context(uint32_t *save_esp, uint32_t new_esp);
extern void isr_return(void);

static void copy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void zero(void *d, uint32_t n)                { uint8_t *a = d; while (n--) *a++ = 0; }

static uint32_t next_userns = 4026532100u;

static void fpu_default(uint8_t *a)
{
    zero(a, 512);
    *(uint16_t *)a = 0x037F;                  // FCW: x87 exceptions masked
    *(uint32_t *)(a + 24) = 0x1F80;           // MXCSR: SSE exceptions masked
}

#define FXSAVE(p)  asm volatile("fxsave %0"  : "=m"(*(uint8_t (*)[512])(p)) : : "memory")
#define FXRSTOR(p) asm volatile("fxrstor %0" : : "m"(*(uint8_t (*)[512])(p)) : "memory")


#define USER_STACK_MAX (8u * 1024 * 1024)                        // same as the RLIMIT_STACK we report

int proc_count(void)                                    // used by sysinfo (procs) and /proc/loadavg
{
    int n = 0;
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state != P_UNUSED) n++;
    return n;
}

void creds_inherit(struct process *d, const struct process *s)
{
    d->uid = s->uid; d->euid = s->euid; d->suid = s->suid;
    d->gid = s->gid; d->egid = s->egid; d->sgid = s->sgid;
    d->ngroups = s->ngroups;
    for (int i = 0; i < NGROUPS_MAX; i++) d->groups[i] = s->groups[i];
}

int proc_ns_setup(struct process *p, uint32_t flags)
{
        if (flags & CLONE_NEWUSER) { p->ns_admin = 1; p->userns = next_userns++; }               // fake user namespace: the creator becomes admin of its own namespaces
    if (flags & CLONE_NEWNS) {
        struct mntns *n = ns_clone(mount_ns_of(p));
        if (!n) return -ENOMEM;
        if (p->ns) ns_put(p->ns);
        p->ns = n;
    }
    return 0;                                                   // PID/NET/IPC/UTS/CGROUP: accepted, shared with the parent
}

int proc_may_signal(const struct process *t)             // Linux: the sender's real or effective id must match the target's real or saved id
{
    const struct process *c = current;
    if (c->euid == 0) return 1;
    return c->uid == t->uid || c->uid == t->suid || c->euid == t->uid || c->euid == t->suid;
}

// A user-mode page fault below the stack: map the missing pages and let the instruction retry. 1 = handled.
int stack_grow_to(uint32_t addr)                       // no esp sanity check: for kernel-mode faults
{
    struct process *p = current;
    if (addr >= p->mm->stack_low || addr < USER_TOP - USER_STACK_MAX) return 0;

    uint32_t low = addr & ~0xFFFu;
    for (uint32_t a = low; a < p->mm->stack_low; a += PAGE_SIZE)
        if (vmm_virt_to_phys(p->mm->pd, a)) return 0;
    if (vmm_alloc_pages(p->mm->pd, low, (p->mm->stack_low - low) / PAGE_SIZE, PG_RW | PG_USER) < 0) return 0;
    p->mm->stack_low = low;
    return 1;
}

int stack_grow(struct regs *r, uint32_t addr)          // user-mode faults: also reject wild pointers far below esp
{
    if (addr + 65536 + 128 < r->useresp) return 0;
    return stack_grow_to(addr);
}

/* ---------- table helpers ---------- */

static void copy_words(void *d, const void *s, uint32_t nwords)
{
    volatile uint32_t *dd = d;
    const uint32_t *ss = s;
    for (uint32_t i = 0; i < nwords; i++) dd[i] = ss[i];
}

void sigact_propagate(int sig)                          // call after the current thread changed sigact[sig]
{
    if (sig < 1 || sig > NSIG) return;
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *q = &procs[i];
        if (q == current || q->state == P_UNUSED || q->state == P_ZOMBIE || q->tgid != current->tgid) continue;
        copy_words(&q->sigact[sig], &current->sigact[sig], sizeof(struct ksigaction) / 4);
    }
}


static struct process *find_pid(int pid)
{
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state != P_UNUSED && procs[i].pid == pid) return &procs[i];
    return 0;
}

struct process *proc_slot(int i) { return i >= 0 && i < MAX_PROCS ? &procs[i] : 0; }
struct process *proc_find(int pid) { return find_pid(pid); }

static int wait_match(const struct process *c, int pid)
{
    if (pid > 0)  return c->pid == pid;
    if (pid == 0) return c->pgid == current->pgid;
    if (pid == -1) return 1;
    return c->pgid == -pid;
}

static void release_resources(struct process *p)
{
    struct files *f = p->files;
    struct mm *m = p->mm;
    struct mntns *n = p->ns;
    p->files = &dead_files;
    p->mm = &dead_mm;
    p->ns = 0;
    if (p == current) vmm_switch(V2P(vmm_kernel_pd()));
    files_put(f);
    mm_put(m);
    if (n) ns_put(n);                                           
}

static void thread_clear_tid(struct process *t)          // pthread_join waits on this word
{
    if (t->clear_child_tid) {
        futex_wake_user(t->mm->pd, t->clear_child_tid, 1);
        t->clear_child_tid = 0;
    }
}

static void thread_kill(struct process *q)               // q != current, never runs again
{
    futex_cancel(q);
    release_resources(q);
    q->state = P_UNUSED;
}

static struct process *proc_alloc(void)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *p = &procs[i];
        if (p->state != P_UNUSED) continue;
        zero(p, sizeof *p);
        p->pid        = next_pid++;
        fpu_default(p->fpu);
        p->kstack_top = (uint32_t)kstacks[i] + KSTACK_SIZE;
        p->slice      = SLICE_TICKS;
        p->tgid       = p->pid; 
        return p;                        // still P_UNUSED until the caller finishes setup
    }
    return 0;
}

static void user_write(uint32_t *pd, uint32_t va, const void *src, uint32_t n)
{
    const uint8_t *s = src;
    while (n) {
        uint32_t chunk = PAGE_SIZE - (va & 0xFFF);
        if (chunk > n) chunk = n;
        copy(kmap(KM_A, vmm_virt_to_phys(pd, va)), s, chunk);       // via the direct map: pd isn't active
        va += chunk; s += chunk; n -= chunk;
    }
}

static void close_all_fds(struct process *p)
{
    for (int i = 0; i < MAX_FDS; i++) {
        struct file *f = p->files->fds[i];
        p->files->fds[i] = 0;                         // clear the slot first, then drop the reference
        if (f) file_put(f);
    }
}

static void copy_regs(struct regs *d, const struct regs *s)
{
    volatile uint32_t *dd = (volatile uint32_t *)d;
    const uint32_t *ss = (const uint32_t *)s;
    for (uint32_t i = 0; i < sizeof(struct regs) / 4; i++) dd[i] = ss[i];
} // needed because with normal copy GCC add SSE instructions

/* Lay out the kernel stack so the first switch_context "returns" into isr_return,
 * which pops `frame` and irets into ring 3. */
static void setup_kstack(struct process *p, const struct regs *frame)
{
    struct regs *f = (struct regs *)(p->kstack_top - sizeof *f);
    copy_regs(f, frame);            // was: *f = *frame;
    uint32_t *sp = (uint32_t *)f;
    *--sp = (uint32_t)isr_return;
    *--sp = 0; *--sp = 0; *--sp = 0; *--sp = 0;       // ebp, ebx, esi, edi
    p->ksp = (uint32_t)sp;
}

#define AUXV_PAIRS 18

/* ---------- initial user stack: argc, argv, envp, auxv ---------- */

static uint32_t build_user_stack(uint32_t *pd, const char *path, const struct exec_args *ea, const struct image *im)
{
    if (vmm_alloc_pages(pd, USER_TOP - USER_STACK_PAGES * PAGE_SIZE, USER_STACK_PAGES, PG_RW | PG_USER) < 0) return 0;

    uint32_t sp = USER_TOP;

    sp -= ea->total;
    uint32_t strs = sp;
    user_write(pd, strs, ea->buf, ea->total);

    uint32_t plen = 0; while (path[plen]) plen++; plen++;
    sp -= plen;
    uint32_t execfn = sp;
    user_write(pd, sp, path, plen);

    sp -= 5;
    uint32_t platform = sp;
    user_write(pd, sp, "i686", 5);

    static uint32_t seed = 0x2545F491u;                      // NOT secure: only seeds musl's stack canary
    uint8_t rnd[16];
    seed ^= ticks * 2654435761u;
    for (int i = 0; i < 16; i++) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; rnd[i] = seed >> 24; }
    sp -= 16;
    uint32_t random_va = sp;
    user_write(pd, sp, rnd, 16);

    uint32_t nwords = 1 + (ea->argc + 1) + (ea->envc + 1) + AUXV_PAIRS * 2;
    sp -= nwords * 4;
    sp &= ~15u;                                              // 16-byte aligned esp at entry

    uint32_t tab[1 + 257 + 257 + AUXV_PAIRS * 2];            // argc + envc <= 256 is enforced by execve
    uint32_t n = 0, off = 0;
    tab[n++] = ea->argc;
    for (int i = 0; i < ea->argc; i++) { tab[n++] = strs + off; while (ea->buf[off++]) ; }
    tab[n++] = 0;
    for (int i = 0; i < ea->envc; i++) { tab[n++] = strs + off; while (ea->buf[off++]) ; }
    tab[n++] = 0;

#define AUX(t, v) do { tab[n++] = (t); tab[n++] = (v); } while (0)
    AUX(3, im->prog.phdr);  AUX(4, im->prog.phent);  AUX(5, im->prog.phnum);  AUX(6, PAGE_SIZE);   // PHDR PHENT PHNUM PAGESZ
    AUX(7, im->at_base);         AUX(8, 0);          AUX(9, im->prog.entry);                        // BASE FLAGS ENTRY
    AUX(11, ea->ruid); AUX(12, ea->euid); AUX(13, ea->rgid); AUX(14, ea->egid);                                  // uid euid gid egid
    AUX(15, platform); AUX(16, 0);         AUX(17, TIMER_HZ);                        // PLATFORM HWCAP CLKTCK
    AUX(23, ea->secure);        AUX(25, random_va); AUX(31, execfn);                          // SECURE RANDOM EXECFN
    AUX(0, 0);                                                                       // AT_NULL

    user_write(pd, sp, tab, n * 4);
    return sp;
}

static int load_image(uint32_t *pd, const uint8_t *elf, uint32_t size, struct image *im)
{
    im->mmap_base = MMAP_TOP;
    im->at_base = 0;
    if (elf_load(pd, elf, size, PIE_BASE, &im->prog) < 0) return -8;               // ENOEXEC
    im->entry_point = im->prog.entry;
    if (!im->prog.has_interp) return 0;

    struct inode *root = vfs_root(), *in;
    int r = vfs_walk(root, "", im->prog.interp, 1, &in, 0, 0);
    iput(root);
    if (r < 0) return -2;                                                          // ENOENT: the dynamic linker isn't installed
    uint8_t *ibuf;
    int isz = vfs_load(in, &ibuf);
    iput(in);
    if (isz < 0) return isz;

    uint32_t lo, hi;
    struct elf_info ii;
    if (elf_span(ibuf, (uint32_t)isz, &lo, &hi) < 0) { kfree(ibuf); return -8; }
    uint32_t base = MMAP_TOP - (hi - lo);                                          // the loader sits at the top of the mmap area
    r = elf_load(pd, ibuf, (uint32_t)isz, base, &ii);
    kfree(ibuf);
    if (r < 0) return -8;

    im->at_base = ii.bias;
    im->entry_point = ii.entry;
    im->mmap_base = base;                                                          // libraries get mapped below it
    return 0;
}

/* ---------- creating processes ---------- */

int proc_spawn_init(const uint8_t *elf, uint32_t size, const char *name)
{
    struct process *p = proc_alloc();
    if (!p) return -1;
    uint32_t *pd = vmm_new_address_space();
    if (!pd) return -1;
    p->mm = mm_new(pd);
    if (!p->mm) { vmm_destroy_address_space(pd); return -1; }
    p->files = files_new();
    if (!p->files) goto fail;

    struct image im;
    if (load_image(pd, elf, size, &im) < 0) goto fail;

    uint32_t nl = 0; while (name[nl]) nl++;
    struct exec_args ea = { 1, 0, nl + 1, (char *)name };
    uint32_t sp = build_user_stack(pd, name, &ea, &im);
    if (!sp) goto fail;

    p->cmdlen = nl + 1;
    copy(p->cmdline, name, nl + 1 < 256 ? nl + 1 : 255);

    p->mm->brk_start = p->mm->brk = im.prog.brk;
    p->mm->mmap_base = im.mmap_base;
    p->mm->stack_low = USER_TOP - USER_STACK_PAGES * PAGE_SIZE;
    p->ppid = 0;
    p->umask = 022;
    p->pgid = p->sid = p->pid;
    for (int i = 0; i < 15 && name[i]; i++) p->name[i] = name[i];

    struct regs f;
    zero(&f, sizeof f);
    f.ds = f.es = f.fs = f.gs = 0x23;
    f.eip = im.entry_point; f.cs = 0x1B; f.eflags = 0x202; f.useresp = sp; f.ss = 0x23;
    setup_kstack(p, &f);
    for (int i = 0; i < 3; i++) p->files->fds[i] = file_get(console_file);
    p->state = P_READY;
    return p->pid;
fail:
    if (p->files) files_put(p->files);
    mm_put(p->mm);
    p->mm = 0; p->files = 0;
    return -1;
}

void proc_sleep_on(void *chan)
{
    current->wchan = chan;
    current->state = P_BLOCKED;
    schedule();
}

int proc_can_sleep(void) { return current && current != &idle; }

void proc_wakeup(void *chan)
{
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state == P_BLOCKED && procs[i].wchan == chan) procs[i].state = P_READY;
}

int proc_fork_ns(struct regs *r, uint32_t flags, uint32_t stack)
{
    if ((flags & NS_FLAGS) && !(current->euid == 0 || (flags & CLONE_NEWUSER) || current->ns_admin)) return -EPERM;
    struct process *c = proc_alloc();
    if (!c) return -11;                                   // EAGAIN
    c->mm = mm_fork(current->mm);
    if (!c->mm) { print("[fork failed: out of memory, %u free frames]\n", pmm_free_frames()); return -12; }
    FXSAVE(c->fpu);
    creds_inherit(c, current);
    c->files = files_fork(current->files);
    if (!c->files) { mm_put(c->mm); c->mm = 0; return -12; }

    c->ns = current->ns ? ns_get(current->ns) : 0;
    c->ns_admin = current->ns_admin;
    c->userns = current->userns;
    if (flags & NS_FLAGS) {
        int e = proc_ns_setup(c, flags);
        if (e < 0) {
            if (c->ns) ns_put(c->ns);
            c->ns = 0;
            files_put(c->files); mm_put(c->mm); c->files = 0; c->mm = 0;
            return e;
        }
    }

    c->ppid  = current->tgid;
    c->umask = current->umask;
    copy_words(c->tls, current->tls, sizeof c->tls / 4);
    copy(c->name, current->name, sizeof c->name);
    copy(c->cwd, current->cwd, sizeof c->cwd);
    copy(c->cmdline, current->cmdline, sizeof c->cmdline);
    c->cmdlen = current->cmdlen;
    copy(c->exe, current->exe, sizeof c->exe);
    c->pgid = current->pgid;
    c->sid  = current->sid;
    copy_words(&c->blocked, &current->blocked, sizeof c->blocked / 4);
    copy_words(c->sigact, current->sigact, sizeof c->sigact / 4);

    struct regs f;
    copy_regs(&f, r);
    f.eax = 0;
    if (stack) f.useresp = stack;                         // clone() with a new stack: the child runs on it, as on Linux
    setup_kstack(c, &f);
    c->state = P_READY;
    return c->pid;
}
int proc_fork(struct regs *r) { return proc_fork_ns(r, 0, 0); }

#define CLONE_VM            0x00000100
#define CLONE_FILES         0x00000400
#define CLONE_THREAD        0x00010000
#define CLONE_SETTLS        0x00080000
#define CLONE_PARENT_SETTID 0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID  0x01000000

/* musl's __clone on i386 builds a struct user_desc whose entry_number is the parent's %gs slot (6..8);
 * the child gets its OWN copy of that slot with the new base, like set_thread_area does. */
static int clone_tls(struct process *c, uint32_t uptr)
{
    if (!vmm_user_range_ok(current->mm->pd, uptr, 16, 1)) return -14;
    uint32_t *u = (uint32_t *)uptr;                       // entry_number, base_addr, limit, flags
    int idx = (int)u[0];
    if (idx >= 6 && idx <= 8) idx -= 6;
    else { for (idx = 0; idx < 3 && c->tls[idx].present; idx++) ; if (idx == 3) return -3; }
    c->tls[idx].base    = u[1];
    c->tls[idx].limit   = u[2];
    c->tls[idx].pages   = (u[3] >> 4) & 1;
    c->tls[idx].present = !((u[3] >> 5) & 1);
    u[0] = 6 + idx;
    return 0;
}

int proc_clone(struct regs *r, uint32_t flags, uint32_t stack, uint32_t ptid, uint32_t tls, uint32_t ctid)
{
    if (!(flags & CLONE_VM) || !stack) return -22;        // only pthread-style clones
    if ((flags & CLONE_PARENT_SETTID) && !vmm_user_range_ok(current->mm->pd, ptid, 4, 1)) return -14;
    if ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) && !vmm_user_range_ok(current->mm->pd, ctid, 4, 1)) return -14;

    struct process *c = proc_alloc();
    if (!c) return -11;
    creds_inherit(c, current);
    copy_words(c->tls, current->tls, sizeof c->tls / 4);
    if (flags & CLONE_SETTLS) { int e = clone_tls(c, tls); if (e < 0) return e; }

    c->mm    = mm_get(current->mm);
    FXSAVE(c->fpu);
    c->files = (flags & CLONE_FILES) ? files_get(current->files) : files_fork(current->files);
    c->ns = current->ns ? ns_get(current->ns) : 0;
    c->ns_admin = current->ns_admin;
    c->userns = current->userns;
    if (!c->files) { mm_put(c->mm); c->mm = 0; return -12; }

    c->tgid  = current->tgid;
    c->ppid  = 0;                                         // never matched by wait4
    c->umask = current->umask;
    c->pgid  = current->pgid;
    c->sid   = current->sid;
    copy(c->name, current->name, sizeof c->name);
    copy(c->cwd, current->cwd, sizeof c->cwd);
    copy_words(&c->blocked, &current->blocked, sizeof c->blocked / 4);
    copy_words(c->sigact, current->sigact, sizeof c->sigact / 4);
    copy(c->cmdline, current->cmdline, sizeof c->cmdline);
    c->cmdlen = current->cmdlen;
    copy(c->exe, current->exe, sizeof c->exe);
    if (flags & CLONE_CHILD_CLEARTID) c->clear_child_tid = ctid;

    if (flags & CLONE_PARENT_SETTID) *(uint32_t *)ptid = (uint32_t)c->pid;
    if (flags & CLONE_CHILD_SETTID)  *(uint32_t *)ctid = (uint32_t)c->pid;    // shared address space

    struct regs f;
    copy_regs(&f, r);
    f.eax = 0;
    f.useresp = stack;                                    // musl pushed the start function and its argument there
    setup_kstack(c, &f);
    c->state = P_READY;
    return c->pid;
}

void terminate(struct process *p, int status)     // p is a group leader
{
    tty_release_owner(p->pid);
    futex_cancel(p);
    release_resources(p);

    for (int i = 0; i < MAX_PROCS; i++) {                 // orphans are adopted by init
        struct process *q = &procs[i];
        if (q->state != P_UNUSED && q != p && q->ppid == p->pid) {
            q->ppid = 1;
            if (q->state == P_ZOMBIE) proc_wake_parent(q);
        }
    }
    p->status = status;
    p->state  = P_ZOMBIE;
    struct process *par = find_pid(p->ppid);
    if (par) sig_send(par, SIGCHLD);
    proc_wake_parent(p);
}


 void __attribute__((noreturn)) finish_current(void)      // unchanged from your version
{
    if (current->pid == 1) {
        uint32_t hu, hf, hb;
        kheap_stats(&hu, &hf, &hb);
        print("\n[init exited, status %X]\nfree frames: %u, heap used: %u\n", current->status, pmm_free_frames(), hu);
        for (;;) asm volatile("cli; hlt");
    }
    schedule();
    for (;;) asm volatile("hlt");
}


static void __attribute__((noreturn)) group_exit(int status)
{
    struct process *me = current, *leader = find_pid(me->tgid);
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *q = &procs[i];
        if (q->state == P_UNUSED || q == me || q == leader || q->tgid != me->tgid) continue;
        thread_kill(q);
    }
    if (me == leader) { terminate(me, status); finish_current(); }

    terminate(leader, status);                            // a non-leader ended the group: the leader becomes the zombie
    release_resources(me);                                // my references are the last ones: frees the address space
    me->state = P_UNUSED;
    schedule();
    for (;;) asm volatile("hlt");
}

static void __attribute__((noreturn)) thread_exit(void)  // a non-leader thread leaves; nobody waits for it
{
    struct process *me = current;
    thread_clear_tid(me);
    release_resources(me);
    me->state = P_UNUSED;                                 // safe: nothing else runs until schedule() switches away
    schedule();
    for (;;) asm volatile("hlt");
}

void proc_exit_group(int code) { group_exit((code & 0xFF) << 8); }

int proc_exec(struct regs *r, const uint8_t *elf, uint32_t size, const char *path, const struct exec_args *ea)
{
    /* 1. build the new image; on any failure the old one is untouched */
    if (current->mm->refs > 1) {
        if (current->pid != current->tgid) return -38;
        for (int i = 0; i < MAX_PROCS; i++) {
            struct process *q = &procs[i];
            if (q->state != P_UNUSED && q != current && q->tgid == current->tgid) thread_kill(q);
        }
    }
    uint32_t *pd = vmm_new_address_space();
    if (!pd) return -12;                                      // ENOMEM

    struct image im;
    int lr = load_image(pd, elf, size, &im);                  // program, and its interpreter if it has one
    if (lr < 0) { vmm_destroy_address_space(pd); return lr; }

    uint32_t sp = build_user_stack(pd, path, ea, &im);
    if (!sp) { vmm_destroy_address_space(pd); return -12; }

    /* 2. point of no return */
    struct mm *m = current->mm;     
    uint32_t *old = m->pd;
    m->pd = pd;
    vmm_switch(V2P(pd));
    vmm_destroy_address_space(old);
    vma_free_all(m);

    current->ns_admin = 0;

    fpu_default(current->fpu); FXRSTOR(current->fpu);
    sig_exec_reset(current);

                        // below the interpreter, not MMAP_TOP
    current->clear_child_tid = 0;
    current->euid = ea->euid; current->suid = ea->euid;
    current->egid = ea->egid; current->sgid = ea->egid;
    m->brk_start = m->brk = im.prog.brk;
    m->mmap_base = im.mmap_base;
    m->stack_low = USER_TOP - USER_STACK_PAGES * PAGE_SIZE;
    for (int i = 0; i < 3; i++) current->tls[i].present = 0;
    apply_tls(current);

    const char *base = path;
    for (const char *s = path; *s; s++) if (*s == '/') base = s + 1;
    int k = 0;
    while (k < 15 && base[k]) { current->name[k] = base[k]; k++; }
    current->name[k] = 0;

    int off = 0, cl = 0;
    for (int i = 0; i < ea->argc; i++) {
        int l = 0; while (ea->buf[off + l]) l++;
        l++;                                                   // include the NUL
        for (int k = 0; k < l && cl < 255; k++) current->cmdline[cl++] = ea->buf[off + k];
        off += l;
    }
    current->cmdlen = cl;
    int e = 0; while (e < 127 && path[e]) { current->exe[e] = path[e]; e++; }
    current->exe[e] = 0;

    struct files *fl = current->files;
    for (int i = 0; i < MAX_FDS; i++)
        if (CLOEXEC_GET(current, i) && fl->fds[i]) { struct file *f = fl->fds[i]; fl->fds[i] = 0; file_put(f); }
    for (int i = 0; i < MAX_FDS / 32; i++) fl->cloexec[i] = 0;

    /* 3. restart user mode in the new image when this syscall returns */
    r->ds = r->es = r->fs = r->gs = 0x23;
    r->eip = im.entry_point;                                  // the interpreter's entry for dynamic programs
    r->useresp = sp;
    r->eflags = 0x202;
    r->eax = r->ebx = r->ecx = r->edx = r->esi = r->edi = r->ebp = 0;
    return 0;
}

void proc_block_tty(void)
{
    current->state = P_TTYWAIT;
    schedule();
}

void proc_wake_tty(void)
{
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state == P_TTYWAIT) procs[i].state = P_READY;
}

/* ---------- termination ---------- */

void proc_wake_parent(struct process *p)
{
    struct process *par = find_pid(p->ppid);
    if (par && par->state == P_WAITING && (par->wait_pid < 0 || par->wait_pid == p->pid))
        par->state = P_READY;
}

void proc_exit(int code)
{
    if (current->pid != current->tgid) thread_exit();     // SYS_exit from a thread: only this thread
    group_exit((code & 0xFF) << 8);                       // the leader exiting takes the rest down with it
}
void proc_kill(int sig)        { group_exit(sig & 0x7F); }    // a fatal signal kills the whole process

int proc_kill_pid(int pid, int sig)
{
    if (sig < 0 || sig > NSIG) return -EINVAL;
    int found = 0, denied = 0, allowed = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *q = &procs[i];
        if (q->state == P_UNUSED || q->state == P_ZOMBIE) continue;
        if (pid <= 0 && q->pid != q->tgid) continue;
        int match = pid > 0  ? q->pid == pid
                  : pid == 0 ? q->pgid == current->pgid
                  : pid == -1 ? (q->pid != 1 && q != current)
                  : q->pgid == -pid;
        if (!match) continue;
        found = 1;
        if (!proc_may_signal(q)) { denied = 1; continue; }
        allowed = 1;
        if (sig) sig_send(q, sig);
    }
    if (!found) return -ESRCH;
    return (denied && !allowed) ? -EPERM : 0;
}

int proc_setpgid(int pid, int pgid)
{
    struct process *p = pid ? find_pid(pid) : current;
    if (!p || (p != current && p->ppid != current->pid)) return -ESRCH;
    if (p->sid != current->sid || p->pid == p->sid) return -EPERM;               // a session leader keeps its group
    if (pgid < 0) return -EINVAL;
    if (pgid == 0) pgid = p->pid;
    if (pgid != p->tgid) {                                                        // joining a group: it must exist in this session
        int ok = 0;
        for (int i = 0; i < MAX_PROCS; i++)
            if (procs[i].state != P_UNUSED && procs[i].pgid == pgid && procs[i].sid == p->sid) ok = 1;
        if (!ok) return -EPERM;
    }
    p->pgid = pgid;
    return 0;
}

int proc_getppid(void) { struct process *l = find_pid(current->tgid); return l ? l->ppid : 0; }
int proc_getpgid(int pid) { struct process *p = pid ? find_pid(pid) : current; return p ? p->pgid : -ESRCH; }
int proc_getsid(int pid)  { struct process *p = pid ? find_pid(pid) : current; return p ? p->sid : -ESRCH; }
int proc_setsid(void)
{
    if (current->pgid == current->pid) return -EPERM;
    current->sid = current->pgid = current->pid;
    return current->sid;
}

int proc_wait4(int pid, int *status, int options)
{
    if (status && !vmm_user_range_ok(current->mm->pd, (uint32_t)status, 4, 1)) return -EFAULT;
    for (;;) {
        int have_child = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            struct process *p = &procs[i];
             if (p->state == P_UNUSED || p->ppid != current->tgid || !wait_match(p, pid)) continue;
            have_child = 1;
            if (p->state == P_ZOMBIE) {
                int cpid = p->pid;
                if (status) *status = p->status;
                p->state = P_UNUSED;
                return cpid;
            }
            if ((options & 2) && p->state == P_STOPPED && !p->stop_reported) {       // WUNTRACED
                p->stop_reported = 1;
                if (status) *status = (p->stop_sig << 8) | 0x7F;
                return p->pid;
            }
            if ((options & 8) && p->cont_pending) {                                  // WCONTINUED
                p->cont_pending = 0;
                if (status) *status = 0xFFFF;
                return p->pid;
            }
        }
        if (!have_child) return -ECHILD;
        if (options & 1) return 0;                                                   // WNOHANG
        current->wait_pid = pid > 0 ? pid : -1;
        current->state = P_WAITING;
        schedule();
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

void proc_sleep_ticks(uint32_t t)
{
    current->wake_tick = ticks + t;
    current->state = P_SLEEPING;
    schedule();
}

/* ---------- TLS (set_thread_area) ---------- */

void apply_tls(struct process *p)
{
    for (int i = 0; i < 3; i++) {
        if (p->tls[i].present) gdt_set_tls(i, p->tls[i].base, p->tls[i].limit, p->tls[i].pages);
        else                   gdt_clear_tls(i);
    }
}

/* ---------- the scheduler ---------- */

static void switch_to(struct process *next)
{
    struct process *prev = current;
    current = next;
    next->state = P_RUNNING;
    next->slice = SLICE_TICKS;
    tss_set_kernel_stack(next->kstack_top);               // idle's is 0: it never enters ring 3
    apply_tls(next);
    FXSAVE(prev->fpu);
    FXRSTOR(next->fpu);
    vmm_switch(V2P(next->mm->pd));
    switch_context(&prev->ksp, next->ksp);                // returns here when `prev` is scheduled again
}

void schedule(void)                                       // round robin; always called with IF=0
{
    struct process *prev = current;
    struct process *next = 0;
    int start = (prev == &idle) ? -1 : (int)(prev - procs);

    for (int i = 1; i <= MAX_PROCS; i++) {
        struct process *p = &procs[(start + i) % MAX_PROCS];
        if (p->state == P_READY) { next = p; break; }
    }
    if (!next) {
        if (prev->state == P_RUNNING) return;             // nothing else to run: keep going
        next = &idle;
    }
    if (prev->state == P_RUNNING) prev->state = P_READY;
    switch_to(next);
}

void sched_tick(struct regs *r)                           // called from the timer IRQ
{
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *p = &procs[i];
        if (p->state == P_SLEEPING && (int32_t)(ticks - p->wake_tick) >= 0) p->state = P_READY;
        if (p->alarm_tick && p->state != P_UNUSED && p->state != P_ZOMBIE && (int32_t)(ticks - p->alarm_tick) >= 0) {
            p->alarm_tick = p->itimer_interval ? p->alarm_tick + p->itimer_interval : 0;
            sig_send(p, SIGALRM);
        }
    }
    if (current == &idle) { schedule(); return; }         // idle yields to anything runnable
    if (!(r->cs & 3)) return;                             // never preempt kernel code
    if (--current->slice <= 0) { current->slice = SLICE_TICKS; schedule(); }
}

void sched_init(void)
{
    zero(&idle, sizeof idle);
    idle.state = P_RUNNING;
    dead_mm.pd = vmm_kernel_pd();
    fpu_default(idle.fpu);
    idle.mm = &dead_mm;
    idle.files = &dead_files;
    current = &idle;
}