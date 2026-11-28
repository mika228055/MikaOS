#ifndef PMM_H
#define PMM_H
#include "common.h"
#include "multiboot.h"

void pmm_init(multiboot_info_t *mbi, uint32_t kernel_start, uint32_t kernel_end);
uint32_t pmm_alloc_frame();          // returns physical address, 0 on failure
void pmm_free_frame(uint32_t paddr);
uint32_t pmm_free_frames();
uint32_t pmm_alloc_contiguous(uint32_t nframes);
uint32_t pmm_alloc_frame_high(void);

#endif