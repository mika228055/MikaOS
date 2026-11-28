#pragma once
#include "common.h"
#include "fs/vfs.h"

#define MS_RDONLY  1u
#define MS_NOSUID  2u
#define MS_NODEV   4u
#define MS_NOEXEC  8u
#define MS_REMOUNT 32u
#define MS_BIND    4096u
#define MS_MOVE    8192u
#define MS_REC     16384u
#define MS_SILENT  32768u
#define MS_MASK    (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)
#define MAXMNT     32

struct process;
struct shobj;

struct mnt {
    int      used, id, parent, bind;     // parent: slot in the same table, -1 for the namespace root
    uint32_t flags;
    struct inode *root;                  // what the mount shows
    struct inode *mp;                    // the covered directory or file, in the parent's filesystem (NULL for the root mount)
    char     rel[96];                    // path of mp inside the parent mount; "" = the parent's own root (a stacked mount)
    char     source[40], fstype[12], subroot[64];
};
struct mntns { int refs, root, next_id; uint32_t id; struct mnt m[MAXMNT]; };

static inline int inode_same(const struct inode *a, const struct inode *b) { return a->sb == b->sb && a->ino == b->ino; }

struct mntns *cur_ns(void);
struct mntns *mount_init_ns(void);
struct mntns *mount_ns_of(const struct process *p);
struct mntns *ns_get(struct mntns *n);
struct mntns *ns_clone(struct mntns *old);
void          ns_put(struct mntns *n);

int  mount_over(const struct mntns *ns, int parent, const struct inode *dir);      // newest mount covering `dir` inside mount `parent`
int  mount_set_root(struct inode *root);
int  mount_add(const char *target, const char *source, const char *fstype, uint32_t flags, struct inode *root, int bind, const char *subroot);
int  mount_attach(struct mntns *ns, int pm, struct inode *mp, const char *rel, struct inode *root,
                  const char *src, const char *type, uint32_t flags, int bind, const char *subroot);
int  mount_rel(const struct mntns *ns, int pm, const char *phys, char *out, uint32_t cap);
int  mount_target(const struct mntns *ns, int i, char *out, int cap);
int  mount_bind(struct mntns *ns, int tm, struct inode *ti, const char *tphys, int sm, struct inode *si, const char *sphys, uint32_t flags);
int  mount_remount(struct mntns *ns, int i, uint32_t flags);
int  mount_unmount(struct mntns *ns, int i, int detach);
int  mount_pivot(struct mntns *ns, int nm, int pm, struct inode *put_old, const char *pphys);
uint32_t mount_sb_flags(const struct superblock *sb);
int  mount_sb_readonly(const struct superblock *sb);
int  mount_format(const struct mntns *ns, char *buf, int cap, int mountinfo);

struct inode *procfs_root(void);
struct inode *sysfs_root(void);
struct inode *devfs_root_inode(void);
struct inode *devpts_root(void);
struct inode *tmpfs_new_root(uint32_t mode);          // refcount 0: the first mount takes the reference
struct shobj *tmpfs_shobj(struct inode *in);