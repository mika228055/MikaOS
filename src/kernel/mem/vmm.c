#include "mem/vmm.h"
#include "mem/pmm.h"

static uint32_t *kernel_pd;
static uint32_t  mmio_next = MMIO_START;

static inline void invlpg(uint32_t v) { asm volatile("invlpg (%0)" :: "r"(v) : "memory"); }

static uint32_t *fixmap_pt;
#define FIXMAP_BASE 0xFFC00000u

void *kmap(int slot, uint32_t phys)
{
    if (phys < ((uint32_t)DIRECT_MAP_MB << 20)) return P2V(phys);
    uint32_t va = FIXMAP_BASE + (uint32_t)slot * PAGE_SIZE;
    fixmap_pt[slot] = (phys & ~0xFFFu) | PG_PRESENT | PG_RW;
    invlpg(va);
    return (void *)(va + (phys & 0xFFF));
}

static uint32_t alloc_zeroed_low(void)
{
    uint32_t p = pmm_alloc_frame();
    if (!p) return 0;
    uint32_t *v = P2V(p);
    for (int i = 0; i < 1024; i++) v[i] = 0;
    return p;
}

static int page_ok(uint32_t *pd, uint32_t a, int write)
{
    uint32_t pde = pd[a >> 22];
    if (!(pde & PG_PRESENT) || (pde & PG_PS)) return 0;
    uint32_t pte = ((uint32_t *)P2V(pde & ~0xFFFu))[(a >> 12) & 0x3FF];
    if (!(pte & PG_PRESENT) || !(pte & PG_USER)) return 0;
    if (write && !(pte & PG_RW)) return 0;
    return 1;
}

int vmm_user_range_ok(uint32_t *pd, uint32_t addr, uint32_t len, int write)
{
    if (len == 0) return 1;
    if (addr >= KERNEL_VMA || len > KERNEL_VMA - addr) return 0;
    for (uint32_t a = addr & ~0xFFFu; a < addr + len; a += PAGE_SIZE)
        if (!page_ok(pd, a, write) && !(vma_populate(pd, a, write) && page_ok(pd, a, write))) return 0;
    return 1;
}
void vmm_switch(uint32_t pd_phys)
{
    asm volatile("mov %0, %%cr3" :: "r"(pd_phys) : "memory");
}

uint32_t *vmm_kernel_pd(void) { return kernel_pd; }

static uint32_t alloc_zeroed_any(void)
{
    uint32_t p = pmm_alloc_frame_high();
    if (!p) return 0;
    uint32_t *v = kmap(KM_A, p);
    for (int i = 0; i < 1024; i++) v[i] = 0;
    return p;
}

void vmm_init(void)
{
    uint32_t pd_phys = alloc_zeroed_low();
    if (!pd_phys) for (;;) asm("hlt");
    kernel_pd = P2V(pd_phys);

    // Direct map: virt 0xC0000000 + x  ->  phys x  (4 MiB pages, kernel only)
    for (uint32_t i = 0; i < DIRECT_MAP_MB / 4; i++)
        kernel_pd[768 + i] = (i << 22) | PG_PRESENT | PG_RW | PG_PS;

    // Pre-create the page tables for the heap and MMIO windows. Every process
    // directory copies these PDEs, so later mappings are visible everywhere.
    for (uint32_t a = KHEAP_START; a < KHEAP_END; a += 0x400000)
        kernel_pd[a >> 22] = alloc_zeroed_low() | PG_PRESENT | PG_RW;
    for (uint32_t a = MMIO_START; a < MMIO_END; a += 0x400000)
        kernel_pd[a >> 22] = alloc_zeroed_low() | PG_PRESENT | PG_RW;

    uint32_t fx = alloc_zeroed_low();
    fixmap_pt = P2V(fx);
    kernel_pd[1023] = fx | PG_PRESENT | PG_RW;

    vmm_switch(pd_phys);   // the temporary identity map is gone from here on
}

int vmm_map(uint32_t *pd, uint32_t vaddr, uint32_t paddr, uint32_t flags)
{
    if ((flags & PG_USER) && vaddr >= KERNEL_VMA) return -1;

    uint32_t pdi = vaddr >> 22, pti = (vaddr >> 12) & 0x3FF;
    uint32_t pde = pd[pdi];

    if (pde & PG_PS) return -1;                       // inside a 4 MiB kernel page
    if (!(pde & PG_PRESENT)) {
        uint32_t t = alloc_zeroed_low();
        if (!t) return -1;
        pde = t | PG_PRESENT | PG_RW | (flags & PG_USER);
        pd[pdi] = pde;
    } else if ((flags & PG_USER) && !(pde & PG_USER)) {
        pde |= PG_USER;
        pd[pdi] = pde;
    }

    uint32_t *pt = P2V(pde & ~0xFFFu);
    pt[pti] = (paddr & ~0xFFFu) | (flags & 0xFFF) | PG_PRESENT;
    invlpg(vaddr);
    return 0;
}

uint32_t vmm_unmap(uint32_t *pd, uint32_t vaddr)
{
    uint32_t pde = pd[vaddr >> 22];
    if (!(pde & PG_PRESENT) || (pde & PG_PS)) return 0;

    uint32_t *pt  = P2V(pde & ~0xFFFu);
    uint32_t  pti = (vaddr >> 12) & 0x3FF;
    uint32_t  pte = pt[pti];
    pt[pti] = 0;
    invlpg(vaddr);
    return ((pte & PG_PRESENT) && !(pte & PG_DEVICE)) ? (pte & ~0xFFFu) : 0;
}

