// shobj.h
#pragma once
#include "common.h"

struct shobj {
    int       refs;                 // one per vma, plus one per owner (memfd, SysV segment)
    uint32_t  npages;               // capacity of frames[]
    uint32_t *frames;               // physical frame addresses, 0 = not allocated yet
};

struct shobj *shobj_new(uint32_t npages);          // refs = 1
struct shobj *shobj_get(struct shobj *o);
void          shobj_put(struct shobj *o);          // frees the frames when the last reference goes
int           shobj_grow(struct shobj *o, uint32_t npages);   // only grows the pointer array: no frames yet
uint32_t      shobj_frame(struct shobj *o, uint32_t idx);     // allocates a zeroed frame on first use; 0 on failure
struct shobj *memfd_shobj(struct inode *in);       // NULL if this inode is not a memfd