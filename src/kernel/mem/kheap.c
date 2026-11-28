#include "mem/kheap.h"
#include "mem/vmm.h"
#include "term/term.h"                 // adjust include paths to your tree

#define MAGIC_USED     0xA110CA7Eu
#define MAGIC_FREE     0xF4EE0B10u
#define ALIGN          16u
#define MIN_GROW_PAGES 16                 // grow in 64 KiB steps at least

struct block {
    uint32_t magic;
    uint32_t size;                        // payload bytes
    struct block *prev, *next;            // address order; blocks tile the heap with no gaps
};
#define HDR ((uint32_t)sizeof(struct block))   // 16, so payloads stay 16-byte aligned

static struct block *head, *tail;
static uint32_t heap_end = KHEAP_START;

static void heap_panic(const char *msg, void *p)
{
    print("\n*** KERNEL HEAP: %s (ptr=%X) ***\n", msg, (uint32_t)p);
    for (;;) asm volatile("cli; hlt");
}

static void merge_with_next(struct block *b)
{
    struct block *n = b->next;
    b->size += HDR + n->size;
    b->next = n->next;
    if (n->next) n->next->prev = b; else tail = b;
    n->magic = 0;
}

static int heap_grow(uint32_t need)
{
    uint32_t pages = (need + HDR + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages < MIN_GROW_PAGES) pages = MIN_GROW_PAGES;
    if (pages * PAGE_SIZE > KHEAP_END - heap_end) return -1;
    if (vmm_alloc_pages(vmm_kernel_pd(), heap_end, pages, PG_RW) < 0) return -1;

    struct block *b = (struct block *)heap_end;
    b->magic = MAGIC_FREE;
    b->size  = pages * PAGE_SIZE - HDR;
    b->prev  = tail;
    b->next  = 0;
    if (tail) tail->next = b; else head = b;
    tail = b;
    heap_end += pages * PAGE_SIZE;

    if (b->prev && b->prev->magic == MAGIC_FREE) merge_with_next(b->prev);
    return 0;
}

void kheap_init(void) { heap_grow(0); }

void *kmalloc(size_t size)
{
    if (size == 0 || size > KHEAP_END - KHEAP_START - HDR) return 0;
    size = (size + ALIGN - 1) & ~(ALIGN - 1);

    for (int attempt = 0; attempt < 2; attempt++) {
        for (struct block *b = head; b; b = b->next) {
            if (b->magic != MAGIC_USED && b->magic != MAGIC_FREE) heap_panic("corrupted block header", b);
            if (b->magic != MAGIC_FREE || b->size < size) continue;

            if (b->size >= size + HDR + ALIGN) {               // split off the remainder
                struct block *n = (struct block *)((uint8_t *)b + HDR + size);
                n->magic = MAGIC_FREE;
                n->size  = b->size - size - HDR;
                n->prev  = b;
                n->next  = b->next;
                if (b->next) b->next->prev = n; else tail = n;
                b->next = n;
                b->size = size;
            }
            b->magic = MAGIC_USED;
            return (uint8_t *)b + HDR;
        }
        if (heap_grow(size) < 0) return 0;                      // out of address space or frames
    }
    return 0;
}

void *kzalloc(size_t size)
{
    uint8_t *p = kmalloc(size);
    if (p) for (size_t i = 0; i < size; i++) p[i] = 0;
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    if ((uint32_t)p < KHEAP_START + HDR || (uint32_t)p >= heap_end || ((uint32_t)p & 15))
        heap_panic("kfree of a pointer outside the heap", p);

    struct block *b = (struct block *)((uint8_t *)p - HDR);
    if (b->magic == MAGIC_FREE) heap_panic("double free", p);
    if (b->magic != MAGIC_USED) heap_panic("corrupted block header", p);

    b->magic = MAGIC_FREE;
    if (b->next && b->next->magic == MAGIC_FREE) merge_with_next(b);
    if (b->prev && b->prev->magic == MAGIC_FREE) merge_with_next(b->prev);
}

void *krealloc(void *p, size_t size)
{
    if (!p) return kmalloc(size);
    if (size == 0) { kfree(p); return 0; }
    struct block *b = (struct block *)((uint8_t *)p - HDR);
    if (b->size >= size) return p;                              // (never shrinks in place)
    uint8_t *n = kmalloc(size);
    if (!n) return 0;
    for (uint32_t i = 0; i < b->size; i++) n[i] = ((uint8_t *)p)[i];
    kfree(p);
    return n;
}

void kheap_stats(uint32_t *used, uint32_t *free_bytes, uint32_t *blocks)
{
    uint32_t u = 0, f = 0, n = 0;
    for (struct block *b = head; b; b = b->next) {
        if (b->magic == MAGIC_USED) u += b->size; else f += b->size;
        n++;
    }
    *used = u; *free_bytes = f; *blocks = n;
}

static uint32_t seed = 12345;
static uint32_t rnd(void) { seed = seed * 1103515245 + 12345; return (seed >> 16) & 0x7FFF; }

void kheap_selftest(void)
{
    uint32_t u0, f0, n0, u1, f1, n1;
    kheap_stats(&u0, &f0, &n0);

    uint8_t *a = kmalloc(100), *b = kmalloc(5000), *c = kmalloc(1);
    print("a=%X b=%X c=%X aligned=%u\n", (uint32_t)a, (uint32_t)b, (uint32_t)c,
          !(((uint32_t)a | (uint32_t)b | (uint32_t)c) & 15));
    for (int i = 0; i < 100; i++) a[i] = i;
    for (int i = 0; i < 5000; i++) b[i] = i * 3;
    int ok = 1;
    for (int i = 0; i < 100; i++) if (a[i] != (uint8_t)i) ok = 0;
    for (int i = 0; i < 5000; i++) if (b[i] != (uint8_t)(i * 3)) ok = 0;
    print("patterns intact: %u\n", ok);

    kfree(b);
    uint8_t *d = kmalloc(4000);
    print("freed block reused: %u\n", d == b);
    kfree(a); kfree(c); kfree(d);

    // fragmentation stress: 20 rounds of 256 random-size blocks, freed evens-then-odds
    void *p[256]; uint32_t sz[256]; ok = 1;
    for (int round = 0; round < 20; round++) {
        for (int i = 0; i < 256; i++) {
            sz[i] = 1 + rnd() % 3000;
            uint8_t *m = kmalloc(sz[i]);
            p[i] = m;
            m[0] = i; m[sz[i] - 1] = ~i;
        }
        for (int i = 0; i < 256; i++) {
            uint8_t *m = p[i];
            if (m[0] != (uint8_t)i || m[sz[i] - 1] != (uint8_t)~i) ok = 0;
        }
        for (int i = 0; i < 256; i += 2) kfree(p[i]);
        for (int i = 1; i < 256; i += 2) kfree(p[i]);
    }
    print("stress intact: %u\n", ok);

    void *big = kmalloc(1 << 20);                                // forces growth
    kfree(big);

    kheap_stats(&u1, &f1, &n1);
    print("heap: used %u -> %u, blocks %u -> %u (expect equal used, 1 block)\n", u0, u1, n0, n1);
}