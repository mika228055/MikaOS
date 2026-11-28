#include "fs/vfs.h"
#include "term/grubfb.h"
#include "term/printf.h"
#include "term/term.h"

enum { D, F, L };
struct snode { const char *name; int parent, type; const char *text; int (*gen)(char *, int); };

static int gen_vsize(char *b, int cap) { return snprintf_(b, cap, "%u,%u\n", (unsigned)fb_width, (unsigned)fb_height); }

static const struct snode tree[] = {
    /*  0 */ { "",               -1, D, 0, 0 },
    /*  1 */ { "class",           0, D, 0, 0 },
    /*  2 */ { "graphics",        1, D, 0, 0 },
    /*  3 */ { "fb0",             2, D, 0, 0 },
    /*  4 */ { "name",            3, F, "mikaos-fb\n", 0 },
    /*  5 */ { "dev",             3, F, "29:0\n", 0 },
    /*  6 */ { "bits_per_pixel",  3, F, "32\n", 0 },
    /*  7 */ { "virtual_size",    3, F, 0, gen_vsize },
    /*  8 */ { "device",          3, D, 0, 0 },
    /*  9 */ { "subsystem",       8, L, "../../../../bus/platform", 0 },   // what xf86-video-fbdev's probe wants to see
    /* 10 */ { "input",           1, D, 0, 0 },
    /* 11 */ { "event0",         10, D, 0, 0 },
    /* 12 */ { "dev",            11, F, "13:64\n", 0 },
    /* 13 */ { "name",           11, F, "AT Translated Set 2 keyboard\n", 0 },
    /* 14 */ { "event1",         10, D, 0, 0 },
    /* 15 */ { "dev",            14, F, "13:65\n", 0 },
    /* 16 */ { "name",           14, F, "ImPS/2 Generic Wheel Mouse\n", 0 },
    /* 17 */ { "bus",             0, D, 0, 0 },
    /* 18 */ { "platform",       17, D, 0, 0 },
    /* 19 */ { "devices",         0, D, 0, 0 },
    /* 20 */ { "system",         19, D, 0, 0 },
    /* 21 */ { "cpu",            20, D, 0, 0 },
    /* 22 */ { "online",         21, F, "0\n", 0 },
    /* 23 */ { "possible",       21, F, "0\n", 0 },
    /* 24 */ { "present",        21, F, "0\n", 0 },
};
#define NS ((int)(sizeof tree / sizeof tree[0]))

static struct superblock sysfs_sb = { "sysfs", 6, 0 };
static struct inode sin[NS];                                  // static inodes, like devfs: ino = index + 1

struct inode *sysfs_root(void)       { return &sin[0]; }

static int  seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scopy(char *d, const char *s)     { while ((*d++ = *s++)) ; }

static int s_lookup(struct inode *dir, const char *name, struct inode **out)
{
    int parent = (int)dir->ino - 1;
    for (int i = 1; i < NS; i++)
        if (tree[i].parent == parent && seq(tree[i].name, name)) { *out = inode_get(&sin[i]); return 0; }
    return -2;                                                // ENOENT
}

static int s_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *d)
{
    int parent = (int)dir->ino - 1;
    uint32_t i = *pos;
    if (i == 0) { scopy(d->name, ".");  d->ino = dir->ino; d->type = 4; (*pos)++; return 1; }
    if (i == 1) { scopy(d->name, ".."); d->ino = tree[parent].parent >= 0 ? (uint32_t)tree[parent].parent + 1 : 1; d->type = 4; (*pos)++; return 1; }
    uint32_t want = i - 2, k = 0;
    for (int j = 1; j < NS; j++) {
        if (tree[j].parent != parent) continue;
        if (k++ == want) {
            scopy(d->name, tree[j].name); d->ino = (uint32_t)j + 1;
            d->type = tree[j].type == D ? 4 : tree[j].type == L ? 10 : 8;
            (*pos)++;
            return 1;
        }
    }
    return 0;
}

static int s_read(struct inode *in, uint32_t pos, void *out, uint32_t n)
{
    const struct snode *s = &tree[in->ino - 1];
    char tmp[128];
    const char *text = s->text;
    if (s->gen) { s->gen(tmp, sizeof tmp); text = tmp; }
    uint32_t len = 0;
    while (text && text[len]) len++;
    if (pos >= len) return 0;
    if (n > len - pos) n = len - pos;
    uint8_t *d = out;
    for (uint32_t i = 0; i < n; i++) d[i] = (uint8_t)text[pos + i];
    return (int)n;
}

static int s_readlink(struct inode *in, char *out, uint32_t size)
{
    const char *t = tree[in->ino - 1].text;
    uint32_t n = 0;
    while (t[n]) n++;
    if (n > size) n = size;
    for (uint32_t i = 0; i < n; i++) out[i] = t[i];
    return (int)n;
}

static const struct inode_ops sys_ops = { .lookup = s_lookup, .readdir = s_readdir, .read = s_read, .readlink = s_readlink };

void sysfs_init(void)
{
    for (int i = 0; i < NS; i++) {
        struct inode *in = &sin[i];
        in->sb = &sysfs_sb; in->ino = (uint32_t)i + 1; in->ops = &sys_ops;
        in->mode = tree[i].type == D ? (S_IFDIR | 0555) : tree[i].type == L ? (S_IFLNK | 0777) : (S_IFREG | 0444);
        in->nlink = tree[i].type == D ? 2 : 1;
    }
    int r = vfs_mount("/sys", &sin[0]);
    if (r < 0) print("sysfs: cannot mount on /sys (error %u): create an empty /sys directory in the disk image\n", (uint32_t)-r);
}