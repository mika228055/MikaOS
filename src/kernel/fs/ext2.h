#pragma once
#include "common.h"
#include "vfs.h"
#define EXT2_ROOT_INO 2

struct ext2_inode {
    uint32_t ino;
    uint16_t mode, uid, gid, links;
    uint32_t size, blocks, atime, ctime, mtime, dtime;
    uint32_t block[15];
};

int ext2_mount(void);
int ext2_iget(uint32_t ino, struct ext2_inode *out);
int ext2_read(const struct ext2_inode *in, uint32_t off, void *buf, uint32_t n);      // bytes read, or -errno
int ext2_readdir_next(const struct ext2_inode *dir, uint32_t *pos, uint32_t *ino, char *name, uint8_t *type);   // 1 = entry, 0 = end
int ext2_lookup(const struct ext2_inode *dir, const char *name, uint32_t *ino);
int ext2_readlink(const struct ext2_inode *in, char *buf, uint32_t max);
int ext2_namei(const char *path, struct ext2_inode *out);     
int ext2_write_inode(const struct ext2_inode *ei);
int ext2_write(struct ext2_inode *in, uint32_t off, const void *buf, uint32_t n);
int ext2_truncate(struct ext2_inode *in, uint32_t size);
int ext2_create(struct ext2_inode *dir, const char *name, uint32_t mode, struct ext2_inode *out);
int ext2_mkdir(struct ext2_inode *dir, const char *name, uint32_t mode);
int ext2_unlink(struct ext2_inode *dir, const char *name);
int ext2_rmdir(struct ext2_inode *dir, const char *name);
int ext2_link(struct ext2_inode *dir, const char *name, struct ext2_inode *target);
int ext2_symlink(struct ext2_inode *dir, const char *name, const char *target);
int ext2_rename(struct ext2_inode *odir, const char *oname, struct ext2_inode *ndir, const char *nname);
int ext2_setattr(struct ext2_inode *in, uint32_t valid, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t atime, uint32_t mtime);
int ext2_destroy_inode(uint32_t ino);
int ext2_sync(void);