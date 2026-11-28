#pragma once
#include "common.h"

#define S_IFMT  0170000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFLNK 0120000
#define S_IFCHR 0020000
#define S_IFSOCK 0140000
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define ATTR_MODE  1
#define ATTR_UID   2
#define ATTR_GID   4
#define ENOSYS 38
#define ATTR_ATIME 8
#define ATTR_MTIME 16

struct inode;
struct file_ops;

struct statfs_info { uint32_t type, bsize, blocks, bfree, bavail, files, ffree, namelen; };

struct superblock {
    const char *name; uint32_t dev; void *priv;
    int (*sync)(void);                                       // may be NULL
    int (*statfs)(struct statfs_info *);                     // may be NULL
};

struct vfs_dirent { uint32_t ino; uint8_t type; char name[256]; };      // type: DT_* (4 = dir, 8 = file, 10 = link, 2 = chr)

struct inode_ops {
    int  (*lookup)(struct inode *dir, const char *name, struct inode **out);     // *out comes with one reference
    int  (*read)(struct inode *in, uint32_t off, void *buf, uint32_t n);
    int  (*readdir)(struct inode *dir, uint32_t *pos, struct vfs_dirent *d);     // 1 = entry, 0 = end, <0 = error
    int  (*readlink)(struct inode *in, char *buf, uint32_t max);
    void (*release)(struct inode *in);               
    int  (*write)(struct inode *in, uint32_t off, const void *buf, uint32_t n);
    int  (*truncate)(struct inode *in, uint32_t size);
    int  (*create)(struct inode *dir, const char *name, uint32_t mode, struct inode **out);
    int  (*mkdir)(struct inode *dir, const char *name, uint32_t mode);
    int  (*unlink)(struct inode *dir, const char *name);
    int  (*rmdir)(struct inode *dir, const char *name);
    int  (*symlink)(struct inode *dir, const char *name, const char *target);
    int  (*link)(struct inode *dir, const char *name, struct inode *target);
    int  (*rename)(struct inode *odir, const char *oname, struct inode *ndir, const char *nname);
    int  (*setattr)(struct inode *in, uint32_t valid, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t atime, uint32_t mtime);
    void (*refresh)(struct inode *in);                       // reload size/times from the filesystem
    int  (*follow)(struct inode *in, struct inode **out);        // magic symlink: resolve directly. -ENOSYS = ordinary link, use readlink
    void (*last_close)(struct inode *in);                              // last reference dropped
};

struct inode {
    struct superblock *sb;
    uint32_t ino, mode, nlink, uid, gid, size, blocks, rdev, atime, mtime, ctime;
    const struct inode_ops *ops;
    const struct file_ops  *fops;       // character devices
    void *priv;
    int refcount;
};

struct inode *inode_get(struct inode *in);
void          iput(struct inode *in);

int           vfs_mount_root(struct inode *root);                  // takes the caller's reference
int           vfs_mount(const char *path, struct inode *root);     // mounts `root` on an existing directory
struct inode *vfs_root(void);                                      // returns a new reference

/* start/start_path: where a relative path begins ("" = the root). phys (optional) receives the physical path of the result,
 * without a leading slash ("" = root). follow_last: follow a symlink in the final component. */
int  vfs_walk(struct inode *start, const char *start_path, const char *path, int follow_last,
              struct inode **out, char *phys, uint32_t physmax);
int vfs_walk_ex(struct inode *start, const char *start_path, const char *path, int follow_last, struct inode **out, char *phys, uint32_t physmax, int *mnt_out);
int  vfs_load(struct inode *in, uint8_t **buf);   
int vfs_sync_all(void);