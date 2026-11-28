#ifndef VMM_H
#define VMM_H

#include "common.h"

#define KERNEL_VMA     0xC0000000u
#define P2V(p) ((void *)((uint32_t)(p) + KERNEL_VMA))
#define V2P(v) ((uint32_t)(v) - KERNEL_VMA)
#define USER_TOP         0xC0000000u
#define USER_STACK_PAGES 8
#define PAGE_SIZE   4096u
#define PG_PRESENT  0x001
#define PG_RW       0x002
#define PG_USER     0x004
#define PG_PWT      0x008
#define PG_PCD      0x010
#define PG_PS       0x080
#define PG_DEVICE   0x200

// Kernel virtual layout
#define DIRECT_MAP_MB 768
#define KHEAP_START 0xF0000000u   // 64 MiB kernel heap
#define KHEAP_END   0xF4000000u
#define MMIO_START  0xF4000000u   // 128 MiB window for framebuffer / devices
#define MMIO_END    0xFC000000u

void      vmm_init(void);
uint32_t *vmm_kernel_pd(void);
void      vmm_switch(uint32_t pd_phys);

int       vmm_map(uint32_t *pd, uint32_t vaddr, uint32_t paddr, uint32_t flags);
uint32_t  vmm_unmap(uint32_t *pd, uint32_t vaddr);            // returns the frame's phys addr (or 0)
uint32_t  vmm_virt_to_phys(uint32_t *pd, uint32_t vaddr);     // 0 if unmapped

int       vmm_alloc_pages(uint32_t *pd, uint32_t vaddr, uint32_t n, uint32_t flags);
void      vmm_free_pages(uint32_t *pd, uint32_t vaddr, uint32_t n);
int vma_populate(uint32_t *pd, uint32_t addr, int write);
enum { KM_A, KM_B };
void *kmap(int slot, uint32_t phys);

uint32_t *vmm_new_address_space(void);
void      vmm_destroy_address_space(uint32_t *pd);
int vmm_user_range_ok(uint32_t *pd, uint32_t addr, uint32_t len, int write);
void     *vmm_map_mmio(uint32_t phys, uint32_t size, uint32_t flags);
uint32_t *vmm_clone_address_space(uint32_t *src);
int       vmm_protect(uint32_t *pd, uint32_t vaddr, uint32_t flags);
uint32_t vmm_alloc_user_frame(void);     // zeroed; may be a high frame

#endif