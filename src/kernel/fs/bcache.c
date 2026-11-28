// bcache.c
#include "fs/bcache.h"
#include "ata/ata.h"
#include "mem/kheap.h"

#define SLOTS 128

static struct { uint32_t block; int valid; uint8_t *data; } slot[SLOTS];
static uint32_t bsize, spb, victim;

static void copy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

void bcache_init(uint32_t block_size)
{
    for (int i = 0; i < SLOTS; i++) { if (slot[i].data) kfree(slot[i].data); slot[i].data = 0; slot[i].valid = 0; }
    bsize = block_size;
    spb = block_size / 512;
    victim = 0;
    for (int i = 0; i < SLOTS; i++)
        if (!(slot[i].data = kmalloc(bsize))) break;                // all cache memory up front: keeps the heap leak check meaningful
}

static int find_slot(uint32_t block, int read_it)
{
    for (int i = 0; i < SLOTS; i++)
        if (slot[i].valid && slot[i].block == block) return i;

    int v = victim;                                                 // FIFO eviction (everything is already on disk)
    victim = (victim + 1) % SLOTS;
    if (!slot[v].data && !(slot[v].data = kmalloc(bsize))) return -1;
    slot[v].valid = 0;
    if (read_it && ata_read(block * spb, spb, slot[v].data) < 0) return -1;
    slot[v].block = block;
    slot[v].valid = 1;
    return v;
}

int blk_read(uint32_t block, uint32_t off, void *dst, uint32_t len)
{
    if (off + len > bsize) return -1;
    int s = find_slot(block, 1);
    if (s < 0) return -1;
    copy(dst, slot[s].data + off, len);
    return 0;
}

int blk_write(uint32_t block, uint32_t off, const void *src, uint32_t len)
{
    if (off + len > bsize) return -1;
    int s = find_slot(block, len != bsize);                         // a whole-block write doesn't need the old contents
    if (s < 0) return -1;
    copy(slot[s].data + off, src, len);
    return ata_write(block * spb, spb, slot[s].data) < 0 ? -1 : 0;
}

int blk_zero(uint32_t block)
{
    int s = find_slot(block, 0);
    if (s < 0) return -1;
    for (uint32_t i = 0; i < bsize; i++) slot[s].data[i] = 0;
    return ata_write(block * spb, spb, slot[s].data) < 0 ? -1 : 0;
}