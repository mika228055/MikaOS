#include "mem/pmm.h"
#include "mem/vmm.h"

#define PMM_LIMIT  ((uint32_t)DIRECT_MAP_MB << 20)        // only this much is direct-mapped
#define ALIGN_UP(x)   (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define ALIGN_DOWN(x) ((x) & ~(PAGE_SIZE - 1))

static uint8_t *bitmap;          // virtual pointer; 1 bit per frame: 1 = used, 0 = free
static uint32_t total_frames;
static uint32_t free_count;
static uint32_t search_hint;

#define PMM_TOP     0xFFFFF000ull                                 // the top of the 32-bit physical space
#define LOW_FRAMES  (((uint32_t)DIRECT_MAP_MB << 20) / PAGE_SIZE)

static uint32_t low_hint, high_hint = LOW_FRAMES;

static inline int  frame_used(uint32_t f) { return bitmap[f >> 3] &  (1 << (f & 7)); }
static inline void frame_set (uint32_t f) { bitmap[f >> 3] |=  (1 << (f & 7)); }
static inline void frame_clr (uint32_t f) { bitmap[f >> 3] &= ~(1 << (f & 7)); }

uint32_t pmm_total_frames(void) {
    return total_frames;
}

// All addresses passed to mark_used/mark_free are PHYSICAL.
static void mark_used(uint32_t start, uint32_t end)   // [start, end)
{
    for (uint32_t a = ALIGN_DOWN(start); a < end; a += PAGE_SIZE) {
        uint32_t f = a / PAGE_SIZE;
        if (f < total_frames && !frame_used(f)) { frame_set(f); free_count--; }
        if (a + PAGE_SIZE < a) break;
    }
}

static void mark_free(uint32_t start, uint32_t end)
{
    for (uint32_t a = ALIGN_UP(start); a + PAGE_SIZE <= end; a += PAGE_SIZE) {
        uint32_t f = a / PAGE_SIZE;
        if (f < total_frames && frame_used(f)) { frame_clr(f); free_count++; }
    }
}

// mmap entries are at physical mmap_addr, so we read them through the direct map.
#define FOR_EACH_MMAP(mbi, e) \
    for (multiboot_mmap_entry_t *e = P2V((mbi)->mmap_addr); \
         (uint32_t)e < (uint32_t)P2V((mbi)->mmap_addr) + (mbi)->mmap_length; \
         e = (multiboot_mmap_entry_t *)((uint32_t)e + e->size + 4))

