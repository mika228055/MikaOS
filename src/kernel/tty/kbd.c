#include "idt/idt.h"
#include "tty/tty.h"
#include "input/input.h"

static inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }

// scancode set 1, US layout, indices 0x00..0x39
static const char normal[]  = "\0\033" "1234567890-=\b\t" "qwertyuiop[]\n\0" "asdfghjkl;'`" "\0\\zxcvbnm,./\0*\0 ";
static const char shifted[] = "\0\033" "!@#$%^&*()_+\b\t" "QWERTYUIOP{}\n\0" "ASDFGHJKL:\"~" "\0|ZXCVBNM<>?\0*\0 ";

static int shift, ctrl, alt, caps, ext;

static void kbd_handler(struct regs *r)
{
    (void)r;
    uint8_t sc = inb(0x60);

    if (sc == 0xE0) { ext = 1; return; }                  // extended-key prefix
    int release = sc & 0x80;
    sc &= 0x7F;
    input_key(ext, sc, !release);

    if (ext) {
        ext = 0;
        if (sc == 0x1D) { ctrl = !release; return; }      // right ctrl
        if (sc == 0x38) { alt  = !release; return; }      // right alt
        if (release) return;
        switch (sc) {
        case 0x48: tty_input_seq("\033[A");  break;
        case 0x50: tty_input_seq("\033[B");  break;
        case 0x4D: tty_input_seq("\033[C");  break;
        case 0x4B: tty_input_seq("\033[D");  break;
        case 0x47: tty_input_seq("\033[H");  break;
        case 0x4F: tty_input_seq("\033[F");  break;
        case 0x53: tty_input_seq("\033[3~"); break;
        }
        return;
    }

    switch (sc) {
    case 0x2A: case 0x36: shift = !release; return;
    case 0x1D:            ctrl  = !release; return;
    case 0x38:            alt   = !release; return;       // left alt
    case 0x3A:            if (!release) caps ^= 1; return;
    }
    if (!release && sc == 0x0E && ctrl && alt) { tty_emergency_reset(); return; }   // Ctrl+Alt+Backspace
    if (release || sc >= 0x3A) return;

    char c = normal[sc];
    if (!c) return;
    if (c >= 'a' && c <= 'z') { if (shift ^ caps) c -= 32; }
    else if (shift)           { c = shifted[sc]; }
    if (ctrl && (c | 0x20) >= 'a' && (c | 0x20) <= 'z') c = (c | 0x20) - 'a' + 1;   // ^A..^Z

    tty_input_char(c);
}

void kbd_init(void)
{
    while (inb(0x64) & 1) inb(0x60);                      // drain stale bytes
    isr_register(33, kbd_handler);
    pic_unmask(1);
}
