#pragma once
#include "common.h"

struct file_ops;
struct rnode {
    char *name; const uint8_t *data; uint32_t size; int is_dir; struct rnode *next;
    uint32_t mode;
    const struct file_ops *dev;          // non-NULL: device node
    uint32_t rdev;                       // (major << 8) | minor
};

int  path_normalize(const char *in, char *out, int outsz);   // "/a/./b/../c//" -> "a/c"; returns length, or -1
int  ramfs_init(const uint8_t *tar, uint32_t size);          // returns number of entries loaded (0 = not a tar)
const struct rnode *ramfs_lookup(const char *normalized);    // "" is the root directory
const struct rnode *ramfs_dir_entry(const struct rnode *dir, uint32_t index, const char **name);
struct rnode *ramfs_add(const char *path, int is_dir, uint32_t mode, const struct file_ops *dev, uint32_t rdev);