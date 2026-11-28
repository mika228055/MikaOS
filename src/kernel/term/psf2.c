#include "term/psf2.h"

int psf2_load(psf2_font_t *font, const uint8_t *data, uint32_t size)
{
    if (size < sizeof(psf2_header_t))
        return -1;

    psf2_header_t *hdr = (psf2_header_t *)data;

    if (hdr->magic != PSF2_MAGIC)
        return -1;

    if (hdr->headersize + (uint64_t)hdr->numglyph * hdr->bytesperglyph > size)
        return -1; // file truncated / corrupt -- glyph data runs past EOF

    font->header = hdr;
    font->glyphs = (uint8_t *)data + hdr->headersize;

    return 0;
}

static uint8_t *psf2_get_glyph(psf2_font_t *font, unsigned char c)
{
    uint32_t idx = c;

    if (idx >= font->header->numglyph)
        idx = 0; // fall back to glyph 0 (usually blank/box) for out-of-range codes

    return font->glyphs + (uint32_t)idx * font->header->bytesperglyph;
}

void psf2_draw_char(
    psf2_font_t *font,
    uint32_t x,
    uint32_t y,
    unsigned char c,
    uint32_t fg,
    uint32_t bg
)
{
    uint8_t *glyph = psf2_get_glyph(font, c);

    uint32_t bytes_per_row =
        (font->header->width + 7) / 8;

    for (uint32_t py = 0; py < font->header->height; py++)
    {
        for (uint32_t px = 0; px < font->header->width; px++)
        {
            uint8_t byte =
                glyph[py * bytes_per_row + px / 8];

            uint8_t bit =
                0x80 >> (px % 8);

            if (byte & bit)
                fb_putpixel(x + px, y + py, fg);
            else
                fb_putpixel(x + px, y + py, bg);
        }
    }
}
