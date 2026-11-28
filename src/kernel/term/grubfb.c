#include "term/grubfb.h"

static uint32_t *framebuffer;
static uint32_t pitch;
uint32_t fb_width;
uint32_t fb_height;
uint32_t fb_pitch, fb_phys, fb_bpp;

void fb_init(void *fb, multiboot_info_t *mbi) {
    framebuffer = (uint32_t *)fb;
    pitch = mbi->framebuffer_pitch;
    fb_pitch = pitch;
    fb_phys = (uint32_t)mbi->framebuffer_addr;            // physical address: what user mappings must point at
    fb_bpp = mbi->framebuffer_bpp;
    fb_width = mbi->framebuffer_width;
    fb_height = mbi->framebuffer_height;
}

void *fb_base(void) { return framebuffer; }   

void fb_clear(uint32_t color) {
    for (uint32_t y = 0; y < fb_height; y++) {
        for (uint32_t x = 0; x < fb_width; x++) {
            framebuffer[y * (pitch / 4) + x] = color;
        }
    }
}

void fb_putpixel(int x, int y, uint32_t color) {
    if (x >= fb_width || y >= fb_height) return;
    uint8_t *row = (uint8_t *)framebuffer + y * pitch;

    ((uint32_t *)row)[x] = color;
}

uint32_t fb_getpixel(uint32_t x, uint32_t y) {
    return framebuffer[y * (pitch / 4) + x];
}

void fb_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
{
    if (x >= fb_width || y >= fb_height) return;
    if (x + w > fb_width)  w = fb_width - x;
    if (y + h > fb_height) h = fb_height - y;
    for (uint32_t j = 0; j < h; j++) {
        uint32_t *row = (uint32_t *)((uint8_t *)framebuffer + (y + j) * pitch) + x;
        for (uint32_t i = 0; i < w; i++) row[i] = color;
    }
}

static void fb_copy_row(uint32_t dst_y, uint32_t src_y)
{
    uint32_t *d = (uint32_t *)((uint8_t *)framebuffer + dst_y * pitch);
    uint32_t *s = (uint32_t *)((uint8_t *)framebuffer + src_y * pitch);
    for (uint32_t i = 0; i < fb_width; i++) d[i] = s[i];
}

void fb_move_rows(uint32_t dst_y, uint32_t src_y, uint32_t h)          // overlap-safe, clipped to the screen
{
    if (dst_y == src_y || dst_y >= fb_height || src_y >= fb_height) return;
    if (dst_y + h > fb_height) h = fb_height - dst_y;
    if (src_y + h > fb_height) h = fb_height - src_y;
    if (dst_y < src_y) for (uint32_t j = 0; j < h; j++)  fb_copy_row(dst_y + j, src_y + j);
    else               for (uint32_t j = h; j-- > 0; )   fb_copy_row(dst_y + j, src_y + j);
}