uint32_t vmm_virt_to_phys(uint32_t *pd, uint32_t vaddr)
{
    uint32_t pde = pd[vaddr >> 22];
    if (!(pde & PG_PRESENT)) return 0;
    if (pde & PG_PS) return (pde & 0xFFC00000u) | (vaddr & 0x3FFFFFu);

    uint32_t pte = ((uint32_t *)P2V(pde & ~0xFFFu))[(vaddr >> 12) & 0x3FF];
    if (!(pte & PG_PRESENT)) return 0;
    return (pte & ~0xFFFu) | (vaddr & 0xFFF);
}

void vmm_free_pages(uint32_t *pd, uint32_t vaddr, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t f = vmm_unmap(pd, vaddr + i * PAGE_SIZE);
        if (f) pmm_free_frame(f);
    }
}

int vmm_alloc_pages(uint32_t *pd, uint32_t vaddr, uint32_t n, uint32_t flags)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t f = (flags & PG_USER) ? alloc_zeroed_any() : alloc_zeroed_low();
;   // zeroed, so user pages never leak old data
        if (!f) { vmm_free_pages(pd, vaddr, i); return -1; }
        if (vmm_map(pd, vaddr + i * PAGE_SIZE, f, flags) < 0) {
            pmm_free_frame(f);
            vmm_free_pages(pd, vaddr, i);
            return -1;
        }
    }
    return 0;
}

uint32_t *vmm_new_address_space(void)
{
    uint32_t p = alloc_zeroed_low();
    if (!p) return 0;
    uint32_t *pd = P2V(p);
    for (int i = 768; i < 1024; i++) pd[i] = kernel_pd[i];   // share the kernel half
    return pd;
}

// Must not be the active directory. Frees user pages, their tables, and the PD.
// (When you add fork/COW you'll need per-frame refcounts here.)
void vmm_destroy_address_space(uint32_t *pd)
{
    for (int i = 0; i < 768; i++) {
        if (!(pd[i] & PG_PRESENT)) continue;
        uint32_t *pt = P2V(pd[i] & ~0xFFFu);
        for (int j = 0; j < 1024; j++)
            if ((pt[j] & PG_PRESENT) && !(pt[j] & PG_DEVICE)) pmm_free_frame(pt[j] & ~0xFFFu);
        pmm_free_frame(pd[i] & ~0xFFFu);
    }
    pmm_free_frame(V2P(pd));
}

void *vmm_map_mmio(uint32_t phys, uint32_t size, uint32_t flags)
{
    uint32_t off   = phys & 0xFFF;
    uint32_t pages = (size + off + 0xFFF) >> 12;
    if (mmio_next + pages * PAGE_SIZE > MMIO_END) return 0;

    uint32_t v = mmio_next;
    for (uint32_t i = 0; i < pages; i++)
        if (vmm_map(kernel_pd, v + i * PAGE_SIZE, (phys & ~0xFFFu) + i * PAGE_SIZE, PG_RW | flags) < 0)
            return 0;
    mmio_next += pages * PAGE_SIZE;
    return (void *)(v + off);
}

// vmm.c
static void copy_page(void *dst, const void *src)
{
    uint32_t *d = dst; const uint32_t *s = src;
    for (int i = 0; i < 1024; i++) d[i] = s[i];
}

// Deep copy of the user half (every page duplicated; no COW yet)
uint32_t *vmm_clone_address_space(uint32_t *src)
{
    uint32_t *dst = vmm_new_address_space();
    if (!dst) return 0;

    for (int i = 0; i < 768; i++) {
        if (!(src[i] & PG_PRESENT)) continue;
        uint32_t *spt = P2V(src[i] & ~0xFFFu);
        for (int j = 0; j < 1024; j++) {
            uint32_t pte = spt[j];
            if (!(pte & PG_PRESENT)) continue;
            uint32_t va = ((uint32_t)i << 22) | ((uint32_t)j << 12);              // (move the existing `va` line up to here)
            if (pte & PG_DEVICE) {                                                // share device memory instead of copying it
                if (vmm_map(dst, va, pte & ~0xFFFu, pte & (PG_RW | PG_USER | PG_PWT | PG_PCD | PG_DEVICE)) < 0) {
                    vmm_destroy_address_space(dst);
                    return 0;
                }
                continue;
            }

            uint32_t f = pmm_alloc_frame_high();
            if (!f) { vmm_destroy_address_space(dst); return 0; }
            copy_page(kmap(KM_A, f), kmap(KM_B, pte & ~0xFFFu));

            if (vmm_map(dst, va, f, pte & (PG_RW | PG_USER | PG_PWT | PG_PCD)) < 0) {
                pmm_free_frame(f);
                vmm_destroy_address_space(dst);
                return 0;
            }
        }
    }
    return dst;
}

// Change the permission bits of an already-mapped page, keeping its frame
int vmm_protect(uint32_t *pd, uint32_t vaddr, uint32_t flags)
{
    uint32_t pde = pd[vaddr >> 22];
    if (!(pde & PG_PRESENT) || (pde & PG_PS)) return -1;
    uint32_t *pt = P2V(pde & ~0xFFFu);
    uint32_t i = (vaddr >> 12) & 0x3FF;
    if (!(pt[i] & PG_PRESENT)) return -1;
    if ((flags & PG_USER) && !(pde & PG_USER)) pd[vaddr >> 22] = pde | PG_USER;
    pt[i] = (pt[i] & ~0xFFFu) | (pt[i] & (PG_PWT | PG_PCD | PG_DEVICE)) | (flags & (PG_RW | PG_USER)) | PG_PRESENT;
    invlpg(vaddr);
    return 0;
}

uint32_t vmm_alloc_user_frame(void) { return alloc_zeroed_any(); } 