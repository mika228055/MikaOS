#include "term/term.h"
#include "fs/file.h"
#include "mem/vmm.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"
#include "kabi.h"
#include "term/grubfb.h"

struct fb_bitfield { uint32_t offset, length, msb_right; };

extern void *fb_base();

struct fb_var_screeninfo {                                  // Linux layout, 160 bytes
    uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset;
    uint32_t bits_per_pixel, grayscale;
    struct fb_bitfield red, green, blue, transp;
    uint32_t nonstd, activate, height, width, accel_flags;
    uint32_t pixclock, left_margin, right_margin, upper_margin, lower_margin, hsync_len, vsync_len;
    uint32_t sync, vmode, rotate, colorspace;
    uint32_t reserved[4];
};
_Static_assert(sizeof(struct fb_var_screeninfo) == 160, "fb_var_screeninfo");

struct fb_fix_screeninfo {                                  // Linux i386 layout, 68 bytes
    char id[16];
    uint32_t smem_start, smem_len, type, type_aux, visual;
    uint16_t xpanstep, ypanstep, ywrapstep, pad;
    uint32_t line_length, mmio_start, mmio_len, accel;
    uint16_t capabilities, reserved[2];
};
_Static_assert(sizeof(struct fb_fix_screeninfo) == 68, "fb_fix_screeninfo");

static void kzero(void *d, uint32_t n) { uint8_t *a = d; while (n--) *a++ = 0; }
static void kcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

static uint32_t fb_bytes(void) { return fb_pitch * fb_height; }
static uint32_t fb_bytes_rounded(void) { return (fb_bytes() + 0xFFF) & ~0xFFFu; }

static void fill_var(struct fb_var_screeninfo *v)
{
    kzero(v, sizeof *v);
    v->xres = v->xres_virtual = fb_width;
    v->yres = v->yres_virtual = fb_height;
    v->bits_per_pixel = fb_bpp;
    v->red.offset = 16;  v->red.length = 8;                 // pixels are 0x00RRGGBB, as the kernel terminal draws them
    v->green.offset = 8; v->green.length = 8;
    v->blue.offset = 0;  v->blue.length = 8;
    v->transp.offset = 24;                                  // length 0: no alpha channel
    v->width  = fb_width  * 254 / 960;                      // physical size in mm, assuming 96 dpi
    v->height = fb_height * 254 / 960;
}

static void fill_fix(struct fb_fix_screeninfo *x)
{
    kzero(x, sizeof *x);
    const char id[] = "mikaos-fb";
    kcopy(x->id, id, sizeof id);
    x->smem_start = fb_phys;
    x->smem_len = fb_bytes_rounded();
    x->type = 0;                                            // FB_TYPE_PACKED_PIXELS
    x->visual = 2;                                          // FB_VISUAL_TRUECOLOR
    x->line_length = fb_pitch;
    x->accel = 0;                                           // FB_ACCEL_NONE
}

static int fb_ioctl(struct file *f, uint32_t cmd, uint32_t arg)
{
    //print("[FB] ioctl: cmd=0x%X arg=0x%X\n", cmd, arg);
    (void)f;
    switch (cmd) {
    case 0x4600:                                            // FBIOGET_VSCREENINFO
    case 0x4601: {                                          // FBIOPUT_VSCREENINFO: the mode can't change; report the real one
        struct fb_var_screeninfo v;
        if (!uok_w((void *)arg, sizeof v)) return -EFAULT;
        fill_var(&v);
        kcopy((void *)arg, &v, sizeof v);
        return 0;
    }
    case 0x4602: {                                          // FBIOGET_FSCREENINFO
        struct fb_fix_screeninfo x;
        if (!uok_w((void *)arg, sizeof x)) return -EFAULT;
        fill_fix(&x);
        kcopy((void *)arg, &x, sizeof x);
        return 0;
    }
    case 0x4604: case 0x4605: return -EINVAL;               // GETCMAP / PUTCMAP: a true-color mode has no palette
    case 0x4606: return 0;                                  // FBIOPAN_DISPLAY: single buffer, nothing to pan
    case 0x4611: return 0;                                  // FBIOBLANK
    }
    return -ENOTTY;
}

static int fb_read(struct file *f, void *buf, uint32_t n)   // `cat /dev/fb0 > shot.raw`
{
    uint32_t size = fb_bytes();
    if (f->pos >= size) return 0;
    if (n > size - f->pos) n = size - f->pos;
    kcopy(buf, (uint8_t *)fb_base() + f->pos, n);
    f->pos += n;
    return (int)n;
}

static int fb_write(struct file *f, const void *buf, uint32_t n)
{
    uint32_t size = fb_bytes();
    if (f->pos >= size) return -ENOSPC;
    if (n > size - f->pos) n = size - f->pos;
    kcopy((uint8_t *)fb_base() + f->pos, buf, n);
    f->pos += n;
    return (int)n;
}

static int fb_mmap(struct file *f, uint32_t va, uint32_t len, uint32_t off, uint32_t prot)
{
    //print("[FB] mmap: va=0x%X len=0x%X off=0x%X prot=0x%X\n",
          //va, len, off, prot);
    (void)f;
    uint32_t size = fb_bytes_rounded();
    if (off > size || len > size - off) return -EINVAL;
    uint32_t flags = PG_PWT | PG_DEVICE | ((prot & 7) ? PG_USER : 0) | ((prot & 2) ? PG_RW : 0);
    uint32_t pa = (fb_phys & ~0xFFFu) + off;
    for (uint32_t i = 0; i < len; i += PAGE_SIZE)
        if (vmm_map(current->mm->pd, va + i, pa + i, flags) < 0) {
            for (uint32_t j = 0; j < i; j += PAGE_SIZE) vmm_unmap(current->mm->pd, va + j);
            return -ENOMEM;
        }
    return 0;
}

const struct file_ops fb_ops = { .read = fb_read, .write = fb_write, .ioctl = fb_ioctl, .mmap = fb_mmap };