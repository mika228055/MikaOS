// ext2.c
#include "fs/ext2.h"
#include "ata/ata.h"
#include "fs/bcache.h"
#include "mem/kheap.h"
#include "term/term.h"
#include "fs/ext2_priv.h"

#define EIO 5
#define ENOENT 2
#define ENOTDIR 20
#define EINVAL 22
#define ENOSYS 38
#define ENAMETOOLONG 36
#define ELOOP 40
#define MAX_SYMLINKS 16

struct ext2_fs fs;

static uint16_t rd16(const void *p, uint32_t o) { return *(const uint16_t *)((const uint8_t *)p + o); }
static uint32_t rd32(const void *p, uint32_t o) { return *(const uint32_t *)((const uint8_t *)p + o); }
static uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static int  seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void kcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void kzero(void *d, uint32_t n) { uint8_t *a = d; while (n--) *a++ = 0; }

int ext2_mount(void)
{
    uint8_t *sb = kmalloc(1024);
    if (!sb) return -EIO;
    if (ata_read(2, 2, sb) < 0) { kfree(sb); return -EIO; }                  // superblock: bytes 1024..2047

    if (rd16(sb, 56) != 0xEF53) { print("ext2: bad magic (not an ext2 filesystem)\n"); kfree(sb); return -EINVAL; }

    uint32_t log = rd32(sb, 24);
    uint32_t rev = rd32(sb, 76);
    uint32_t incompat = rd32(sb, 96);
    if (log > 2) { print("ext2: block size above 4 KiB is not supported\n"); kfree(sb); return -ENOSYS; }
    if (incompat & ~0x2u) {                                                  // only FILETYPE is fine
        print("ext2: unsupported incompat features 0x%X (extents/flex_bg/journal recovery/...)\n", incompat & ~0x2u);
        kfree(sb);
        return -ENOSYS;
    }

    fs.block_size       = 1024u << log;
    fs.inodes_count     = rd32(sb, 0);
    fs.blocks_count     = rd32(sb, 4);
    fs.first_data_block = rd32(sb, 20);
    fs.blocks_per_group = rd32(sb, 32);
    fs.inodes_per_group = rd32(sb, 40);
    fs.inode_size       = rev >= 1 ? rd16(sb, 88) : 128;
    fs.first_ino = rev >= 1 ? rd32(sb, 84) : 11;
    fs.writable  = !(rd32(sb, 100) & ~0x3u); 
    kfree(sb);

    if (!fs.blocks_per_group || !fs.inodes_per_group || fs.inode_size < 128 || fs.inode_size > fs.block_size) return -EINVAL;
    fs.ngroups = (fs.blocks_count - fs.first_data_block + fs.blocks_per_group - 1) / fs.blocks_per_group;

    bcache_init(fs.block_size);

    uint32_t gdt_bytes = fs.ngroups * 32;
    fs.gdt = kmalloc(gdt_bytes);
    if (!fs.gdt) return -EIO;
    uint32_t gdt_block = fs.first_data_block + 1;                            // the block after the superblock
    for (uint32_t off = 0; off < gdt_bytes; off += fs.block_size) {
        uint32_t chunk = gdt_bytes - off < fs.block_size ? gdt_bytes - off : fs.block_size;
        if (blk_read(gdt_block + off / fs.block_size, 0, fs.gdt + off, chunk) < 0) return -EIO;
    }

    fs.gfree_blocks = kzalloc(fs.ngroups * 2);
    fs.gfree_inodes = kzalloc(fs.ngroups * 2);
    fs.gused_dirs   = kzalloc(fs.ngroups * 2);
    uint8_t *bm = kmalloc(fs.block_size);
    if (!fs.gfree_blocks || !fs.gfree_inodes || !fs.gused_dirs || !bm) return -EIO;
    for (uint32_t g = 0; g < fs.ngroups; g++) {                 // recount from the bitmaps: the on-disk counters may be stale
        uint32_t first = fs.first_data_block + g * fs.blocks_per_group;
        uint32_t nb = fs.blocks_count - first < fs.blocks_per_group ? fs.blocks_count - first : fs.blocks_per_group;
        uint32_t zeros = 0;
        if (blk_read(rd32(fs.gdt, g * 32), 0, bm, fs.block_size) < 0) return -EIO;
        for (uint32_t i = 0; i < nb; i++) if (!(bm[i / 8] & (1u << (i % 8)))) zeros++;
        fs.gfree_blocks[g] = zeros;
        zeros = 0;
        if (blk_read(rd32(fs.gdt, g * 32 + 4), 0, bm, fs.block_size) < 0) return -EIO;
        for (uint32_t i = 0; i < fs.inodes_per_group; i++) if (!(bm[i / 8] & (1u << (i % 8)))) zeros++;
        fs.gfree_inodes[g] = zeros;
        fs.gused_dirs[g] = rd16(fs.gdt, g * 32 + 16);
        fs.free_blocks += fs.gfree_blocks[g];
        fs.free_inodes += fs.gfree_inodes[g];
    }
    kfree(bm);
    if (!fs.writable) print("ext2: unsupported ro_compat features, mounting READ-ONLY\n");

    fs.mounted = 1;
    print("ext2: %u KiB blocks, %u groups, %u inodes (inode size %u)\n",
          fs.block_size / 1024, fs.ngroups, fs.inodes_count, fs.inode_size);
    return 0;
}

