#include "fs/ext2.h"
#include "fs/ext2_priv.h"
#include "ata/ata.h"
#include "fs/bcache.h"
#include "mem/kheap.h"
#include "idt/ktime.h"
#include "userspace/proc.h"
#include "kabi.h"

int (*ext2_in_use_hook)(uint32_t ino);

static uint32_t now(void) { return wall_epoch + ticks / TIMER_HZ; }
static uint16_t rd16(const void *p, uint32_t o) { return *(const uint16_t *)((const uint8_t *)p + o); }
static uint32_t rd32(const void *p, uint32_t o) { return *(const uint32_t *)((const uint8_t *)p + o); }
static void wr16(void *p, uint32_t o, uint16_t v) { *(uint16_t *)((uint8_t *)p + o) = v; }
static void wr32(void *p, uint32_t o, uint32_t v) { *(uint32_t *)((uint8_t *)p + o) = v; }
static uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static void kcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void kzero(void *d, uint32_t n) { uint8_t *a = d; while (n--) *a++ = 0; }
static int  memeq(const void *a, const void *b, uint32_t n) { const uint8_t *x = a, *y = b; while (n--) if (*x++ != *y++) return 0; return 1; }

#define SPB (fs.block_size / 512)
static uint32_t freed;                                       // blocks released by the operation in progress

static uint8_t ftype_of(uint32_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFREG: return 1;  case S_IFDIR: return 2;  case 0020000: return 3;  case 0060000: return 4;
    case 0010000: return 5;  case 0140000: return 6;  case S_IFLNK: return 7;
    }
    return 0;
}

/* ---------- allocation ---------- */

static int alloc_block(uint32_t goal_group, int zero, uint32_t *out)
{
    for (uint32_t k = 0; k < fs.ngroups; k++) {
        uint32_t g = (goal_group + k) % fs.ngroups;
        if (!fs.gfree_blocks[g]) continue;
        uint32_t bmp = rd32(fs.gdt, g * 32);
        uint32_t first = fs.first_data_block + g * fs.blocks_per_group;
        uint32_t nbits = fs.blocks_count - first < fs.blocks_per_group ? fs.blocks_count - first : fs.blocks_per_group;
        for (uint32_t byte = 0; byte * 8 < nbits; byte++) {
            uint8_t v;
            if (blk_read(bmp, byte, &v, 1) < 0) return -EIO;
            if (v == 0xFF) continue;
            for (int bit = 0; bit < 8; bit++) {
                uint32_t n = byte * 8 + bit;
                if (n >= nbits) break;
                if (v & (1u << bit)) continue;
                v |= (uint8_t)(1u << bit);
                if (blk_write(bmp, byte, &v, 1) < 0) return -EIO;
                fs.gfree_blocks[g]--; fs.free_blocks--; fs.dirty_meta = 1;
                if (zero && blk_zero(first + n) < 0) return -EIO;
                *out = first + n;
                return 0;
            }
        }
    }
    return -ENOSPC;
}

static void free_block(uint32_t b)
{
    if (b < fs.first_data_block || b >= fs.blocks_count) return;
    uint32_t rel = b - fs.first_data_block, g = rel / fs.blocks_per_group, n = rel % fs.blocks_per_group;
    uint32_t bmp = rd32(fs.gdt, g * 32);
    uint8_t v;
    if (blk_read(bmp, n / 8, &v, 1) < 0) return;
    if (!(v & (1u << (n % 8)))) return;                              // already free: never double count
    v &= (uint8_t)~(1u << (n % 8));
    blk_write(bmp, n / 8, &v, 1);
    fs.gfree_blocks[g]++; fs.free_blocks++; fs.dirty_meta = 1; freed++;
}

static void inode_loc(uint32_t ino, uint32_t *blk, uint32_t *off)
{
    uint32_t g = (ino - 1) / fs.inodes_per_group, idx = (ino - 1) % fs.inodes_per_group;
    uint32_t byte = idx * fs.inode_size;
    *blk = rd32(fs.gdt, g * 32 + 8) + byte / fs.block_size;
    *off = byte % fs.block_size;
}

