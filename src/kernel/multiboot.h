#ifndef MULTIBOOT_H
#define MULTIBOOT_H

#include "common.h"
#define MBI_FLAG_MODS (1 << 3)
#define MBI_FLAG_MMAP (1 << 6)
#define MBI_FLAG_FB   (1 << 12)

#define MULTIBOOT_MEMORY_AVAILABLE 1

typedef struct
{
    uint32_t flags;

    uint32_t mem_lower;
    uint32_t mem_upper;

    uint32_t boot_device;

    uint32_t cmdline;

    uint32_t mods_count;
    uint32_t mods_addr;

    uint32_t syms[4];

    uint32_t mmap_length;
    uint32_t mmap_addr;

    uint32_t drives_length;
    uint32_t drives_addr;

    uint32_t config_table;
    uint32_t boot_loader_name;

    uint32_t apm_table;

    uint32_t vbe_control_info;
    uint32_t vbe_mode_info;
    uint16_t vbe_mode;
    uint16_t vbe_interface_seg;
    uint16_t vbe_interface_off;
    uint16_t vbe_interface_len;

    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;

    uint8_t framebuffer_bpp;
    uint8_t framebuffer_type;

} __attribute__((packed)) multiboot_info_t;

typedef struct {
    uint32_t size;      // size of the rest of the entry; NOT counting this field
    uint64_t addr;
    uint64_t len;
    uint32_t type;
} __attribute__((packed)) multiboot_mmap_entry_t;

typedef struct {
    uint32_t mod_start, mod_end, cmdline, pad;
} __attribute__((packed)) multiboot_module_t;

#endif