int ext2_iget(uint32_t ino, struct ext2_inode *out)
{
    if (!fs.mounted || ino == 0 || ino > fs.inodes_count) return -EINVAL;
    uint32_t g   = (ino - 1) / fs.inodes_per_group;
    uint32_t idx = (ino - 1) % fs.inodes_per_group;
    uint32_t table = rd32(fs.gdt, g * 32 + 8);                               // bg_inode_table
    uint32_t byte  = idx * fs.inode_size;

    uint8_t raw[128];
    if (blk_read(table + byte / fs.block_size, byte % fs.block_size, raw, 128) < 0) return -EIO;

    out->ino   = ino;
    out->mode  = rd16(raw, 0);
    out->uid   = rd16(raw, 2);
    out->size  = rd32(raw, 4);
    out->atime = rd32(raw, 8);
    out->ctime = rd32(raw, 12);
    out->mtime = rd32(raw, 16);
    out->dtime = rd32(raw, 20);
    out->gid   = rd16(raw, 24);
    out->links = rd16(raw, 26);
    out->blocks = rd32(raw, 28);
    for (int i = 0; i < 15; i++) out->block[i] = rd32(raw, 40 + 4 * i);
    return 0;
}

/* ---- logical block -> physical block (0 = hole) ---- */

static uint32_t ptr_at(uint32_t blk, uint32_t idx)
{
    uint32_t v = 0;
    if (!blk || blk >= fs.blocks_count) return 0;
    if (blk_read(blk, idx * 4, &v, 4) < 0) return 0;
    return v;
}

uint32_t ext2_bmap(const struct ext2_inode *in, uint32_t lb)
{
    uint32_t P = fs.block_size / 4;                                          // pointers per block
    if (lb < 12) return in->block[lb];
    lb -= 12;
    if (lb < P) return ptr_at(in->block[12], lb);                            // single indirect
    lb -= P;
    if (lb < P * P) return ptr_at(ptr_at(in->block[13], lb / P), lb % P);    // double indirect
    lb -= P * P;
    return ptr_at(ptr_at(ptr_at(in->block[14], lb / (P * P)), (lb / P) % P), lb % P);   // triple
}

int ext2_read(const struct ext2_inode *in, uint32_t off, void *vbuf, uint32_t n)
{
    uint8_t *buf = vbuf;
    if (off >= in->size) return 0;
    if (n > in->size - off) n = in->size - off;

    uint32_t done = 0, bs = fs.block_size;
    while (done < n) {
        uint32_t pos = off + done, boff = pos % bs;
        uint32_t chunk = bs - boff;
        if (chunk > n - done) chunk = n - done;
        uint32_t pb = ext2_bmap(in, pos / bs);
        if (pb == 0) kzero(buf + done, chunk);                               // sparse hole
        else if (blk_read(pb, boff, buf + done, chunk) < 0) return done ? (int)done : -EIO;
        done += chunk;
    }
    return (int)done;
}