static int alloc_inode(uint32_t goal_group, int is_dir, uint32_t *out)
{
    static const uint8_t zeros[256];
    for (uint32_t k = 0; k < fs.ngroups; k++) {
        uint32_t g = (goal_group + k) % fs.ngroups;
        if (!fs.gfree_inodes[g]) continue;
        uint32_t bmp = rd32(fs.gdt, g * 32 + 4);
        for (uint32_t byte = 0; byte * 8 < fs.inodes_per_group; byte++) {
            uint8_t v;
            if (blk_read(bmp, byte, &v, 1) < 0) return -EIO;
            if (v == 0xFF) continue;
            for (int bit = 0; bit < 8; bit++) {
                uint32_t n = byte * 8 + bit;
                if (n >= fs.inodes_per_group) break;
                if (v & (1u << bit)) continue;
                uint32_t ino = g * fs.inodes_per_group + n + 1;
                if (ino < fs.first_ino) continue;
                v |= (uint8_t)(1u << bit);
                if (blk_write(bmp, byte, &v, 1) < 0) return -EIO;
                fs.gfree_inodes[g]--; fs.free_inodes--; fs.dirty_meta = 1;
                if (is_dir) fs.gused_dirs[g]++;

                uint32_t blk, off;                                   // wipe the on-disk inode: no stale fields survive
                inode_loc(ino, &blk, &off);
                for (uint32_t o = 0; o < fs.inode_size; o += 256) {
                    uint32_t c = fs.inode_size - o < 256 ? fs.inode_size - o : 256;
                    blk_write(blk, off + o, zeros, c);
                }
                *out = ino;
                return 0;
            }
        }
    }
    return -ENOSPC;
}

static void free_inode_bit(uint32_t ino, int was_dir)
{
    uint32_t g = (ino - 1) / fs.inodes_per_group, n = (ino - 1) % fs.inodes_per_group;
    uint32_t bmp = rd32(fs.gdt, g * 32 + 4);
    uint8_t v;
    if (blk_read(bmp, n / 8, &v, 1) < 0) return;
    if (!(v & (1u << (n % 8)))) return;
    v &= (uint8_t)~(1u << (n % 8));
    blk_write(bmp, n / 8, &v, 1);
    fs.gfree_inodes[g]++; fs.free_inodes++; fs.dirty_meta = 1;
    if (was_dir && fs.gused_dirs[g]) fs.gused_dirs[g]--;
}

int ext2_write_inode(const struct ext2_inode *ei)                   // read-modify-write: fields we don't track are preserved
{
    uint32_t blk, off;
    uint8_t raw[128];
    inode_loc(ei->ino, &blk, &off);
    if (blk_read(blk, off, raw, 128) < 0) return -EIO;
    wr16(raw, 0, ei->mode);  wr16(raw, 2, ei->uid);  wr32(raw, 4, ei->size);
    wr32(raw, 8, ei->atime); wr32(raw, 12, ei->ctime); wr32(raw, 16, ei->mtime); wr32(raw, 20, ei->dtime);
    wr16(raw, 24, ei->gid);  wr16(raw, 26, ei->links); wr32(raw, 28, ei->blocks);
    for (int i = 0; i < 15; i++) wr32(raw, 40 + 4 * i, ei->block[i]);
    return blk_write(blk, off, raw, 128) < 0 ? -EIO : 0;
}

/* ---------- block mapping with allocation ---------- */

static int ind_get(uint32_t blk, uint32_t idx, uint32_t *out)
{
    uint32_t v;
    if (blk_read(blk, idx * 4, &v, 4) < 0) return -EIO;
    *out = v;
    return 0;
}
static int ind_set(uint32_t blk, uint32_t idx, uint32_t v) { return blk_write(blk, idx * 4, &v, 4) < 0 ? -EIO : 0; }

