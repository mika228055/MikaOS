#include "fs/mount.h"
#include "fs/vfs.h"
#include "mem/kheap.h"
#include "mem/vmm.h"
#include "mem/pmm.h"
#include "userspace/proc.h"
#include "idt/ktime.h"
#include "kabi.h"
#include "mem/shobj.h"

#ifndef ENOTEMPTY
#define ENOTEMPTY 39
#endif
#define TMAX (64u << 20)
#define T(i) ((struct tnode *)(i))

struct tfs { struct superblock sb; uint32_t next_ino; int nodes; };
struct tent;
struct tnode { struct inode in; struct tfs *fs; struct tnode *parent; struct tent *kids; struct shobj *obj; char *link; };
struct tent { struct tent *next; struct tnode *n; char name[1]; };

static const struct inode_ops tops;
static uint32_t next_dev = 0x100;

static uint32_t now_(void) { return wall_epoch + ticks / TIMER_HZ; }
static uint32_t len_(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static int eq_(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void cp_(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void zr_(void *d, uint32_t n) { uint8_t *a = d; while (n--) *a++ = 0; }

uint32_t pmm_total_frames(void);

static int t_statfs(struct statfs_info *si)
{
    si->type = 0x01021994; si->bsize = 4096; si->blocks = pmm_total_frames(); si->bfree = si->bavail = pmm_free_frames();
    si->files = si->ffree = 1u << 20; si->namelen = 255;
    return 0;
}

static struct tnode *mknode(struct tfs *fs, struct tnode *parent, uint32_t mode)
{
    struct tnode *t = kzalloc(sizeof *t);
    if (!t) return 0;
    t->fs = fs; t->parent = parent ? parent : t;
    t->in.sb = &fs->sb; t->in.ino = fs->next_ino++; t->in.mode = mode; t->in.nlink = S_ISDIR(mode) ? 2 : 1;
    t->in.atime = t->in.mtime = t->in.ctime = now_();
    t->in.ops = &tops;
    fs->nodes++;
    return t;
}
static void discard(struct tnode *n) { if (n->obj) shobj_put(n->obj); if (n->link) kfree(n->link); n->fs->nodes--; kfree(n); }

static struct tent **find_(struct tnode *d, const char *name)
{
    struct tent **pp = &d->kids;
    while (*pp && !eq_((*pp)->name, name)) pp = &(*pp)->next;
    return *pp ? pp : 0;
}

static int link_in(struct tnode *d, const char *name, struct tnode *n)
{
    uint32_t l = len_(name);
    if (l == 0 || l > 255) return -ENAMETOOLONG;
    struct tent *e = kmalloc(sizeof *e + l);
    if (!e) return -ENOMEM;
    cp_(e->name, name, l + 1);
    e->n = n; e->next = d->kids; d->kids = e;
    inode_get(&n->in);                                   // the directory entry owns one reference
    d->in.mtime = d->in.ctime = now_();
    return 0;
}

static int t_lookup(struct inode *dir, const char *name, struct inode **out)
{
    struct tnode *d = T(dir);
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    if (name[0] == '.' && !name[1]) { *out = inode_get(dir); return 0; }
    if (name[0] == '.' && name[1] == '.' && !name[2]) { *out = inode_get(&d->parent->in); return 0; }
    struct tent **pp = find_(d, name);
    if (!pp) return -ENOENT;
    *out = inode_get(&(*pp)->n->in);
    return 0;
}

static int t_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *de)
{
    struct tnode *d = T(dir);
    uint32_t i = *pos;
    if (i == 0 || i == 1) {
        de->name[0] = '.'; de->name[1] = i ? '.' : 0; de->name[2] = 0;
        de->ino = i ? d->parent->in.ino : dir->ino; de->type = 4;
    } else {
        struct tent *e = d->kids;
        for (uint32_t k = i - 2; e && k; k--) e = e->next;
        if (!e) return 0;
        cp_(de->name, e->name, len_(e->name) + 1);
        de->ino = e->n->in.ino;
        uint32_t m = e->n->in.mode & S_IFMT;
        de->type = m == S_IFDIR ? 4 : m == S_IFLNK ? 10 : m == S_IFCHR ? 2 : m == S_IFSOCK ? 12 : 8;
    }
    (*pos)++;
    return 1;
}

static int t_create(struct inode *dir, const char *name, uint32_t mode, struct inode **out)
{
    struct tnode *d = T(dir);
    if (find_(d, name)) return -EEXIST;
    struct tnode *n = mknode(d->fs, d, mode);
    if (!n) return -ENOMEM;
    if (S_ISREG(mode) && !(n->obj = shobj_new(0))) { discard(n); return -ENOMEM; }
    int r = link_in(d, name, n);
    if (r < 0) { discard(n); return r; }
    *out = inode_get(&n->in);
    return 0;
}

static int t_mkdir(struct inode *dir, const char *name, uint32_t mode)
{
    struct tnode *d = T(dir);
    if (find_(d, name)) return -EEXIST;
    struct tnode *n = mknode(d->fs, d, S_IFDIR | (mode & 07777));
    if (!n) return -ENOMEM;
    int r = link_in(d, name, n);
    if (r < 0) { discard(n); return r; }
    dir->nlink++;
    return 0;
}

static int t_unlink(struct inode *dir, const char *name)
{
    struct tnode *d = T(dir);
    struct tent **pp = find_(d, name);
    if (!pp) return -ENOENT;
    struct tent *e = *pp;
    if (S_ISDIR(e->n->in.mode)) return -EISDIR;
    *pp = e->next;
    e->n->in.nlink--;
    struct tnode *n = e->n;
    kfree(e);
    iput(&n->in);
    d->in.mtime = d->in.ctime = now_();
    return 0;
}

static int t_rmdir(struct inode *dir, const char *name)
{
    struct tnode *d = T(dir);
    struct tent **pp = find_(d, name);
    if (!pp) return -ENOENT;
    struct tent *e = *pp;
    if (!S_ISDIR(e->n->in.mode)) return -ENOTDIR;
    if (e->n->kids) return -ENOTEMPTY;
    *pp = e->next;
    struct tnode *n = e->n;
    n->parent = n;                                       // an orphaned directory must not point at a parent that may go away
    kfree(e);
    dir->nlink--;
    iput(&n->in);
    d->in.mtime = d->in.ctime = now_();
    return 0;
}

static int t_symlink(struct inode *dir, const char *name, const char *target)
{
    struct tnode *d = T(dir);
    if (find_(d, name)) return -EEXIST;
    struct tnode *n = mknode(d->fs, d, S_IFLNK | 0777);
    if (!n) return -ENOMEM;
    uint32_t l = len_(target);
    n->link = kmalloc(l + 1);
    if (!n->link) { discard(n); return -ENOMEM; }
    cp_(n->link, target, l + 1);
    n->in.size = l;
    int r = link_in(d, name, n);
    if (r < 0) discard(n);
    return r;
}

static int t_readlink(struct inode *in, char *buf, uint32_t max)
{
    struct tnode *t = T(in);
    if (!t->link) return -EINVAL;
    uint32_t l = len_(t->link);
    if (l > max) l = max;
    cp_(buf, t->link, l);
    return (int)l;
}

static int t_link(struct inode *dir, const char *name, struct inode *target)
{
    struct tnode *d = T(dir);
    if (S_ISDIR(target->mode)) return -EPERM;
    if (find_(d, name)) return -EEXIST;
    int r = link_in(d, name, T(target));
    if (r == 0) target->nlink++;
    return r;
}

static int t_rename(struct inode *od, const char *on, struct inode *nd, const char *nn)
{
    struct tnode *o = T(od), *w = T(nd);
    struct tent **pp = find_(o, on);
    if (!pp) return -ENOENT;
    struct tnode *n = (*pp)->n;
    if (S_ISDIR(n->in.mode))
        for (struct tnode *a = w; ; a = a->parent) { if (a == n) return -EINVAL; if (a->parent == a) break; }     // not into itself
    uint32_t l = len_(nn);
    if (l == 0 || l > 255) return -ENAMETOOLONG;
    struct tent *ne = kmalloc(sizeof *ne + l);                   // allocate first: nothing is modified before this succeeds
    if (!ne) return -ENOMEM;
    struct tent **dp = find_(w, nn);
    if (dp) {
        struct tnode *v = (*dp)->n;
        if (v == n) { kfree(ne); return 0; }
        if (S_ISDIR(v->in.mode) != S_ISDIR(n->in.mode)) { kfree(ne); return S_ISDIR(n->in.mode) ? -ENOTDIR : -EISDIR; }
        if (S_ISDIR(v->in.mode) && v->kids) { kfree(ne); return -ENOTEMPTY; }
        struct tent *ve = *dp;
        *dp = ve->next;
        kfree(ve);
        if (S_ISDIR(v->in.mode)) { v->parent = v; nd->nlink--; } else v->in.nlink--;
        iput(&v->in);
    }
    pp = find_(o, on);                                           // the list may have changed above
    struct tent *e = *pp;
    *pp = e->next;
    kfree(e);                                                    // its reference moves to the new entry
    cp_(ne->name, nn, l + 1);
    ne->n = n; ne->next = w->kids; w->kids = ne;
    if (S_ISDIR(n->in.mode) && o != w) { n->parent = w; od->nlink--; nd->nlink++; }
    od->mtime = nd->mtime = now_();
    return 0;
}

static int t_read(struct inode *in, uint32_t pos, void *buf, uint32_t n)
{
    struct shobj *o = T(in)->obj;
    if (!o) return -EINVAL;
    if (pos >= in->size) return 0;
    if (n > in->size - pos) n = in->size - pos;
    for (uint32_t d = 0; d < n; ) {
        uint32_t p = pos + d, idx = p / PAGE_SIZE, off = p & 0xFFF, c = PAGE_SIZE - off;
        if (c > n - d) c = n - d;
        uint32_t fr = idx < o->npages ? o->frames[idx] : 0;
        if (fr) cp_((uint8_t *)buf + d, (uint8_t *)kmap(KM_B, fr) + off, c);
        else    zr_((uint8_t *)buf + d, c);
        d += c;
    }
    return (int)n;
}

static int t_write(struct inode *in, uint32_t pos, const void *buf, uint32_t n)
{
    struct shobj *o = T(in)->obj;
    if (!o) return -EINVAL;
    if (pos > TMAX || n > TMAX - pos) return -EFBIG;
    if (shobj_grow(o, (pos + n + PAGE_SIZE - 1) / PAGE_SIZE) < 0) return -ENOMEM;
    uint32_t d = 0;
    while (d < n) {
        uint32_t p = pos + d, idx = p / PAGE_SIZE, off = p & 0xFFF, c = PAGE_SIZE - off;
        if (c > n - d) c = n - d;
        uint32_t fr = shobj_frame(o, idx);
        if (!fr) break;
        cp_((uint8_t *)kmap(KM_B, fr) + off, (const uint8_t *)buf + d, c);
        d += c;
    }
    if (pos + d > in->size) in->size = pos + d;
    in->blocks = (in->size + 511) / 512;
    in->mtime = in->ctime = now_();
    return d ? (int)d : -ENOMEM;
}

static int t_truncate(struct inode *in, uint32_t len)
{
    struct shobj *o = T(in)->obj;
    if (!o) return -EINVAL;
    if (len > TMAX) return -EFBIG;
    if (len > in->size) { if (shobj_grow(o, (len + PAGE_SIZE - 1) / PAGE_SIZE) < 0) return -ENOMEM; }
    else for (uint32_t p = len; p < in->size; ) {                // zero what is cut off, so growing again reads zeros
        uint32_t idx = p / PAGE_SIZE, off = p & 0xFFF, c = PAGE_SIZE - off;
        if (c > in->size - p) c = in->size - p;
        if (idx < o->npages && o->frames[idx]) zr_((uint8_t *)kmap(KM_B, o->frames[idx]) + off, c);
        p += c;
    }
    in->size = len;
    in->blocks = (len + 511) / 512;
    return 0;
}

static int t_setattr(struct inode *in, uint32_t valid, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t at, uint32_t mt)
{
    if (valid & ATTR_MODE)  in->mode = (in->mode & S_IFMT) | (mode & 07777);
    if (valid & ATTR_UID)   in->uid = uid;
    if (valid & ATTR_GID)   in->gid = gid;
    if (valid & ATTR_ATIME) in->atime = at;
    if (valid & ATTR_MTIME) in->mtime = mt;
    in->ctime = now_();
    return 0;
}

static void t_release(struct inode *in)
{
    struct tnode *t = T(in);
    struct tfs *fs = t->fs;
    while (t->kids) {
        struct tent *e = t->kids;
        t->kids = e->next;
        struct tnode *c = e->n;
        c->parent = c;
        kfree(e);
        iput(&c->in);                                    // frees the child too unless something still holds it
    }
    if (t->obj) shobj_put(t->obj);
    if (t->link) kfree(t->link);
    kfree(t);
    if (--fs->nodes == 0) kfree(fs);
}

static const struct inode_ops tops = {
    .lookup = t_lookup, .readdir = t_readdir, .read = t_read, .write = t_write, .truncate = t_truncate,
    .create = t_create, .mkdir = t_mkdir, .unlink = t_unlink, .rmdir = t_rmdir, .symlink = t_symlink,
    .readlink = t_readlink, .link = t_link, .rename = t_rename, .setattr = t_setattr, .release = t_release,
};

struct inode *tmpfs_new_root(uint32_t mode)
{
    struct tfs *fs = kzalloc(sizeof *fs);
    if (!fs) return 0;
    fs->sb.name = "tmpfs"; fs->sb.dev = next_dev++; fs->sb.statfs = t_statfs; fs->next_ino = 2;
    struct tnode *r = mknode(fs, 0, S_IFDIR | (mode & 07777));
    if (!r) { kfree(fs); return 0; }
    return &r->in;
}

struct shobj *tmpfs_shobj(struct inode *in) { return in->ops == &tops ? T(in)->obj : 0; }