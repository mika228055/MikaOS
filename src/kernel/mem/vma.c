#include "userspace/proc.h"
#include "mem/vmm.h"
#include "mem/kheap.h"
#include "fs/vfs.h"
#include "mem/shobj.h"

static void copy_bytes(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

struct vma *vma_find(struct mm *m, uint32_t addr)
{
    for (struct vma *v = m->vmas; v; v = v->next)
        if (addr >= v->start && addr < v->end) return v;
    return 0;
}

void vma_set_path(struct vma *v, const char *p)
{
    uint32_t l = 0; while (p[l]) l++;
    if (l > 47) { p += l - 47; l = 47; }                       // keep the tail: the file name matters most
    for (uint32_t i = 0; i <= l; i++) v->path[i] = p[i];
}

int vma_add(struct mm *m, uint32_t start, uint32_t end, uint32_t flags, struct inode *file, uint32_t off, struct shobj *shm)
{
    struct vma *v = kmalloc(sizeof *v);
    if (!v) return -1;
    v->start = start; v->end = end; v->flags = flags; v->off = off;
    v->file = file ? inode_get(file) : 0;
    v->shm  = shm ? shobj_get(shm) : 0;
    v->next = m->vmas;
    v->path[0] = 0;
    m->vmas = v;
    return 0;
}

static int split(struct vma *v, uint32_t at)             // [start,at) + [at,end)
{
    struct vma *n = kmalloc(sizeof *n);
    if (!n) return -1;
    n->start = at; n->end = v->end; n->flags = v->flags;
    n->file = v->file ? inode_get(v->file) : 0;
    n->shm  = v->shm ? shobj_get(v->shm) : 0;
    n->off  = (v->file || v->shm) ? v->off + (at - v->start) : 0;
    n->next = v->next;
    for (int i = 0; i < 48; i++) n->path[i] = v->path[i];
    v->next = n;
    v->end  = at;
    return 0;
}

static void vma_drop(struct vma *v)
{
    if (v->file) iput(v->file);
    if (v->shm)  shobj_put(v->shm);
    kfree(v);
}

int vma_remove_range(struct mm *m, uint32_t s, uint32_t e)
{
    struct vma **pp = &m->vmas;
    while (*pp) {
        struct vma *v = *pp;
        if (v->end <= s || v->start >= e) { pp = &v->next; continue; }
        if (v->start < s && v->end > e) {
            if (split(v, e) < 0) return -1;
            v->end = s;
            pp = &v->next;
        } else if (v->start < s) {
            v->end = s;
            pp = &v->next;
        } else if (v->end > e) {
            if (v->file || v->shm) v->off += e - v->start;
            v->start = e;
            pp = &v->next;
        } else {
            *pp = v->next;
            vma_drop(v);
        }
    }
    return 0;
}

int vma_protect(struct mm *m, uint32_t s, uint32_t e, uint32_t flags)
{
    for (struct vma *v = m->vmas; v; v = v->next) {
        if (v->end <= s || v->start >= e) continue;
        if (v->start < s) { if (split(v, s) < 0) return -1; continue; }
        if (v->end > e && split(v, e) < 0) return -1;
        v->flags = flags;
    }
    return 0;
}

int vma_fault(uint32_t addr, int write)
{
    struct mm *m = current->mm;
    struct vma *v = vma_find(m, addr);
    if (!v || !(v->flags & PG_USER)) return 0;
    if (write && !(v->flags & PG_RW)) return 0;
    uint32_t page = addr & ~0xFFFu;
    if (vmm_virt_to_phys(m->pd, page)) return 1;

    if (v->shm) {                                                   // shared: map the object's frame, don't allocate a private one
        uint32_t idx = (v->off + (page - v->start)) / PAGE_SIZE;
        uint32_t fr = shobj_frame(v->shm, idx);
        if (!fr) return 0;                                          // past the object's end, or out of memory
        return vmm_map(m->pd, page, fr, v->flags | PG_DEVICE) == 0; // PG_DEVICE: never freed by unmap/exit, shared on fork
    }

    if (vmm_alloc_pages(m->pd, page, 1, v->flags) < 0) return 0;
    if (v->file) {
        struct inode *in = v->file;
        uint32_t pos = v->off + (page - v->start);
        if (pos < in->size && in->ops && in->ops->read) {
            uint8_t *b = kmalloc(PAGE_SIZE);
            int n = b ? in->ops->read(in, pos, b, PAGE_SIZE) : -1;
            if (n > 0) copy_bytes(kmap(KM_A, vmm_virt_to_phys(m->pd, page)), b, (uint32_t)n);
            if (b) kfree(b);
            if (n < 0) { vmm_free_pages(m->pd, page, 1); return 0; }
        }
    }
    return 1;
}

int vma_populate(uint32_t *pd, uint32_t addr, int write)
{
    return pd == current->mm->pd && vma_fault(addr, write);
}

int vma_clone(struct mm *dst, struct mm *src)
{
    for (struct vma *v = src->vmas; v; v = v->next)
        if (vma_add(dst, v->start, v->end, v->flags, v->file, v->off, v->shm) < 0) { vma_free_all(dst); for (int i = 0; i < 48; i++) dst->vmas->path[i] = v->path[i]; return -1; }
    return 0;
}

void vma_free_all(struct mm *m)
{
    while (m->vmas) {
        struct vma *v = m->vmas;
        m->vmas = v->next;
        vma_drop(v);
    }
}