static int bmap_alloc(struct ext2_inode *in, uint32_t lb, int full_overwrite, uint32_t *out)
{
    uint32_t P = fs.block_size / 4, spb = SPB, b;
    uint32_t goal = (in->ino - 1) / fs.inodes_per_group;
    int r;

    if (lb < 12) {
        if (!in->block[lb]) {
            if ((r = alloc_block(goal, !full_overwrite, &b)) < 0) return r;
            in->block[lb] = b; in->blocks += spb;
        }
        *out = in->block[lb];
        return 0;
    }
    lb -= 12;
    int top, levels;
    uint32_t idx[3];
    if (lb < P)                 { top = 12; levels = 1; idx[0] = lb; }
    else if ((lb -= P) < P * P) { top = 13; levels = 2; idx[0] = lb / P; idx[1] = lb % P; }
    else {
        lb -= P * P;
        if (lb / P / P >= P) return -EFBIG;
        top = 14; levels = 3; idx[0] = lb / (P * P); idx[1] = (lb / P) % P; idx[2] = lb % P;
    }
    if (!in->block[top]) {
        if ((r = alloc_block(goal, 1, &b)) < 0) return r;
        in->block[top] = b; in->blocks += spb;
    }
    uint32_t blk = in->block[top];
    for (int l = 0; l < levels; l++) {
        uint32_t next;
        if ((r = ind_get(blk, idx[l], &next)) < 0) return r;
        if (!next) {
            int last = (l == levels - 1);                            // indirect blocks must start zeroed; data blocks only if partially written
            if ((r = alloc_block(goal, last ? !full_overwrite : 1, &b)) < 0) return r;
            if ((r = ind_set(blk, idx[l], b)) < 0) return r;
            in->blocks += spb;
            next = b;
        }
        blk = next;
    }
    *out = blk;
    return 0;
}

/* ---------- file data ---------- */

int ext2_write(struct ext2_inode *in, uint32_t off, const void *vbuf, uint32_t n)
{
    const uint8_t *buf = vbuf;
    if (!fs.writable) return -EROFS;
    if (n == 0) return 0;
    if (off + n < off || off + n > 0x7FFFFFFFu) return -EFBIG;

    uint32_t bs = fs.block_size, done = 0;
    int rc = 0;
    while (done < n) {
        uint32_t pos = off + done, boff = pos % bs, chunk = bs - boff, pb;
        if (chunk > n - done) chunk = n - done;
        if ((rc = bmap_alloc(in, pos / bs, chunk == bs, &pb)) < 0) break;
        if (blk_write(pb, boff, buf + done, chunk) < 0) { rc = -EIO; break; }
        done += chunk;
    }
    if (done) {
        if (off + done > in->size) in->size = off + done;
        in->mtime = in->ctime = now();
        ext2_write_inode(in);
    }
    return done ? (int)done : rc;
}

static int free_tree(uint32_t blk, int level, uint32_t base, uint32_t first_lb)
{
    uint32_t P = fs.block_size / 4, span = 1;
    for (int l = 1; l < level; l++) span *= P;
    int any_left = 0;
    for (uint32_t i = 0; i < P; i++) {
        uint32_t e;
        if (ind_get(blk, i, &e) < 0) return 0;
        if (!e) continue;
        uint32_t ebase = base + i * span;
        if (level == 1) {
            if (ebase >= first_lb) { free_block(e); ind_set(blk, i, 0); } else any_left = 1;
        } else if (ebase + span <= first_lb) {
            any_left = 1;                                            // this whole subtree stays
        } else if (free_tree(e, level - 1, ebase, first_lb)) {
            free_block(e); ind_set(blk, i, 0);
        } else {
            any_left = 1;
        }
    }
    return !any_left;                                                // 1 = this indirect block is now empty
}

