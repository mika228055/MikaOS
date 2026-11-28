// file.h
#pragma once
#include "common.h"
#include "fs/vfs.h"

#define MAX_FDS 256
enum { F_CONSOLE = 1, F_INODE = 2, F_PIPE = 3, F_DEV = 4, F_SOCKET = 5, F_EPOLL = 6, F_EVENT = 7, F_SIGNAL = 8 };

struct rnode;
struct file;

struct file_ops {
    int  (*read)(struct file *f, void *buf, uint32_t n);          // buffers are already validated
    int  (*write)(struct file *f, const void *buf, uint32_t n);
    uint32_t (*poll)(struct file *f);
    int (*mmap)(struct file *f, uint32_t va, uint32_t len, uint32_t off, uint32_t prot);
    int  (*ioctl)(struct file *f, uint32_t cmd, uint32_t arg);
    void (*close)(struct file *f);                                 // last reference dropped
    int (*open)(struct file *f, struct inode *in);
};

struct inode;
struct file {
    int refcount, type;
    struct inode *inode;               // F_INODE and F_DEV: holds a reference
    char *path;
    const struct file_ops *ops;        // F_PIPE and F_DEV
    void *priv;
    uint32_t pos, flags;
};

extern struct file *console_file;
void         file_init(void);
struct file *file_alloc(int type);
uint32_t file_poll(struct file *f);
struct file *file_get(struct file *f);
void         file_put(struct file *f);
struct superblock;
int file_inode_in_use(const struct superblock *sb, uint32_t ino);