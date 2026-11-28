#ifndef PSF2_H
#define PSF2_H

#include "common.h"
#include "term/grubfb.h"

#define PSF2_MAGIC 0x864ab572u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t headersize;   // offset of glyph bitmap data from file start
    uint32_t flags;        // bit 0 set -> unicode table follows glyphs (unused here)
    uint32_t numglyph;
    uint32_t bytesperglyph;
    uint32_t height;       // glyph height in pixels
    uint32_t width;        // glyph width in pixels
} __attribute__((packed)) psf2_header_t;

typedef struct {
    psf2_header_t *header;
    uint8_t *glyphs;       // header + headersize, i.e. start of bitmap data
} psf2_font_t;

// data must stay resident (don't free it after this call) -- glyphs
// are read directly out of it, nothing is copied.
int psf2_load(psf2_font_t *font, const uint8_t *data, uint32_t size);

// Blits character c into an 8bpp framebuffer at pixel (px, py) using
// fb_width as the stride. fg/bg are palette indices.
void psf2_draw_char(
    psf2_font_t *font,
    uint32_t x,
    uint32_t y,
    unsigned char c,
    uint32_t fg,
    uint32_t bg
);

#endif