int ext2_truncate(struct ext2_inode *in, uint32_t size)
{
    if (!fs.writable) return -EROFS;
    uint32_t bs = fs.block_size;
    if (size < in->size) {
        uint32_t first = (size + bs - 1) / bs, P = bs / 4;
        freed = 0;
        for (uint32_t i = first; i < 12; i++) if (in->block[i]) { free_block(in->block[i]); in->block[i] = 0; }
        static const int slot[3] = { 12, 13, 14 };
        uint32_t base[3] = { 12, 12 + P, 12 + P + P * P };
        for (int k = 0; k < 3; k++)
            if (in->block[slot[k]] && free_tree(in->block[slot[k]], k + 1, base[k], first)) {
                free_block(in->block[slot[k]]);
                in->block[slot[k]] = 0;
            }
        in->blocks -= freed * SPB;
        if (size % bs) {                                             // zero the tail of the new last block: the "beyond EOF is zero" invariant
            uint32_t pb = ext2_bmap(in, size / bs);
            uint8_t *z = pb ? kzalloc(bs) : 0;
            if (z) { blk_write(pb, size % bs, z, bs - size % bs); kfree(z); }
        }
    }
    in->size = size;
    in->mtime = in->ctime = now();
    return ext2_write_inode(in);
}

int ext2_destroy_inode(uint32_t ino)                                 // final deletion: release the data and the inode itself
{
    struct ext2_inode ei;
    int r = ext2_iget(ino, &ei);
    if (r < 0) return r;
    uint32_t type = ei.mode & S_IFMT;
    int fast_link = (type == S_IFLNK && ei.size < 60 && ei.blocks == 0);   // its i_block[] holds text, not block numbers
    if (!fast_link && (type == S_IFREG || type == S_IFDIR || type == S_IFLNK)) ext2_truncate(&ei, 0);
    for (int i = 0; i < 15; i++) ei.block[i] = 0;
    ei.links = 0; ei.size = 0; ei.dtime = now();
    ext2_write_inode(&ei);
    free_inode_bit(ino, type == S_IFDIR);
    return 0;
}

static void drop_inode(uint32_t ino)                                 // links hit 0: free now, unless a process still has it open
{
    if (ext2_in_use_hook && ext2_in_use_hook(ino)) return;           // the last close deletes it
    ext2_destroy_inode(ino);
}

/* ---------- directories ---------- */

struct dpos { uint32_t pb, off, prev, ino; };

static int dir_find(const struct ext2_inode *dir, const char *name, struct dpos *out, uint8_t *b)
{
    uint32_t bs = fs.block_size, nl = slen(name);
    for (uint32_t lb = 0; lb * bs < dir->size; lb++) {
        uint32_t pb = ext2_bmap(dir, lb);
        if (!pb) continue;
        if (blk_read(pb, 0, b, bs) < 0) return -EIO;
        uint32_t off = 0, prev = 0xFFFFFFFFu;
        while (off + 8 <= bs) {
            uint32_t ino = rd32(b, off);
            uint16_t rec = rd16(b, off + 4);
            if (rec < 8 || (rec & 3) || off + rec > bs) return -EIO;
            if (ino && b[off + 6] == nl && memeq(b + off + 8, name, nl)) {
                out->pb = pb; out->off = off; out->prev = prev; out->ino = ino;
                return 0;                                            // `b` still holds this block
            }
            prev = off;
            off += rec;
        }
    }
    return -ENOENT;
}

static int dir_remove(struct ext2_inode *dir, const char *name)
{
    uint8_t *b = kmalloc(fs.block_size);
    if (!b) return -ENOMEM;
    struct dpos p;
    int r = dir_find(dir, name, &p, b);
    if (r == 0) {
        if (p.prev != 0xFFFFFFFFu) wr16(b, p.prev + 4, rd16(b, p.prev + 4) + rd16(b, p.off + 4));   // swallow it into the previous entry
        else                       wr32(b, p.off, 0);                                               // first in its block: mark unused
        r = blk_write(p.pb, 0, b, fs.block_size) < 0 ? -EIO : 0;
        dir->mtime = dir->ctime = now();
        ext2_write_inode(dir);
    }
    kfree(b);
    return r;
}

