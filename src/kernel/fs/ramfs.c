#include "fs/ramfs.h"
#include "mem/kheap.h"

static struct rnode root = { .name = "", .is_dir = 1, .mode = 0755 };
static struct rnode *first, *last;

static uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static int seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

int path_normalize(const char *in, char *out, int outsz)
{
    int len = 0;
    const char *p = in;
    while (*p) {
        while (*p == '/') p++;
        const char *s = p;
        while (*p && *p != '/') p++;
        int n = (int)(p - s);
        if (n == 0) break;
        if (n == 1 && s[0] == '.') continue;
        if (n == 2 && s[0] == '.' && s[1] == '.') {              // drop the last component
            while (len > 0 && out[len - 1] != '/') len--;
            if (len > 0) len--;
            continue;
        }
        if (len + n + 2 > outsz) return -1;
        if (len) out[len++] = '/';
        for (int i = 0; i < n; i++) out[len++] = s[i];
    }
    out[len] = 0;
    return len;
}

static const char *child_basename(const char *dir, const char *name)   // basename if `name` is a direct child of `dir`
{
    uint32_t dl = slen(dir);
    if (dl) {
        for (uint32_t i = 0; i < dl; i++) if (name[i] != dir[i]) return 0;
        if (name[dl] != '/') return 0;
        name += dl + 1;
    }
    for (const char *p = name; *p; p++) if (*p == '/') return 0;       // deeper than one level
    return *name ? name : 0;
}

// entry 0 = ".", 1 = "..", then children in archive order. Returns 0 at the end.
const struct rnode *ramfs_dir_entry(const struct rnode *dir, uint32_t index, const char **name)
{
    if (index == 0) { *name = ".";  return dir; }
    if (index == 1) { *name = ".."; return dir; }                      // no parent links: good enough
    index -= 2;
    for (struct rnode *n = first; n; n = n->next) {
        const char *base = child_basename(dir->name, n->name);
        if (!base) continue;
        if (index-- == 0) { *name = base; return n; }
    }
    return 0;
}

static uint32_t parse_octal(const uint8_t *p, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (p[i] - '0');
    return v;
}

struct rnode *ramfs_add(const char *path, int is_dir, uint32_t mode, const struct file_ops *dev, uint32_t rdev)
{
    char norm[300];
    if (path_normalize(path, norm, sizeof norm) <= 0) return 0;
    struct rnode *ex = (struct rnode *)ramfs_lookup(norm);
    if (ex) return ex;                                        // already provided by the tar

    struct rnode *n = kzalloc(sizeof *n);
    uint32_t len = slen(norm);
    char *name = kmalloc(len + 1);
    if (!n || !name) return 0;                                // boot time only: nothing to clean up
    for (uint32_t i = 0; i <= len; i++) name[i] = norm[i];
    n->name = name; n->is_dir = is_dir; n->mode = mode; n->dev = dev; n->rdev = rdev;
    if (last) last->next = n; else first = n;
    last = n;
    return n;
}

int ramfs_init(const uint8_t *tar, uint32_t size)
{
    int count = 0;
    uint32_t off = 0;

    while (off + 512 <= size) {
        const uint8_t *h = tar + off;
        if (h[0] == 0) break;                                              // end-of-archive
        if (h[257] != 'u' || h[258] != 's' || h[259] != 't' || h[260] != 'a' || h[261] != 'r') break;

        uint32_t fsize = parse_octal(h + 124, 12);
        uint8_t  type  = h[156];
        if (fsize > size - off - 512) break;                               // truncated archive

        char raw[300], norm[300];
        int n = 0;
        if (h[345]) { for (int i = 0; i < 155 && h[345 + i]; i++) raw[n++] = h[345 + i]; raw[n++] = '/'; }
        for (int i = 0; i < 100 && h[i]; i++) raw[n++] = h[i];
        raw[n] = 0;

        if (path_normalize(raw, norm, sizeof norm) > 0 && (type == '0' || type == 0 || type == '5')) {
            struct rnode *node = kzalloc(sizeof *node);
            uint32_t len = slen(norm);
            char *name = kmalloc(len + 1);
            if (!node || !name) break;
            for (uint32_t i = 0; i <= len; i++) name[i] = norm[i];
            node->name   = name;
            node->data   = h + 512;
            node->size   = fsize;
            node->is_dir = (type == '5');
            node->mode = parse_octal(h + 100, 8) & 07777;
            if (last) last->next = node; else first = node;
            last = node;
            count++;
        }
        off += 512 + ((fsize + 511) & ~511u);
    }
    return count;
}

const struct rnode *ramfs_lookup(const char *norm)
{
    if (norm[0] == 0) return &root;
    for (struct rnode *n = first; n; n = n->next)
        if (seq(n->name, norm)) return n;
    return 0;
}