#include "fs/vfs.h"
#include "fs/ext2.h"
#include "fs/ext2_priv.h"
#include "fs/file.h"
#include "mem/kheap.h"
#include "kabi.h"

struct ext2_vinode { struct inode vi; struct ext2_inode ei; };       // `vi` first: kfree(inode) frees both

static int e_statfs(struct statfs_info *si);
static int in_use(uint32_t ino);
static struct superblock ext2_sb = { "ext2", 2, 0, ext2_sync, e_statfs };
static const struct inode_ops ext2_iops;

static void kcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

static void sync_fields(struct inode *in, const struct ext2_inode *ei)
{
    in->mode = ei->mode;   in->nlink = ei->links; in->uid = ei->uid;   in->gid = ei->gid;
    in->size = ei->size;   in->blocks = ei->blocks;
    in->atime = ei->atime; in->mtime = ei->mtime; in->ctime = ei->ctime;
}

static struct inode *wrap(const struct ext2_inode *ei)
{
    struct ext2_vinode *v = kzalloc(sizeof *v);
    if (!v) return 0;
    kcopy(&v->ei, ei, sizeof *ei);
    struct inode *in = &v->vi;
    in->sb = &ext2_sb;
    in->ino = ei->ino;
    in->ops = &ext2_iops;
    in->priv = &v->ei;
    in->refcount = 1;
    sync_fields(in, ei);
    return in;
}

static void refresh(struct inode *in)                                // other processes may have changed it since we last looked
{
    if (ext2_iget(in->ino, in->priv) == 0) sync_fields(in, in->priv);
}

static int e_lookup(struct inode *dir, const char *name, struct inode **out)
{
    refresh(dir);
    uint32_t ino;
    struct ext2_inode ei;
    int r = ext2_lookup(dir->priv, name, &ino);
    if (r < 0) return r;
    if ((r = ext2_iget(ino, &ei)) < 0) return r;
    *out = wrap(&ei);
    return *out ? 0 : -ENOMEM;
}

static int e_read(struct inode *in, uint32_t off, void *buf, uint32_t n) { refresh(in); return ext2_read(in->priv, off, buf, n); }
static int e_readlink(struct inode *in, char *buf, uint32_t max)         { return ext2_readlink(in->priv, buf, max); }
static void e_release(struct inode *in)                                  { kfree(in); }
static void e_refresh(struct inode *in)                                  { refresh(in); }

static int e_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *d)
{
    static const uint8_t dt[8] = { 0, 8, 4, 2, 6, 1, 12, 10 };       // ext2 file_type -> DT_*
    uint32_t ino;
    uint8_t type;
    refresh(dir);
    int r = ext2_readdir_next(dir->priv, pos, &ino, d->name, &type);
    if (r <= 0) return r;
    d->ino = ino;
    d->type = type < 8 ? dt[type] : 0;
    return 1;
}

static int e_write(struct inode *in, uint32_t off, const void *buf, uint32_t n)
{
    refresh(in);
    int r = ext2_write(in->priv, off, buf, n);
    sync_fields(in, in->priv);
    return r;
}

static int e_truncate(struct inode *in, uint32_t size)
{
    refresh(in);
    int r = ext2_truncate(in->priv, size);
    sync_fields(in, in->priv);
    return r;
}

static int e_create(struct inode *dir, const char *name, uint32_t mode, struct inode **out)
{
    refresh(dir);
    struct ext2_inode ei;
    int r = ext2_create(dir->priv, name, mode, &ei);
    sync_fields(dir, dir->priv);
    if (r < 0) return r;
    *out = wrap(&ei);
    return *out ? 0 : -ENOMEM;
}

static int e_mkdir(struct inode *dir, const char *name, uint32_t mode)
{
    refresh(dir);
    int r = ext2_mkdir(dir->priv, name, mode);
    sync_fields(dir, dir->priv);
    return r;
}

static int e_unlink(struct inode *dir, const char *name)
{
    refresh(dir);
    int r = ext2_unlink(dir->priv, name);
    sync_fields(dir, dir->priv);
    return r;
}

static int e_rmdir(struct inode *dir, const char *name)
{
    refresh(dir);
    int r = ext2_rmdir(dir->priv, name);
    sync_fields(dir, dir->priv);
    return r;
}

static int e_symlink(struct inode *dir, const char *name, const char *target)
{
    refresh(dir);
    int r = ext2_symlink(dir->priv, name, target);
    sync_fields(dir, dir->priv);
    return r;
}

static int e_link(struct inode *dir, const char *name, struct inode *target)
{
    refresh(dir); refresh(target);
    int r = ext2_link(dir->priv, name, target->priv);
    sync_fields(dir, dir->priv); sync_fields(target, target->priv);
    return r;
}

static int e_rename(struct inode *odir, const char *oname, struct inode *ndir, const char *nname)
{
    refresh(odir); refresh(ndir);
    int r = ext2_rename(odir->priv, oname, ndir->priv, nname);
    refresh(odir); refresh(ndir);                                    // ext2_rename may have changed either one
    return r;
}

static int e_setattr(struct inode *in, uint32_t valid, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t at, uint32_t mt)
{
    refresh(in);
    int r = ext2_setattr(in->priv, valid, mode, uid, gid, at, mt);
    sync_fields(in, in->priv);
    return r;
}

static void e_last_close(struct inode *in)                           // an unlinked-while-open file dies with its last close
{
    struct ext2_inode ei;
    if (ext2_iget(in->ino, &ei) == 0 && ei.links == 0 && ei.dtime == 0) ext2_destroy_inode(in->ino);
}

static int e_statfs(struct statfs_info *si)
{
    si->type = 0xEF53;  si->bsize = fs.block_size;  si->blocks = fs.blocks_count;
    si->bfree = si->bavail = fs.free_blocks;
    si->files = fs.inodes_count;  si->ffree = fs.free_inodes;  si->namelen = 255;
    return 0;
}

static int in_use(uint32_t ino) { return file_inode_in_use(&ext2_sb, ino); }

static const struct inode_ops ext2_iops = {
    .lookup = e_lookup, .read = e_read, .readdir = e_readdir, .readlink = e_readlink, .release = e_release,
    .write = e_write, .truncate = e_truncate, .create = e_create, .mkdir = e_mkdir, .unlink = e_unlink,
    .rmdir = e_rmdir, .symlink = e_symlink, .link = e_link, .rename = e_rename, .setattr = e_setattr,
    .refresh = e_refresh, .last_close = e_last_close,
};

struct inode *ext2_vfs_root(void)
{
    struct ext2_inode ei;
    ext2_in_use_hook = in_use;
    if (ext2_iget(EXT2_ROOT_INO, &ei) < 0) return 0;
    return wrap(&ei);
}