static int dir_add(struct ext2_inode *dir, const char *name, uint32_t ino, uint8_t ftype)
{
    uint32_t bs = fs.block_size, nl = slen(name);
    if (nl == 0 || nl > 255) return -ENAMETOOLONG;
    uint32_t need = (8 + nl + 3) & ~3u;
    uint8_t *b = kmalloc(bs);
    if (!b) return -ENOMEM;
    int r = -ENOSPC;

    for (uint32_t lb = 0; lb * bs < dir->size; lb++) {
        uint32_t pb = ext2_bmap(dir, lb);
        if (!pb) continue;
        if (blk_read(pb, 0, b, bs) < 0) { kfree(b); return -EIO; }
        uint32_t off = 0;
        while (off + 8 <= bs) {
            uint32_t e_ino = rd32(b, off);
            uint16_t rec = rd16(b, off + 4);
            if (rec < 8 || (rec & 3) || off + rec > bs) { kfree(b); return -EIO; }
            uint32_t used = e_ino ? ((8 + b[off + 6] + 3) & ~3u) : 0;
            if (rec - used >= need) {                                // room here: split off the slack
                uint32_t at = off + used;
                if (used) wr16(b, off + 4, used);
                wr32(b, at, ino); wr16(b, at + 4, rec - used); b[at + 6] = nl; b[at + 7] = ftype;
                kcopy(b + at + 8, name, nl);
                r = blk_write(pb, 0, b, bs) < 0 ? -EIO : 0;
                goto done;
            }
            off += rec;
        }
    }
    {                                                                // no room anywhere: grow the directory by one block
        uint32_t pb;
        if ((r = bmap_alloc(dir, dir->size / bs, 1, &pb)) < 0) goto done;
        kzero(b, bs);
        wr32(b, 0, ino); wr16(b, 4, bs); b[6] = nl; b[7] = ftype;
        kcopy(b + 8, name, nl);
        r = blk_write(pb, 0, b, bs) < 0 ? -EIO : 0;
        if (r == 0) dir->size += bs;
    }
done:
    if (r == 0) { dir->mtime = dir->ctime = now(); ext2_write_inode(dir); }
    kfree(b);
    return r;
}

static int dir_is_empty(const struct ext2_inode *dir)
{
    uint32_t pos = 0, ino;
    uint8_t type;
    char name[256];
    while (ext2_readdir_next(dir, &pos, &ino, name, &type) > 0)
        if (!(name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0)))) return 0;
    return 1;
}

/* ---------- namespace operations ---------- */

int ext2_create(struct ext2_inode *dir, const char *name, uint32_t mode, struct ext2_inode *out)
{
    if (!fs.writable) return -EROFS;
    uint32_t ino, x;
    if (ext2_lookup(dir, name, &x) == 0) return -EEXIST;
    int r = alloc_inode((dir->ino - 1) / fs.inodes_per_group, 0, &ino);
    if (r < 0) return r;

    struct ext2_inode t;
    kzero(&t, sizeof t);
    t.ino = ino; t.mode = mode; t.links = 1; t.atime = t.ctime = t.mtime = now();
    r = ext2_write_inode(&t);
    if (r == 0) r = dir_add(dir, name, ino, ftype_of(mode));
    if (r < 0) { free_inode_bit(ino, 0); return r; }
    *out = t;
    return 0;
}

int ext2_mkdir(struct ext2_inode *dir, const char *name, uint32_t mode)
{
    if (!fs.writable) return -EROFS;
    uint32_t ino, blk, x;
    if (ext2_lookup(dir, name, &x) == 0) return -EEXIST;
    int r = alloc_inode((dir->ino - 1) / fs.inodes_per_group, 1, &ino);
    if (r < 0) return r;
    if ((r = alloc_block((ino - 1) / fs.inodes_per_group, 0, &blk)) < 0) { free_inode_bit(ino, 1); return r; }

    uint8_t *b = kzalloc(fs.block_size);
    if (!b) { free_block(blk); free_inode_bit(ino, 1); return -ENOMEM; }
    wr32(b, 0, ino);      wr16(b, 4, 12);                  b[6] = 1; b[7] = 2; b[8] = '.';
    wr32(b, 12, dir->ino); wr16(b, 16, fs.block_size - 12); b[18] = 2; b[19] = 2; b[20] = '.'; b[21] = '.';
    r = blk_write(blk, 0, b, fs.block_size) < 0 ? -EIO : 0;
    kfree(b);

    struct ext2_inode d;
    kzero(&d, sizeof d);
    d.ino = ino; d.mode = S_IFDIR | (mode & 07777); d.links = 2; d.size = fs.block_size; d.blocks = SPB;
    d.block[0] = blk; d.atime = d.ctime = d.mtime = now();
    if (r == 0) r = ext2_write_inode(&d);
    if (r == 0) r = dir_add(dir, name, ino, 2);
    if (r < 0) { free_block(blk); free_inode_bit(ino, 1); return r; }
    dir->links++;                                                    // the new ".." points at us
    return ext2_write_inode(dir);
}

