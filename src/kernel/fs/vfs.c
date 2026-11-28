#include "fs/vfs.h"
#include "fs/mount.h"
#include "mem/kheap.h"

#define EIO 5
#define ENOENT 2
#define ENOEXEC 8
#define ENOMEM 12
#define EBUSY 16
#define ENOTDIR 20
#define EINVAL 22
#define ENAMETOOLONG 36
#define ELOOP 40
#define MAX_SYMLINKS 16
#define MAXPATH      256

static uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static void kcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

struct inode *inode_get(struct inode *in) { in->refcount++; return in; }
void iput(struct inode *in)
{
    if (!in) return;
    if (--in->refcount <= 0 && in->ops && in->ops->release) in->ops->release(in);
}

struct inode *vfs_root(void)
{
    struct mntns *ns = cur_ns();
    return ns->root >= 0 ? inode_get(ns->m[ns->root].root) : 0;
}
int vfs_mount_root(struct inode *root) { return mount_set_root(root); }
int vfs_mount(const char *path, struct inode *root) { return mount_add(path, "none", "none", 0, root, 0, "/"); }

int vfs_sync_all(void)
{
    struct mntns *ns = mount_init_ns();
    for (int i = 0; i < MAXMNT; i++) {
        if (!ns->m[i].used) continue;
        const struct superblock *sb = ns->m[i].root->sb;
        int dup = 0;
        for (int k = 0; k < i; k++) if (ns->m[k].used && ns->m[k].root->sb == sb) dup = 1;
        if (!dup && sb->sync) sb->sync();
    }
    return 0;
}

static void settle(struct mntns *ns, struct inode **cur, int *cm)       // follow the mounts stacked on *cur
{
    int m;
    while ((m = mount_over(ns, *cm, *cur)) >= 0) {
        struct inode *t = inode_get(ns->m[m].root);
        iput(*cur);
        *cur = t; *cm = m;
    }
}

static int walk(struct mntns *ns, struct inode *start, int start_mnt, const char *start_path, const char *path,
                int follow_last, struct inode **out, char *phys, uint32_t physmax, int *mnt_out)
{
    char buf[2 * MAXPATH], pp[MAXPATH], name[256];
    uint32_t plen = slen(start_path), len = slen(path);
    int links = 0, r, cm = start_mnt;

    if (plen >= sizeof pp || len >= sizeof buf) return -ENAMETOOLONG;
    kcopy(pp, start_path, plen + 1);
    kcopy(buf, path, len + 1);

    struct inode *cur = inode_get(start);
    const char *p = buf;
    if (*p == '/') { iput(cur); cur = inode_get(ns->m[ns->root].root); cm = ns->root; plen = 0; pp[0] = 0; settle(ns, &cur, &cm); }

    for (;;) {
        while (*p == '/') p++;
        if (*p == 0) break;

        uint32_t n = 0;
        while (p[n] && p[n] != '/') n++;
        if (n >= sizeof name) { r = -ENAMETOOLONG; goto fail; }
        kcopy(name, p, n);
        name[n] = 0;
        p += n;

        const char *q = p;
        while (*q == '/') q++;
        int last = (*q == 0);

        if (name[0] == '.' && name[1] == 0) continue;
        if (!S_ISDIR(cur->mode)) { r = -ENOTDIR; goto fail; }

        struct inode *next;

        if (name[0] == '.' && name[1] == '.' && name[2] == 0) {
            while (cm != ns->root && inode_same(cur, ns->m[cm].root)) {             // at a mount root: step out to the covered directory
                struct mnt *mt = &ns->m[cm];
                struct inode *up = inode_get(mt->mp);
                iput(cur); cur = up; cm = mt->parent;
            }
            if (cm == ns->root && inode_same(cur, ns->m[cm].root)) next = inode_get(cur);     // ".." of the namespace root is itself
            else if ((r = cur->ops->lookup(cur, "..", &next)) < 0) goto fail;
            while (plen && pp[plen - 1] != '/') plen--;
            if (plen) plen--;
            pp[plen] = 0;
            settle(ns, &next, &cm);
            iput(cur);
            cur = next;
            continue;
        }

        if (!cur->ops || !cur->ops->lookup) { r = -ENOTDIR; goto fail; }
        if ((r = cur->ops->lookup(cur, name, &next)) < 0) goto fail;

        if (S_ISLNK(next->mode) && (!last || follow_last)) {
            if (next->ops && next->ops->follow) {
                struct inode *t = 0;
                int fr = next->ops->follow(next, &t);
                if (fr == 0) { iput(next); next = t; goto linked; }
                if (fr != -ENOSYS) { iput(next); r = fr; goto fail; }
            }
linked:
            settle(ns, &next, &cm);
            
            char target[256], nb[2 * MAXPATH];
            if (++links > MAX_SYMLINKS) { iput(next); r = -ELOOP; goto fail; }
            int tl = (next->ops && next->ops->readlink) ? next->ops->readlink(next, target, sizeof target - 1) : -EINVAL;
            iput(next);
            if (tl < 0)  { r = tl; goto fail; }
            if (tl == 0) { r = -ENOENT; goto fail; }
            target[tl] = 0;
            uint32_t rl = slen(p);
            if ((uint32_t)tl + 1 + rl >= sizeof nb) { r = -ENAMETOOLONG; goto fail; }
            kcopy(nb, target, tl);
            nb[tl] = '/';
            kcopy(nb + tl + 1, p, rl + 1);
            kcopy(buf, nb, tl + 1 + rl + 1);
            p = buf;
            if (target[0] == '/') { iput(cur); cur = inode_get(ns->m[ns->root].root); cm = ns->root; plen = 0; pp[0] = 0; settle(ns, &cur, &cm); }
            continue;
        }

        settle(ns, &next, &cm);                                                       // crossing into mounted filesystems (also onto files)

        uint32_t add = n + (plen ? 1 : 0);
        if (plen + add >= sizeof pp) { iput(next); r = -ENAMETOOLONG; goto fail; }
        if (plen) pp[plen++] = '/';
        kcopy(pp + plen, name, n + 1);
        plen += n;

        iput(cur);
        cur = next;
    }

    if (phys) {
        if (plen >= physmax) { r = -ENAMETOOLONG; goto fail; }
        kcopy(phys, pp, plen + 1);
    }
    *out = cur;
    if (mnt_out) *mnt_out = cm;
    return 0;
fail:
    iput(cur);
    return r;
}

