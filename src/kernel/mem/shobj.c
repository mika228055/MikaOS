// shobj.c
#include "mem/shobj.h"
#include "mem/vmm.h"
#include "mem/pmm.h"
#include "mem/kheap.h"
#include "fs/vfs.h"

struct shobj *shobj_new(uint32_t npages)
{
    struct shobj *o = kzalloc(sizeof *o);
    if (!o) return 0;
    o->refs = 1;
    if (npages) {
        o->frames = kzalloc(npages * 4);
        if (!o->frames) { kfree(o); return 0; }
        o->npages = npages;
    }
    return o;
}

struct shobj *shobj_get(struct shobj *o) { o->refs++; return o; }

void shobj_put(struct shobj *o)
{
    if (--o->refs > 0) return;
    for (uint32_t i = 0; i < o->npages; i++)
        if (o->frames[i]) pmm_free_frame(o->frames[i]);
    if (o->frames) kfree(o->frames);
    kfree(o);
}

int shobj_grow(struct shobj *o, uint32_t npages)
{
    if (npages <= o->npages) return 0;
    uint32_t *nf = kzalloc(npages * 4);
    if (!nf) return -1;
    for (uint32_t i = 0; i < o->npages; i++) nf[i] = o->frames[i];
    if (o->frames) kfree(o->frames);
    o->frames = nf;
    o->npages = npages;
    return 0;
}

uint32_t shobj_frame(struct shobj *o, uint32_t idx)
{
    if (idx >= o->npages) return 0;
    if (!o->frames[idx]) o->frames[idx] = vmm_alloc_user_frame();
    return o->frames[idx];
}