int ext2_unlink(struct ext2_inode *dir, const char *name)
{
    if (!fs.writable) return -EROFS;
    uint32_t ino;
    struct ext2_inode t;
    int r;
    if ((r = ext2_lookup(dir, name, &ino)) < 0) return r;
    if ((r = ext2_iget(ino, &t)) < 0) return r;
    if ((t.mode & S_IFMT) == S_IFDIR) return -EISDIR;
    if ((r = dir_remove(dir, name)) < 0) return r;
    if (t.links) t.links--;
    t.ctime = now();
    ext2_write_inode(&t);
    if (t.links == 0) drop_inode(ino);
    return 0;
}

int ext2_rmdir(struct ext2_inode *dir, const char *name)
{
    if (!fs.writable) return -EROFS;
    if (name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0))) return -EINVAL;
    uint32_t ino;
    struct ext2_inode t;
    int r;
    if ((r = ext2_lookup(dir, name, &ino)) < 0) return r;
    if ((r = ext2_iget(ino, &t)) < 0) return r;
    if ((t.mode & S_IFMT) != S_IFDIR) return -ENOTDIR;
    if (!dir_is_empty(&t)) return -ENOTEMPTY;
    if ((r = dir_remove(dir, name)) < 0) return r;
    ext2_destroy_inode(ino);
    if (dir->links > 1) dir->links--;
    dir->ctime = now();
    return ext2_write_inode(dir);
}

int ext2_link(struct ext2_inode *dir, const char *name, struct ext2_inode *target)
{
    if (!fs.writable) return -EROFS;
    uint32_t x;
    if ((target->mode & S_IFMT) == S_IFDIR) return -EPERM;
    if (ext2_lookup(dir, name, &x) == 0) return -EEXIST;
    if (target->links >= 65000) return -EMLINK;
    int r = dir_add(dir, name, target->ino, ftype_of(target->mode));
    if (r < 0) return r;
    target->links++;
    target->ctime = now();
    return ext2_write_inode(target);
}

int ext2_symlink(struct ext2_inode *dir, const char *name, const char *target)
{
    uint32_t tl = slen(target);
    if (tl == 0) return -ENOENT;
    if (tl > fs.block_size) return -ENAMETOOLONG;
    struct ext2_inode ln;
    int r = ext2_create(dir, name, S_IFLNK | 0777, &ln);
    if (r < 0) return r;
    if (tl < 60) {                                                   // fast symlink: the text lives in i_block[]
        kcopy(ln.block, target, tl);
        ln.size = tl;
        r = ext2_write_inode(&ln);
    } else {
        r = ext2_write(&ln, 0, target, tl) == (int)tl ? 0 : -EIO;
    }
    if (r < 0) { ext2_unlink(dir, name); return r; }
    return 0;
}

static int set_dotdot(struct ext2_inode *d, uint32_t parent)
{
    uint8_t *b = kmalloc(fs.block_size);
    if (!b) return -ENOMEM;
    struct dpos p;
    int r = dir_find(d, "..", &p, b);
    if (r == 0) { wr32(b, p.off, parent); r = blk_write(p.pb, 0, b, fs.block_size) < 0 ? -EIO : 0; }
    kfree(b);
    return r;
}