int vfs_walk_ex(struct inode *start, const char *start_path, const char *path, int follow_last,
                struct inode **out, char *phys, uint32_t physmax, int *mnt_out)
{
    struct mntns *ns = cur_ns();
    if (ns->root < 0) return -ENOENT;
    int sm = ns->root;
    if (start_path[0]) {
        struct inode *t, *rt = inode_get(ns->m[ns->root].root);
        int rr = walk(ns, rt, ns->root, "", start_path, 1, &t, 0, 0, &sm);
        iput(rt);
        if (rr == 0 && inode_same(t, start)) {
            iput(t);
        } else {                                       // the recorded path is stale (pivot_root, or a mount changed)
            if (rr == 0) iput(t);
            sm = -1;
            for (int i = 0; i < MAXMNT; i++)
                if (ns->m[i].used && ns->m[i].root->sb == start->sb) {
                    sm = i;
                    if (inode_same(ns->m[i].root, start)) break;           // prefer the mount whose root IS this directory
                }
            if (sm < 0) return -ENOENT;
            start_path = "";                           // the string is wrong, so don't build the result path from it
        }
    }
    return walk(ns, start, sm, start_path, path, follow_last, out, phys, physmax, mnt_out);
}

int vfs_walk(struct inode *start, const char *start_path, const char *path, int follow_last,
             struct inode **out, char *phys, uint32_t physmax)
{
    return vfs_walk_ex(start, start_path, path, follow_last, out, phys, physmax, 0);
}

int vfs_load(struct inode *in, uint8_t **buf)
{
    if (!S_ISREG(in->mode) || !in->ops || !in->ops->read) return -EINVAL;
    if (in->size == 0) return -ENOEXEC;
    uint8_t *b = kmalloc(in->size);
    if (!b) return -ENOMEM;
    int n = in->ops->read(in, 0, b, in->size);
    if (n != (int)in->size) { kfree(b); return n < 0 ? n : -EIO; }
    *buf = b;
    return n;
}