/* ---- directories ---- */

int ext2_readdir_next(const struct ext2_inode *dir, uint32_t *pos, uint32_t *ino, char *name, uint8_t *type)
{
    while (*pos + 8 <= dir->size) {
        uint8_t h[8];
        if (ext2_read(dir, *pos, h, 8) != 8) return -EIO;
        uint32_t e_ino = rd32(h, 0);
        uint16_t rec = rd16(h, 4);
        uint8_t nlen = h[6], ftype = h[7];
        if (rec < 8 || (rec & 3) || *pos + rec > dir->size) return -EIO;    // corrupt directory
        if (e_ino) {
            if (ext2_read(dir, *pos + 8, name, nlen) != nlen) return -EIO;
            name[nlen] = 0;
            *ino = e_ino;
            *type = ftype;
            *pos += rec;
            return 1;
        }
        *pos += rec;                                                          // deleted entry
    }
    return 0;
}

int ext2_lookup(const struct ext2_inode *dir, const char *name, uint32_t *ino_out)
{
    uint32_t pos = 0, ino;
    uint8_t type;
    char n[256];
    int r;
    while ((r = ext2_readdir_next(dir, &pos, &ino, n, &type)) > 0)
        if (seq(n, name)) { *ino_out = ino; return 0; }
    return r < 0 ? r : -ENOENT;
}

int ext2_readlink(const struct ext2_inode *in, char *buf, uint32_t max)
{
    if ((in->mode & S_IFMT) != S_IFLNK) return -EINVAL;
    uint32_t n = in->size < max ? in->size : max;
    if (in->size < 60 && in->blocks == 0) {                                   // fast symlink: the target lives in i_block[]
        kcopy(buf, in->block, n);
        return (int)n;
    }
    return ext2_read(in, 0, buf, n);
}

/* ---- path lookup with symlink following (single filesystem; the VFS version comes next) ---- */

int ext2_namei(const char *path, struct ext2_inode *out)
{
    char buf[512], name[256];
    struct ext2_inode dir, node;
    int links = 0;

    uint32_t len = slen(path);
    if (len >= sizeof buf) return -ENAMETOOLONG;
    kcopy(buf, path, len + 1);

    int r = ext2_iget(EXT2_ROOT_INO, &dir);
    if (r < 0) return r;

    const char *p = buf;
    for (;;) {
        while (*p == '/') p++;
        if (*p == 0) { *out = dir; return 0; }

        uint32_t n = 0;
        while (p[n] && p[n] != '/') n++;
        if (n >= sizeof name) return -ENAMETOOLONG;
        kcopy(name, p, n);
        name[n] = 0;
        p += n;

        if ((dir.mode & S_IFMT) != S_IFDIR) return -ENOTDIR;
        uint32_t ino;
        if ((r = ext2_lookup(&dir, name, &ino)) < 0) return r;
        if ((r = ext2_iget(ino, &node)) < 0) return r;

        if ((node.mode & S_IFMT) == S_IFLNK) {
            if (++links > MAX_SYMLINKS) return -ELOOP;
            char target[256], nb[512];
            int tl = ext2_readlink(&node, target, sizeof target - 1);
            if (tl < 0) return tl;
            target[tl] = 0;
            uint32_t rl = slen(p);
            if ((uint32_t)tl + 1 + rl >= sizeof nb) return -ENAMETOOLONG;
            kcopy(nb, target, tl);                                            // new path = target + "/" + rest
            nb[tl] = '/';
            kcopy(nb + tl + 1, p, rl + 1);
            kcopy(buf, nb, tl + 1 + rl + 1);
            p = buf;
            if (target[0] == '/') {                                           // absolute target: restart at the root
                if ((r = ext2_iget(EXT2_ROOT_INO, &dir)) < 0) return r;
            }                                                                 // relative target: continue in `dir`
            continue;
        }
        dir = node;
    }
}