int ext2_rename(struct ext2_inode *odir, const char *oname, struct ext2_inode *ndir, const char *nname)
{
    if (!fs.writable) return -EROFS;
    if (odir->ino == ndir->ino) ndir = odir;                         // one in-memory copy, or the two updates would overwrite each other
    uint32_t ino, tino;
    struct ext2_inode src, dst;
    int r;
    if ((r = ext2_lookup(odir, oname, &ino)) < 0) return r;
    if ((r = ext2_iget(ino, &src)) < 0) return r;
    int is_dir = (src.mode & S_IFMT) == S_IFDIR;

    if (ext2_lookup(ndir, nname, &tino) == 0) {                      // replacing an existing target
        if (tino == ino) return 0;                                   // same inode (two hard links): nothing to do
        if ((r = ext2_iget(tino, &dst)) < 0) return r;
        int dst_dir = (dst.mode & S_IFMT) == S_IFDIR;
        if (is_dir && !dst_dir) return -ENOTDIR;
        if (!is_dir && dst_dir) return -EISDIR;
        r = dst_dir ? ext2_rmdir(ndir, nname) : ext2_unlink(ndir, nname);
        if (r < 0) return r;
    }
    if (is_dir && odir != ndir) {                                    // refuse to move a directory into its own subtree
        uint32_t cur = ndir->ino;
        for (int guard = 0; guard < 64 && cur != EXT2_ROOT_INO; guard++) {
            if (cur == ino) return -EINVAL;
            struct ext2_inode c;
            uint32_t up;
            if (ext2_iget(cur, &c) < 0 || ext2_lookup(&c, "..", &up) < 0) break;
            cur = up;
        }
    }
    if ((r = dir_add(ndir, nname, ino, ftype_of(src.mode))) < 0) return r;
    if ((r = dir_remove(odir, oname)) < 0) return r;
    if (is_dir && odir != ndir) {                                    // the moved directory's ".." and both parents' link counts
        set_dotdot(&src, ndir->ino);
        if (odir->links > 1) odir->links--;
        ndir->links++;
        ext2_write_inode(odir);
        ext2_write_inode(ndir);
    }
    src.ctime = now();
    return ext2_write_inode(&src);
}

int ext2_setattr(struct ext2_inode *in, uint32_t valid, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t at, uint32_t mt)
{
    if (!fs.writable) return -EROFS;
    if (valid & ATTR_MODE)  in->mode = (uint16_t)((in->mode & S_IFMT) | (mode & 07777));
    if (valid & ATTR_UID)   in->uid = (uint16_t)uid;                 // 16-bit ids for now
    if (valid & ATTR_GID)   in->gid = (uint16_t)gid;
    if (valid & ATTR_ATIME) in->atime = at;
    if (valid & ATTR_MTIME) in->mtime = mt;
    in->ctime = now();
    return ext2_write_inode(in);
}

int ext2_sync(void)                                                  // write the superblock counters and group descriptors, flush the disk
{
    if (!fs.mounted || !fs.writable) return 0;
    uint32_t bs = fs.block_size, sbb = 1024 / bs, sbo = 1024 % bs;   // the superblock is at byte 1024
    uint32_t v;
    v = fs.free_blocks; blk_write(sbb, sbo + 12, &v, 4);
    v = fs.free_inodes; blk_write(sbb, sbo + 16, &v, 4);
    v = now();          blk_write(sbb, sbo + 48, &v, 4);             // s_wtime
    for (uint32_t g = 0; g < fs.ngroups; g++) {
        wr16(fs.gdt, g * 32 + 12, fs.gfree_blocks[g]);
        wr16(fs.gdt, g * 32 + 14, fs.gfree_inodes[g]);
        wr16(fs.gdt, g * 32 + 16, fs.gused_dirs[g]);
    }
    uint32_t gdt_bytes = fs.ngroups * 32, gdt_block = fs.first_data_block + 1;
    for (uint32_t off = 0; off < gdt_bytes; off += bs) {
        uint32_t chunk = gdt_bytes - off < bs ? gdt_bytes - off : bs;
        blk_write(gdt_block + off / bs, 0, fs.gdt + off, chunk);
    }
    fs.dirty_meta = 0;
    return ata_flush();
}