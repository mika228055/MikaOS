// devfs.c
#include "fs/devfs.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "tty/tty.h"
#include "term/term.h"
#include "userspace/proc.h"                       // ticks

void random_fill(uint8_t *buf, uint32_t len)       // NOT cryptographically secure
{
    static uint32_t s = 0x9E3779B9u;
    uint32_t tsc;
    asm volatile("rdtsc" : "=a"(tsc) : : "edx");
    s ^= ticks * 2654435761u ^ tsc;
    for (uint32_t i = 0; i < len; i++) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; buf[i] = s >> 24; }
}

static int null_read(struct file *f, void *b, uint32_t n)        { (void)f; (void)b; (void)n; return 0; }
static int null_write(struct file *f, const void *b, uint32_t n) { (void)f; (void)b; return (int)n; }
static int full_write(struct file *f, const void *b, uint32_t n) { (void)f; (void)b; (void)n; return -28; }   // ENOSPC
static int zero_read(struct file *f, void *b, uint32_t n)
{
    (void)f;
    if (n > 65536) n = 65536;
    uint8_t *p = b;
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
    return (int)n;
}
static int rand_read(struct file *f, void *b, uint32_t n)
{
    (void)f;
    if (n > 4096) n = 4096;
    random_fill(b, n);
    return (int)n;
}
static int tty_dev_read(struct file *f, void *b, uint32_t n)        { (void)f; return tty_read(b, n); }
static int tty_dev_write(struct file *f, const void *b, uint32_t n) { (void)f; tty_write(b, n); return (int)n; }
static int tty_dev_ioctl(struct file *f, uint32_t c, uint32_t a)    { (void)f; return tty_ioctl(c, a); }

extern const struct file_ops fb_ops;

static const struct file_ops null_ops = { .read = null_read,    .write = null_write };
static const struct file_ops zero_ops = { .read = zero_read,    .write = null_write };
static const struct file_ops full_ops = { .read = zero_read,    .write = full_write };
static const struct file_ops rand_ops = { .read = rand_read,    .write = null_write };
static const struct file_ops tty_ops  = { .read = tty_dev_read, .write = tty_dev_write, .ioctl = tty_dev_ioctl };

struct dev { const char *name; uint32_t mode, rdev; const struct file_ops *fops; struct inode inode; };

extern const struct file_ops ptmx_ops, pts_ops;

static struct dev devs[] = {
    { "null",    0666, 0x0103, &null_ops },
    { "zero",    0666, 0x0105, &zero_ops },
    { "full",    0666, 0x0107, &full_ops },
    { "random",  0666, 0x0108, &rand_ops },
    { "urandom", 0666, 0x0109, &rand_ops },
    { "tty",     0666, 0x0500, &tty_ops  },
    { "console", 0666, 0x0501, &tty_ops  },
    { "fb0",  0666, 0x1D00, &fb_ops  },     // major 29, minor 0: the framebuffer
    { "tty0", 0666, 0x0400, &tty_ops },     // the "current virtual console": X-style programs open this
    { "tty1", 0666, 0x0401, &tty_ops },  
    { "ptmx", 0666, 0x0502, &ptmx_ops }
};
#define NDEV ((uint32_t)(sizeof devs / sizeof devs[0]))

static struct superblock devfs_sb = { "devfs", 3, 0 };
static struct inode devfs_root;

struct inode *devfs_root_inode(void) { return &devfs_root; }

static int seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scopy(char *d, const char *s) { while ((*d++ = *s++)) ; }

extern const struct file_ops input_ops;
#define NEV 2
static const char *evnames[NEV] = { "event0", "event1" };
static struct inode ev_nodes[NEV];
static struct inode input_dir;

int pty_active(int idx);
#define NPTS 8

static struct inode pts_dir, pts_nodes[NPTS];

static int p_lookup(struct inode *dir, const char *name, struct inode **out)
{
    (void)dir;
    if (!*name) return -2;
    int n = 0;
    for (; *name; name++) {
        if (*name < '0' || *name > '9') return -2;
        n = n * 10 + (*name - '0');
        if (n >= 64) return -2;
    }
    if (n >= NPTS || !pty_active(n)) return -2;                      // only ptys whose master is open exist
    *out = inode_get(&pts_nodes[n]);
    return 0;
}

