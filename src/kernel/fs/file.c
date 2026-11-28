// file.c
#include "fs/file.h"
#include "mem/kheap.h"
#include "tty/tty.h"
#include "fs/vfs.h"
#include "userspace/proc.h"
#include "kabi.h"

struct file *console_file;

struct file *file_alloc(int type)
{
    struct file *f = kzalloc(sizeof *f);
    if (f) { f->refcount = 1; f->type = type; }
    return f;
}
struct file *file_get(struct file *f) { f->refcount++; return f; }
int file_inode_in_use(const struct superblock *sb, uint32_t ino)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *p = proc_slot(i);
        if (p->state == P_UNUSED) continue;
        for (int j = 0; j < MAX_FDS; j++) {
            struct file *f = p->files->fds[j];
            if (f && f->inode && f->inode->sb == sb && f->inode->ino == ino) return 1;
        }
    }
    return 0;
}

uint32_t file_poll(struct file *f)
{
    if (f->ops && f->ops->poll) return f->ops->poll(f);
    if (f->type == F_CONSOLE) return tty_poll();
    return POLLIN | POLLOUT;                                // regular files and plain devices: always ready
}

void file_put(struct file *f)
{
    if (--f->refcount > 0) return;
    if (f->ops && f->ops->close) f->ops->close(f);
    if (f->inode) {
        struct inode *in = f->inode;
        if (in->ops && in->ops->last_close && !file_inode_in_use(in->sb, in->ino)) in->ops->last_close(in);
        iput(in);
    }
    kfree(f->path);
    kfree(f);
}

void file_init(void)
{
    console_file = file_alloc(F_CONSOLE);
    console_file->flags = 2;                       // O_RDWR
}