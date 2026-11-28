#include "idt/idt.h"
#include "input/input.h"

static inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }

static int wait_in(void)  { for (int i = 0; i < 100000; i++) if (!(inb(0x64) & 2)) return 1; return 0; }
static int wait_out(void) { for (int i = 0; i < 100000; i++) if (inb(0x64) & 1)    return 1; return 0; }
static void ctl(uint8_t c)  { wait_in(); outb(0x64, c); }
static void data(uint8_t v) { wait_in(); outb(0x60, v); }

static int mcmd(uint8_t c)                                   // send to the mouse, return its first reply byte
{
    ctl(0xD4); data(c);
    return wait_out() ? inb(0x60) : -1;                      // 0xFA = ACK
}
static void mset(uint8_t cmd, uint8_t arg) { mcmd(cmd); mcmd(arg); }

static int plen = 3;
static uint8_t pkt[4], prev;
static int idx;

static void packet(void)
{
    uint8_t b0 = pkt[0];
    if (b0 & 0xC0) return;                                   // overflow: discard
    int dx = pkt[1] - ((b0 << 4) & 0x100);                   // 9-bit two's complement
    int dy = pkt[2] - ((b0 << 3) & 0x100);
    int w = 0;
    if (plen == 4) { w = pkt[3] & 0xF; if (w & 8) w -= 16; }

    if (dx) input_report(INPUT_MOUSE, 2, 0, dx);             // REL_X
    if (dy) input_report(INPUT_MOUSE, 2, 1, -dy);            // REL_Y: PS/2 counts up, screens count down
    if (w)  input_report(INPUT_MOUSE, 2, 8, -w);             // REL_WHEEL
    for (int i = 0; i < 3; i++)
        if (((b0 ^ prev) >> i) & 1) input_report(INPUT_MOUSE, 1, 0x110 + i, (b0 >> i) & 1);
    prev = b0 & 7;
    input_sync(INPUT_MOUSE);
}

static void mouse_handler(struct regs *r)
{
    (void)r;
    while ((inb(0x64) & 0x21) == 0x21) {                     // output full AND it came from the aux port
        uint8_t b = inb(0x60);
        if (idx == 0 && !(b & 8)) continue;                  // byte 0 always has bit 3 set: resync
        pkt[idx++] = b;
        if (idx == plen) { idx = 0; packet(); }
    }
}

void mouse_init(void)
{
    while (inb(0x64) & 1) inb(0x60);
    ctl(0xA8);                                               // enable the aux port
    ctl(0x20); wait_out();
    uint8_t cfg = inb(0x60);
    cfg |= 0x02; cfg &= (uint8_t)~0x20;                      // IRQ12 on, aux clock on
    ctl(0x60); data(cfg);

    mcmd(0xFF);                                              // reset: ACK, then 0xAA, then id 0x00
    if (wait_out()) inb(0x60);
    if (wait_out()) inb(0x60);
    mcmd(0xF6);                                              // defaults

    mset(0xF3, 200); mset(0xF3, 100); mset(0xF3, 80);        // the IntelliMouse "magic knock"
    int ack = mcmd(0xF2), id = (ack == 0xFA && wait_out()) ? inb(0x60) : 0;
    if (id == 3) plen = 4;                                   // wheel supported: 4-byte packets

    mset(0xF3, 100);
    mcmd(0xF4);                                              // start streaming
    isr_register(44, mouse_handler);
    pic_unmask(12);
}