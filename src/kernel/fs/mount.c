#include "fs/mount.h"
#include "fs/vfs.h"
#include "fs/file.h"
#include "userspace/proc.h"
#include "mem/kheap.h"
#include "term/printf.h"
#include "kabi.h"

struct process *proc_slot(int i);
static struct mntns init_ns = { .refs = 1 << 30, .root = -1, .next_id = 1, .id = 4026531840u };
static uint32_t next_nsid = 4026532000u;

static uint32_t sl(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static void scopyn(char *d, const char *s, uint32_t n) { uint32_t i = 0; while (i + 1 < n && s[i]) { d[i] = s[i]; i++; } d[i] = 0; }
static int dir_prefix(const char *p, const char *s)          // is p a directory-wise prefix of s? "" matches everything
{
    uint32_t l = sl(p);
    for (uint32_t i = 0; i < l; i++) if (s[i] != p[i]) return 0;
    return l == 0 || s[l] == 0 || s[l] == '/';
}
static int inside(const char *p, const char *s)               // s lies strictly below p
{
    uint32_t l = sl(p);
    for (uint32_t i = 0; i < l; i++) if (s[i] != p[i]) return 0;
    return s[l] == '/';
}

struct mntns *cur_ns(void)               { return (current && current->ns) ? current->ns : &init_ns; }
struct mntns *mount_init_ns(void)        { return &init_ns; }
struct mntns *mount_ns_of(const struct process *p) { return (p && p->ns) ? p->ns : &init_ns; }
struct mntns *ns_get(struct mntns *n)    { n->refs++; return n; }

struct mntns *ns_clone(struct mntns *old)
{
    struct mntns *n = kzalloc(sizeof *n);
    if (!n) return 0;
    uint8_t *d = (uint8_t *)n; const uint8_t *s = (const uint8_t *)old;
    for (uint32_t i = 0; i < sizeof *n; i++) d[i] = s[i];
    n->refs = 1;
    n->id = next_nsid++;
    for (int i = 0; i < MAXMNT; i++)
        if (n->m[i].used) { inode_get(n->m[i].root); if (n->m[i].mp) inode_get(n->m[i].mp); }
    return n;
}

static void drop_slot(struct mntns *ns, int i)
{
    struct inode *r = ns->m[i].root, *mp = ns->m[i].mp;
    ns->m[i].used = 0; ns->m[i].root = 0; ns->m[i].mp = 0;
    iput(r);                                                    // may free a tmpfs tree
    if (mp) iput(mp);
}
static void drop_tree(struct mntns *ns, int i)
{
    for (int k = 0; k < MAXMNT; k++) if (ns->m[k].used && ns->m[k].parent == i) drop_tree(ns, k);
    drop_slot(ns, i);
}
void ns_put(struct mntns *n)
{
    if (!n || --n->refs > 0) return;
    for (int i = 0; i < MAXMNT; i++) if (n->m[i].used) drop_slot(n, i);
    kfree(n);
}

int mount_over(const struct mntns *ns, int parent, const struct inode *dir)
{
    int best = -1;
    for (int i = 0; i < MAXMNT; i++) {
        const struct mnt *m = &ns->m[i];
        if (m->used && m->parent == parent && m->mp && inode_same(m->mp, dir) && (best < 0 || m->id > ns->m[best].id)) best = i;
    }
    return best;
}

int mount_attach(struct mntns *ns, int pm, struct inode *mp, const char *rel, struct inode *root,
                 const char *src, const char *type, uint32_t flags, int bind, const char *subroot)
{
    int i = 0;
    while (i < MAXMNT && ns->m[i].used) i++;
    if (i == MAXMNT) return -ENOSPC;
    struct mnt *m = &ns->m[i];
    m->used = 1; m->id = ns->next_id++; m->parent = pm; m->bind = bind; m->flags = flags & MS_MASK;
    m->root = inode_get(root);
    m->mp = mp ? inode_get(mp) : 0;
    scopyn(m->rel, rel, sizeof m->rel); scopyn(m->source, src, sizeof m->source); scopyn(m->fstype, type, sizeof m->fstype);
    scopyn(m->subroot, subroot && *subroot ? subroot : "/", sizeof m->subroot);
    return i;
}

int mount_set_root(struct inode *root)
{
    if (init_ns.root >= 0) return -EBUSY;
    int i = mount_attach(&init_ns, -1, 0, "", root, "/dev/root", "ext2", 0, 0, "/");
    if (i < 0) return i;
    init_ns.root = i;
    return 0;
}

int mount_target(const struct mntns *ns, int i, char *out, int cap)       // "/" or "/a/b", relative to the namespace root
{
    if (i == ns->root || ns->m[i].parent < 0) { out[0] = '/'; out[1] = 0; return 1; }
    int n = mount_target(ns, ns->m[i].parent, out, cap);
    const char *rel = ns->m[i].rel;
    if (!*rel) return n;                                                    // stacked on the parent's root
    if (n > 1 && n < cap - 1) out[n++] = '/';
    while (*rel && n < cap - 1) out[n++] = *rel++;
    out[n] = 0;
    return n;
}

int mount_rel(const struct mntns *ns, int pm, const char *phys, char *out, uint32_t cap)
{
    char t[256];
    mount_target(ns, pm, t, sizeof t);
    const char *tp = t + 1;
    uint32_t tl = sl(tp);
    for (uint32_t i = 0; i < tl; i++) if (phys[i] != tp[i]) return -EINVAL;
    const char *r = phys + tl;
    while (*r == '/') r++;
    if (sl(r) >= cap) return -ENAMETOOLONG;
    scopyn(out, r, cap);
    return 0;
}

int mount_add(const char *target, const char *source, const char *fstype, uint32_t flags, struct inode *root, int bind, const char *subroot)
{
    struct mntns *ns = cur_ns();
    struct inode *rt = vfs_root(), *mp;
    char phys[256], rel[96];
    int pm, r;
    if (!rt) return -ENOENT;
    r = vfs_walk_ex(rt, "", target, 1, &mp, phys, sizeof phys, &pm);
    iput(rt);
    if (r < 0) return r;
    if ((r = mount_rel(ns, pm, phys, rel, sizeof rel)) == 0) r = mount_attach(ns, pm, mp, rel, root, source, fstype, flags, bind, subroot);
    iput(mp);
    return r < 0 ? r : 0;
}

static int copy_children(struct mntns *ns, int src, int dst, const char *srel)    // MS_REC: replicate the mounts below a bound directory
{
    for (int i = 0; i < MAXMNT; i++) {
        struct mnt *c = &ns->m[i];
        if (!c->used || c->parent != src || i == dst) continue;
        if (*srel && !inside(srel, c->rel)) continue;
        const char *crel = c->rel + sl(srel);
        while (*crel == '/') crel++;
        int n = mount_attach(ns, dst, c->mp, crel, c->root, c->source, c->fstype, c->flags, 1, c->subroot);
        if (n < 0) return n;
        int r = copy_children(ns, i, n, "");
        if (r < 0) return r;
    }
    return 0;
}

int mount_bind(struct mntns *ns, int tm, struct inode *ti, const char *tphys, int sm, struct inode *si, const char *sphys, uint32_t flags)
{
    char rel[96], srel[128], sub[64];
    int r;
    if ((r = mount_rel(ns, tm, tphys, rel, sizeof rel)) < 0) return r;
    if ((r = mount_rel(ns, sm, sphys, srel, sizeof srel)) < 0) return r;
    sub[0] = '/'; scopyn(sub + 1, srel, sizeof sub - 1);
    const struct mnt *s = &ns->m[sm];
    int n = mount_attach(ns, tm, ti, rel, si, s->source, s->fstype, s->flags | (flags & MS_MASK), 1, sub);
    if (n < 0) return n;
    if ((flags & MS_REC) && S_ISDIR(si->mode)) return copy_children(ns, sm, n, srel);
    return 0;
}

int mount_remount(struct mntns *ns, int i, uint32_t flags)
{
    struct mnt *m = &ns->m[i];
    if (!m->bind && (flags & MS_RDONLY) && !(m->flags & MS_RDONLY)) vfs_sync_all();
    m->flags = flags & MS_MASK;                    // for bind mounts the flag is recorded and shown, not enforced
    return 0;
}

int mount_unmount(struct mntns *ns, int i, int detach)
{
    struct mnt *m = &ns->m[i];
    if (!detach) {
        for (int k = 0; k < MAXMNT; k++) if (ns->m[k].used && ns->m[k].parent == i) return -EBUSY;
        char t[256];
        mount_target(ns, i, t, sizeof t);
        int shared = 0;
        for (int k = 0; k < MAXMNT; k++) if (k != i && ns->m[k].used && ns->m[k].root->sb == m->root->sb) shared = 1;
        for (int p = 0; p < MAX_PROCS; p++) {
            struct process *q = proc_slot(p);
            if (!q || q->state == P_UNUSED || q->state == P_ZOMBIE || mount_ns_of(q) != ns) continue;
            if (dir_prefix(t + 1, q->cwd)) return -EBUSY;
            if (!shared && q->files && q->files != &dead_files)
                for (int fd = 0; fd < MAX_FDS; fd++) {
                    struct file *f = q->files->fds[fd];
                    if (f && f->inode && f->inode->sb == m->root->sb) return -EBUSY;
                }
        }
    }
    drop_tree(ns, i);                              // MNT_DETACH: the mount and everything below it vanish at once
    return 0;
}

int mount_pivot(struct mntns *ns, int nm, int pm, struct inode *put_old, const char *pphys)
{
    char rel[96];
    int r = mount_rel(ns, pm, pphys, rel, sizeof rel);               // computed while the old tree is intact
    if (r < 0) return r;
    int old = ns->root;
    struct mnt *M = &ns->m[nm], *O = &ns->m[old];
    if (M->mp) { iput(M->mp); M->mp = 0; }
    M->parent = -1; M->rel[0] = 0;                                   // new_root becomes the root mount
    O->parent = pm; O->mp = inode_get(put_old); scopyn(O->rel, rel, sizeof O->rel);   // the old root hangs off put_old
    ns->root = nm;
    return 0;
}

uint32_t mount_sb_flags(const struct superblock *sb)
{
    struct mntns *ns = cur_ns();
    uint32_t f = 0;
    for (int i = 0; i < MAXMNT; i++) if (ns->m[i].used && !ns->m[i].bind && ns->m[i].root->sb == sb) f |= ns->m[i].flags;
    return f;
}
int mount_sb_readonly(const struct superblock *sb) { return (mount_sb_flags(sb) & MS_RDONLY) != 0; }

int mount_format(const struct mntns *ns, char *b, int cap, int info)
{
    int n = 0, last = 0;
    for (;;) {
        int pick = -1;
        for (int i = 0; i < MAXMNT; i++)
            if (ns->m[i].used && ns->m[i].id > last && (pick < 0 || ns->m[i].id < ns->m[pick].id)) pick = i;   // oldest first: stacked mounts come last
        if (pick < 0 || n >= cap - 220) break;
        const struct mnt *m = &ns->m[pick];
        last = m->id;
        char o[40], tg[256];
        snprintf_(o, sizeof o, "%s%s%s%s", (m->flags & MS_RDONLY) ? "ro" : "rw", (m->flags & MS_NOSUID) ? ",nosuid" : "",
                  (m->flags & MS_NODEV) ? ",nodev" : "", (m->flags & MS_NOEXEC) ? ",noexec" : "");
        mount_target(ns, pick, tg, sizeof tg);
        if (!info) n += snprintf_(b + n, cap - n, "%s %s %s %s 0 0\n", m->source, tg, m->fstype, o);
        else       n += snprintf_(b + n, cap - n, "%d %d 0:%u %s %s %s - %s %s %s\n", m->id, m->parent >= 0 ? ns->m[m->parent].id : m->id,
                                  (unsigned)m->root->sb->dev, m->subroot, tg, o, m->fstype, m->source, (m->flags & MS_RDONLY) ? "ro" : "rw");
    }
    return n < cap ? n : cap - 1;
}