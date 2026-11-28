#include "term/term.h"
#include "multiboot.h"
#include "term/grubfb.h"
#include "term/font.h"
#include "common.h"
#include "bootlogo.h"
#include "mem/gdt.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "idt/idt.h"
#include "idt/ktime.h"
#include "userspace/proc.h"
#include "mem/kheap.h"
#include "ata/ata.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "fs/ext2.h"
#include "fs/file.h"
#include "net/rtl8139.h"
#include "tty/tty.h"
#include "pci.h"
#include "net/net.h"
#include "fs/devfs.h"

extern void serial_init(void);
extern void procfs_init(void);
extern void sysfs_init(void);
extern int fpu_init(void);
extern void syscall_handler(struct regs *r);

extern char _kernel_phys_start, _kernel_phys_end; 
extern struct inode *ext2_vfs_root(void);

extern void kernel_main(uint32_t magic, multiboot_info_t *mbi) {
    if (magic != 0x2BADB002) {
        while (1);
    }

    gdt_init();
    idt_init();
    pmm_init(mbi, (uint32_t)&_kernel_phys_start, (uint32_t)&_kernel_phys_end);
    vmm_init();
    kheap_init();

    void *fb = vmm_map_mmio((uint32_t)mbi->framebuffer_addr,
                            mbi->framebuffer_pitch * mbi->framebuffer_height,   // <-- bytes
                            PG_PWT);

    fb_init(fb, mbi);
    term_init(font, font_len);
    serial_init();

    for (uint8_t y = 0; y < 128; y++) { 
        for (uint8_t x = 0; x < 128; x++) {
            uint8_t *pixel = &bootlogo_raw[(y * 128 + x) * 4];
            uint32_t color = ((uint32_t)pixel[0]) | ((uint32_t)pixel[1] << 8) | ((uint32_t)pixel[2] << 16) | ((uint32_t)pixel[3] << 24);
            fb_putpixel(x + fb_width - 128, y, color);
        }
    }

    print("booting...\n");
    file_init();
    tty_init();
    input_init();
    kbd_init();
    mouse_init();
    isr_register(128, syscall_handler);
    rtc_init();

    if (ata_init() < 0 || ext2_mount() < 0) { print("no root filesystem on the ATA disk\n"); while (1); }
    struct inode *rootino = ext2_vfs_root();
    if (!rootino || vfs_mount_root(rootino) < 0) { print("cannot mount the root filesystem\n"); while (1); }
    devfs_init();
    sysfs_init();
    procfs_init();

    uint32_t hu, hf, hb;
    kheap_stats(&hu, &hf, &hb);
    print("baseline: free frames %u, heap used %u\n", pmm_free_frames(), hu);
    print("%d mb free (%d)\n", pmm_free_frames() * 4 / 1024, pmm_free_frames());
    fpu_init();
    pci_init();
    if (rtl8139_init() == 0) { net_init(); if (dhcp_configure(net_default()) < 0) print("dhcp: no lease, static defaults\n"); net_boot_test(); }

    sched_init();

    struct inode *root = vfs_root(), *initino;
    if (vfs_walk(root, "", "/init", 1, &initino, 0, 0) < 0) { print("no /init on the root filesystem\n"); while (1); }
    iput(root);
    uint8_t *img;
    int isize = vfs_load(initino, &img);
    iput(initino);
    if (isize < 0) { print("cannot read /init (%d)\n", isize); while (1); }
    if (proc_spawn_init(img, (uint32_t)isize, "busybox") < 0) { print("spawn failed\n"); while (1); }
    kfree(img);
    
    timer_init();
    for (;;) asm volatile("sti; hlt");
}