#include "userspace/proc.h"
#include "mem/vmm.h"
#include "mem/kheap.h"
#include "fs/file.h"

struct mm *mm_new(uint32_t *pd) {
    struct mm *m = kzalloc(sizeof *m);
    if (m) { m->refs = 1; m->pd = pd; }
    return m;
}
struct mm *mm_get(struct mm *m) { m->refs++; return m; }
void mm_put(struct mm *m) {
    if (--m->refs > 0) return;
    vmm_destroy_address_space(m->pd);   /* must not be the active CR3: see proc_exit */
    vma_free_all(m);
    kfree(m);
}

struct mm    dead_mm    = { .refs = 1 << 30 };
struct files dead_files = { .refs = 1 << 30 };

/* fork: copy the address space and the descriptor table */
struct mm *mm_fork(struct mm *old) {
    uint32_t *pd = vmm_clone_address_space(old->pd);
    if (!pd) return 0;
    struct mm *m = mm_new(pd);
    if (!m) { vmm_destroy_address_space(pd); return 0; }
    m->brk_start = old->brk_start; m->brk = old->brk;
    m->mmap_base = old->mmap_base; m->stack_low = old->stack_low;
    if (vma_clone(m, old) < 0) { mm_put(m); return 0; }
    return m;
}

struct files *files_new(void) {
    struct files *f = kzalloc(sizeof *f);
    if (f) f->refs = 1;
    return f;
}
struct files *files_get(struct files *f) { f->refs++; return f; }
void files_put(struct files *f) {
    if (--f->refs > 0) return;
    for (int i = 0; i < MAX_FDS; i++)
        if (f->fds[i]) file_put(f->fds[i]);
    kfree(f);
}
struct files *files_fork(struct files *old) {
    struct files *f = files_new();
    if (!f) return 0;
    for (int i = 0; i < MAX_FDS; i++)
        if (old->fds[i]) f->fds[i] = file_get(old->fds[i]);
    for (int i = 0; i < MAX_FDS / 32; i++) f->cloexec[i] = old->cloexec[i];
    return f;
}