static int p_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *d)
{
    (void)dir;
    uint32_t i = *pos;
    if (i == 0) { scopy(d->name, "."); d->ino = 98; d->type = 4; (*pos)++; return 1; }
    if (i == 1) { scopy(d->name, ".."); d->ino = 1; d->type = 4; (*pos)++; return 1; }
    for (uint32_t k = i - 2; k < NPTS; k++)
        if (pty_active((int)k)) { d->name[0] = (char)('0' + k); d->name[1] = 0; d->ino = 200 + k; d->type = 2; *pos = k + 3; return 1; }
    return 0;
}
static const struct inode_ops pts_dir_ops = { .lookup = p_lookup, .readdir = p_readdir };

static int i_lookup(struct inode *dir, const char *name, struct inode **out)
{
    (void)dir;
    for (int i = 0; i < NEV; i++)
        if (seq(evnames[i], name)) { *out = inode_get(&ev_nodes[i]); return 0; }
    return -2;
}

static int i_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *d)
{
    (void)dir;
    uint32_t i = *pos;
    if (i == 0)              { scopy(d->name, ".");  d->ino = 99; d->type = 4; }
    else if (i == 1)         { scopy(d->name, ".."); d->ino = 1;  d->type = 4; }
    else if (i - 2 < NEV)    { scopy(d->name, evnames[i - 2]); d->ino = 100 + i - 2; d->type = 2; }
    else return 0;
    (*pos)++;
    return 1;
}

static const struct inode_ops input_dir_ops = { .lookup = i_lookup, .readdir = i_readdir };

static int d_lookup(struct inode *dir, const char *name, struct inode **out)
{
    (void)dir;
    if (seq(name, "pts")) { *out = inode_get(&pts_dir); return 0; }
    if (seq(name, "input")) { *out = inode_get(&input_dir); return 0; }
    for (uint32_t i = 0; i < NDEV; i++)
        if (seq(devs[i].name, name)) { *out = inode_get(&devs[i].inode); return 0; }
    return -2;                                                    // ENOENT
}

static int d_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *d)
{
    (void)dir;
    uint32_t i = *pos;
    if (i == 0)                { scopy(d->name, ".");  d->ino = 1; d->type = 4; }
    else if (i == 1)           { scopy(d->name, ".."); d->ino = 1; d->type = 4; }
    else if (i - 2 < NDEV)     { scopy(d->name, devs[i - 2].name); d->ino = i; d->type = 2; }
    else if (i - 2 == NDEV) { scopy(d->name, "input"); d->ino = 99; d->type = 4; }
    else if (i - 2 == NDEV + 1) { scopy(d->name, "pts"); d->ino = 98; d->type = 4; }
    else return 0;
    (*pos)++;
    return 1;
}

static const struct inode_ops devfs_dir_ops = { .lookup = d_lookup, .readdir = d_readdir };

void devfs_init(void)
{
    devfs_root.sb = &devfs_sb; devfs_root.ino = 1; devfs_root.mode = S_IFDIR | 0755;
    devfs_root.nlink = 2;      devfs_root.ops = &devfs_dir_ops;
    for (uint32_t i = 0; i < NDEV; i++) {
        struct inode *in = &devs[i].inode;
        in->sb = &devfs_sb; in->ino = i + 2; in->mode = S_IFCHR | devs[i].mode;
        in->nlink = 1;      in->rdev = devs[i].rdev; in->fops = devs[i].fops;
    }
    input_dir.sb = &devfs_sb; input_dir.ino = 99; input_dir.mode = S_IFDIR | 0755;
    input_dir.nlink = 2;      input_dir.ops = &input_dir_ops;
    for (int i = 0; i < NEV; i++) {
        struct inode *in = &ev_nodes[i];
        in->sb = &devfs_sb; in->ino = 100 + i; in->mode = S_IFCHR | 0666;
        in->nlink = 1;      in->rdev = 0x0D40 + i; in->fops = &input_ops;    // major 13, minor 64 + i
    }
    pts_dir.sb = &devfs_sb; pts_dir.ino = 98; pts_dir.mode = S_IFDIR | 0755; pts_dir.nlink = 2; pts_dir.ops = &pts_dir_ops;
    for (int i = 0; i < NPTS; i++) {
        struct inode *in = &pts_nodes[i];
        in->sb = &devfs_sb; in->ino = 200 + i; in->mode = S_IFCHR | 0620;
        in->nlink = 1;      in->rdev = 0x8800 + i; in->fops = &pts_ops;      // major 136, like Linux
    }
    int r = vfs_mount("/dev", &devfs_root);
    if (r < 0) print("devfs: cannot mount on /dev (error %u): put an empty /dev directory in the disk image\n", (uint32_t)-r);
}