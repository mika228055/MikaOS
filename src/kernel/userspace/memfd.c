#include "fs/vfs.h"
#include "fs/file.h"
#include "mem/kheap.h"
#include "mem/vmm.h"
#include "userspace/proc.h"
#include "ksys.h"
#include "kabi.h"
#include "mem/shobj.h"

#define MFD_CLOEXEC        1
#define MFD_ALLOW_SEALING  2
#define MFD_MAX            (32u << 20)

struct memfd { struct inode in; struct shobj *obj; };               // inode first: an inode pointer is a memfd pointer

static struct superblock memfd_sb = { "memfd", 4, 0 };
static uint32_t next_ino = 0x10000;
static const struct inode_ops memfd_ops;

static void mcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void mzero(void *d, uint32_t n) { uint8_t *a = d; while (n--) *a++ = 0; }
#define MF(i) ((struct memfd *)(i))

struct shobj *memfd_shobj(struct inode *in) { return in->ops == &memfd_ops ? MF(in)->obj : 0; }

static int mf_read(struct inode *in, uint32_t pos, void *buf, uint32_t n)
{
    struct shobj *o = MF(in)->obj;
    if (pos >= in->size) return 0;
    if (n > in->size - pos) n = in->size - pos;
    for (uint32_t done = 0; done < n; ) {
        uint32_t p = pos + done, idx = p / PAGE_SIZE, off = p & 0xFFF, c = PAGE_SIZE - off;
        if (c > n - done) c = n - done;
        uint32_t fr = idx < o->npages ? o->frames[idx] : 0;
        if (fr) mcopy((uint8_t *)buf + done, (uint8_t *)kmap(KM_B, fr) + off, c);
        else    mzero((uint8_t *)buf + done, c);                    // a hole reads as zeros
        done += c;
    }
    return (int)n;
}

static int mf_write(struct inode *in, uint32_t pos, const void *buf, uint32_t n)
{
    struct shobj *o = MF(in)->obj;
    if (pos > MFD_MAX || n > MFD_MAX - pos) return -EFBIG;
    if (shobj_grow(o, (pos + n + PAGE_SIZE - 1) / PAGE_SIZE) < 0) return -ENOMEM;
    uint32_t done = 0;
    while (done < n) {
        uint32_t p = pos + done, idx = p / PAGE_SIZE, off = p & 0xFFF, c = PAGE_SIZE - off;
        if (c > n - done) c = n - done;
        uint32_t fr = shobj_frame(o, idx);                          // before kmap(KM_B): it uses KM_A internally
        if (!fr) break;
        mcopy((uint8_t *)kmap(KM_B, fr) + off, (const uint8_t *)buf + done, c);
        done += c;
    }
    if (pos + done > in->size) in->size = pos + done;
    return done ? (int)done : -ENOMEM;
}

static int mf_truncate(struct inode *in, uint32_t len)
{
    struct shobj *o = MF(in)->obj;
    if (len > MFD_MAX) return -EFBIG;
    if (len > in->size) {
        if (shobj_grow(o, (len + PAGE_SIZE - 1) / PAGE_SIZE) < 0) return -ENOMEM;
    } else {                                                        // shrinking: zero what is cut off, so regrowing reads zeros
        for (uint32_t p = len; p < in->size; ) {
            uint32_t idx = p / PAGE_SIZE, off = p & 0xFFF, c = PAGE_SIZE - off;
            if (c > in->size - p) c = in->size - p;
            if (idx < o->npages && o->frames[idx]) mzero((uint8_t *)kmap(KM_B, o->frames[idx]) + off, c);
            p += c;
        }
    }
    in->size = len;
    return 0;
}

static void mf_release(struct inode *in) { shobj_put(MF(in)->obj); kfree(MF(in)); }

static const struct inode_ops memfd_ops = { .read = mf_read, .write = mf_write, .truncate = mf_truncate, .release = mf_release };

int sys_memfd_create(const char *uname, uint32_t flags)
{
    (void)uname;
    if (flags & ~(uint32_t)(MFD_CLOEXEC | MFD_ALLOW_SEALING)) return -EINVAL;
    struct memfd *m = kzalloc(sizeof *m);
    if (!m) return -ENOMEM;
    m->obj = shobj_new(0);
    if (!m->obj) { kfree(m); return -ENOMEM; }
    m->in.sb = &memfd_sb; m->in.ino = next_ino++; m->in.mode = S_IFREG | 0600; m->in.nlink = 1; m->in.ops = &memfd_ops;

    struct file *f = file_alloc(F_INODE);
    if (!f) { shobj_put(m->obj); kfree(m); return -ENOMEM; }
    f->inode = inode_get(&m->in);                                   // ASSUMPTION: a zeroed inode starts at 0 refs
    f->flags = 2;                                                   // O_RDWR
    int fd = fd_alloc(f, 0, (flags & MFD_CLOEXEC) != 0);
    if (fd < 0) file_put(f);
    return fd;
}