// mbi is a VIRTUAL pointer (boot.s adds KERNEL_VMA). kernel_start/end are PHYSICAL.
void pmm_init(multiboot_info_t *mbi, uint32_t kernel_start, uint32_t kernel_end)
{
    if (!(mbi->flags & MBI_FLAG_MMAP)) for (;;) asm("hlt");

    // Pass 1: highest usable address, clamped to what the direct map covers
    uint64_t top = 0;
    FOR_EACH_MMAP(mbi, e) {
        if (e->type != MULTIBOOT_MEMORY_AVAILABLE) continue;
        uint64_t end = e->addr + e->len;
        if (end > PMM_LIMIT) end = PMM_LIMIT;
        if (end > top) top = end;
    }
    total_frames = (uint32_t)(top / PAGE_SIZE);

    // Physical addresses of everything GRUB handed us
    uint32_t mbi_phys = V2P(mbi);
    uint32_t mbi_end  = mbi_phys + sizeof *mbi;
    multiboot_module_t *mods = P2V(mbi->mods_addr);       // dereferenced -> virtual

    // Pick a spot for the bitmap that is past all of it (physical)
    uint32_t safe_end = kernel_end;
    if (mbi_end > safe_end) safe_end = mbi_end;
    if (mbi->mmap_addr + mbi->mmap_length > safe_end) safe_end = mbi->mmap_addr + mbi->mmap_length;
    if (mbi->flags & MBI_FLAG_MODS) {
        uint32_t mods_end = mbi->mods_addr + mbi->mods_count * sizeof *mods;
        if (mods_end > safe_end) safe_end = mods_end;
        for (uint32_t i = 0; i < mbi->mods_count; i++)
            if (mods[i].mod_end > safe_end) safe_end = mods[i].mod_end;
    }

    uint32_t bitmap_start = ALIGN_UP(safe_end);           // physical
    uint32_t bitmap_bytes = (total_frames + 7) / 8;
    bitmap = P2V(bitmap_start);                           // accessed via direct map

    // Everything used, then free what GRUB reports as available
    for (uint32_t i = 0; i < bitmap_bytes; i++) bitmap[i] = 0xFF;
    free_count = 0;

    FOR_EACH_MMAP(mbi, e) {
        if (e->type != MULTIBOOT_MEMORY_AVAILABLE) continue;
        uint64_t s = e->addr, en = e->addr + e->len;
        if (s >= PMM_LIMIT) continue;
        if (en > PMM_LIMIT) en = PMM_LIMIT;
        mark_free((uint32_t)s, (uint32_t)en);
    }

    // Re-reserve things that live inside "available" regions (all physical)
    mark_used(0, 0x100000);                                       // first 1 MiB
    mark_used(kernel_start, kernel_end);                          // kernel image (includes boot_pd)
    mark_used(mbi_phys, mbi_end);                                 // multiboot info   (was (uint32_t)mbi)
    mark_used(mbi->mmap_addr, mbi->mmap_addr + mbi->mmap_length); // memory map
    if (mbi->flags & MBI_FLAG_MODS) {
        mark_used(mbi->mods_addr, mbi->mods_addr + mbi->mods_count * sizeof *mods);
        for (uint32_t i = 0; i < mbi->mods_count; i++)
            mark_used(mods[i].mod_start, mods[i].mod_end);
    }
    mark_used(bitmap_start, bitmap_start + bitmap_bytes);         // the bitmap itself

    if ((mbi->flags & MBI_FLAG_FB) && mbi->framebuffer_addr < PMM_LIMIT) {
        uint32_t fb = (uint32_t)mbi->framebuffer_addr;
        mark_used(fb, fb + mbi->framebuffer_pitch * mbi->framebuffer_height);
    }
    // TODO: reserve the cmdline string too if you use it

    search_hint = 0;
}

uint32_t pmm_alloc_contiguous(uint32_t nframes)
{
    uint32_t run = 0;
    for (uint32_t f = 0; f < total_frames; f++) {
        if (frame_used(f)) { run = 0; continue; }
        if (++run == nframes) {
            uint32_t start = f + 1 - nframes;
            for (uint32_t i = start; i <= f; i++) { frame_set(i); free_count--; }
            return start * PAGE_SIZE;
        }
    }
    return 0;
}

static uint32_t alloc_range(uint32_t lo, uint32_t hi, uint32_t *hint)
{
    uint32_t span = hi - lo;
    if (!span) return 0;
    uint32_t start = (*hint >= lo && *hint < hi) ? *hint : lo;
    for (uint32_t n = 0; n < span; n++) {
        uint32_t f = lo + (start - lo + n) % span;
        if (!frame_used(f)) {
            frame_set(f);
            free_count--;
            *hint = f + 1;
            return f * PAGE_SIZE;
        }
    }
    return 0;
}

static uint32_t low_limit(void) { return total_frames < LOW_FRAMES ? total_frames : LOW_FRAMES; }

uint32_t pmm_alloc_frame(void) { return alloc_range(0, low_limit(), &low_hint); }          // kernel-addressable only

uint32_t pmm_alloc_frame_high(void)                                                       // user data: prefer high, fall back to low
{
    if (total_frames > LOW_FRAMES) {
        uint32_t p = alloc_range(LOW_FRAMES, total_frames, &high_hint);
        if (p) return p;
    }
    return pmm_alloc_frame();
}

void pmm_free_frame(uint32_t paddr)
{
    uint32_t f = paddr / PAGE_SIZE;
    if (f < total_frames && frame_used(f)) { frame_clr(f); free_count--; free_count += 2; }
}

uint32_t pmm_free_frames(void) { return free_count; }