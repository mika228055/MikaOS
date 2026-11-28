#ifndef GRUBFB_H
#define GRUBFB_H

#include "common.h"
#include "multiboot.h"

void fb_init(void *fb, multiboot_info_t *mbi);
void fb_clear(uint32_t color);
void fb_putpixel(int x, int y, uint32_t color);
uint32_t fb_getpixel(uint32_t x, uint32_t y);
void fb_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
void fb_move_rows(uint32_t dst_y, uint32_t src_y, uint32_t h);
extern uint32_t fb_width;
extern uint32_t fb_height, fb_pitch, fb_bpp, fb_phys;

#endif