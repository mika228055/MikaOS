// input/input.c
#include "input/input.h"
#include "fs/vfs.h"
#include "fs/uaccess.h"
#include "userspace/proc.h"
#include "idt/ktime.h"
#include "kabi.h"

#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define IQ 256
#define NBTN 768                                  // KEY_MAX + 1
#define O_NB 04000

struct ievent { int32_t sec, usec; uint16_t type, code; int32_t value; };   // i386 struct input_event
_Static_assert(sizeof(struct ievent) == 16, "input_event");

struct idev {
    const char *name, *phys;
    uint16_t product;
    uint8_t evbit[4], keybit[NBTN / 8], relbit[2], keystate[NBTN / 8];
    struct ievent q[IQ];
    uint32_t head, tail;                          // free-running counters
};
static struct idev dev[2];

static void setbit(uint8_t *m, uint32_t b) { m[b >> 3] |= (uint8_t)(1u << (b & 7)); }

void input_init(void)
{
    struct idev *k = &dev[INPUT_KBD], *m = &dev[INPUT_MOUSE];
    k->name = "AT Translated Set 2 keyboard"; k->phys = "isa0060/serio0/input0"; k->product = 1;
    setbit(k->evbit, EV_SYN); setbit(k->evbit, EV_KEY);
    for (uint32_t c = 1; c < 128; c++) setbit(k->keybit, c);

    m->name = "ImPS/2 Generic Wheel Mouse"; m->phys = "isa0060/serio1/input0"; m->product = 2;
    setbit(m->evbit, EV_SYN); setbit(m->evbit, EV_KEY); setbit(m->evbit, EV_REL);
    setbit(m->keybit, 0x110); setbit(m->keybit, 0x111); setbit(m->keybit, 0x112);   // BTN_LEFT/RIGHT/MIDDLE
    setbit(m->relbit, 0); setbit(m->relbit, 1); setbit(m->relbit, 8);               // REL_X, REL_Y, REL_WHEEL
}

void input_report(int d, uint16_t type, uint16_t code, int32_t value)
{
    struct idev *v = &dev[d];
    if (type == EV_KEY && code < NBTN) {
        if (value) v->keystate[code >> 3] |= (uint8_t)(1u << (code & 7));
        else       v->keystate[code >> 3] &= (uint8_t)~(1u << (code & 7));
    }
    if (v->head - v->tail >= IQ) v->tail++;                   // full: drop the oldest event
    struct ievent *e = &v->q[v->head % IQ];
    e->sec  = (int32_t)(wall_epoch + ticks / TIMER_HZ);
    e->usec = (int32_t)((ticks % TIMER_HZ) * (1000000 / TIMER_HZ));
    e->type = type; e->code = code; e->value = value;
    v->head++;
}

void input_sync(int d)
{
    input_report(d, EV_SYN, 0, 0);
    proc_wakeup(&dev[d]);
}

/* scancode set 1 -> Linux KEY_*: 0x01..0x58 are identical, E0-prefixed ones need a table */
static uint16_t linux_key(int ext, uint8_t sc)
{
    if (!ext) return (sc >= 1 && sc <= 0x58) ? sc : 0;
    switch (sc) {
    case 0x1C: return 96;  case 0x1D: return 97;  case 0x35: return 98;  case 0x38: return 100;   // KPENTER RCTRL KPSLASH RALT
    case 0x47: return 102; case 0x48: return 103; case 0x49: return 104; case 0x4B: return 105;   // HOME UP PGUP LEFT
    case 0x4D: return 106; case 0x4F: return 107; case 0x50: return 108; case 0x51: return 109;   // RIGHT END DOWN PGDN
    case 0x52: return 110; case 0x53: return 111;                                                 // INSERT DELETE
    case 0x5B: return 125; case 0x5C: return 126; case 0x5D: return 127;                          // LMETA RMETA COMPOSE
    }
    return 0;
}

void input_key(int ext, uint8_t sc, int down)
{
    uint16_t code = linux_key(ext, sc);
    if (!code) return;
    struct idev *k = &dev[INPUT_KBD];
    int was = (k->keystate[code >> 3] >> (code & 7)) & 1;
    if (!down && !was) return;                                // stray release
    input_report(INPUT_KBD, EV_KEY, code, down ? (was ? 2 : 1) : 0);   // 2 = typematic repeat
    input_sync(INPUT_KBD);
}

/* ---------- the file side ---------- */

static struct idev *dev_of(struct file *f)
{
    uint32_t m = (f->inode->rdev & 0xFF) - 64;                // event0 = minor 64
    return m < 2 ? &dev[m] : 0;
}

static int in_read(struct file *f, void *buf, uint32_t n)
{
    struct idev *d = dev_of(f);
    if (!d) return -19;
    if (n < sizeof(struct ievent)) return -22;
    for (;;) {
        uint32_t avail = d->head - d->tail;
        if (avail) {
            uint32_t cnt = n / sizeof(struct ievent);
            if (cnt > avail) cnt = avail;
            struct ievent *u = buf;
            for (uint32_t i = 0; i < cnt; i++, d->tail++) {
                const struct ievent *s = &d->q[d->tail % IQ];
                u[i].sec = s->sec; u[i].usec = s->usec;
                u[i].type = s->type; u[i].code = s->code; u[i].value = s->value;
            }
            return (int)(cnt * sizeof(struct ievent));
        }
        if (f->flags & O_NB) return -11;                      // EAGAIN
        proc_sleep_on(d);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

static int in_write(struct file *f, const void *b, uint32_t n) { (void)f; (void)b; return (int)n; }   // LED/repeat writes: ignored

static uint32_t in_poll(struct file *f)
{
    struct idev *d = dev_of(f);
    return POLLOUT | ((d && d->head != d->tail) ? POLLIN : 0);
}

static int bits_out(uint32_t arg, uint32_t len, const uint8_t *src, uint32_t srclen)
{
    if (!uok_w((void *)arg, len)) return -14;
    uint8_t *o = (uint8_t *)arg;
    for (uint32_t i = 0; i < len; i++) o[i] = i < srclen ? src[i] : 0;
    return (int)len;
}

static int str_out(uint32_t arg, uint32_t len, const char *s)
{
    uint32_t l = 0; while (s[l]) l++;
    l++;                                                      // include the NUL
    if (l > len) l = len;
    if (!uok_w((void *)arg, l)) return -14;
    char *o = (char *)arg;
    for (uint32_t i = 0; i < l; i++) o[i] = s[i];
    return (int)l;
}

static int in_ioctl(struct file *f, uint32_t cmd, uint32_t arg)
{
    struct idev *d = dev_of(f);
    if (!d || ((cmd >> 8) & 0xFF) != 'E') return -25;         // ENOTTY
    uint32_t nr = cmd & 0xFF, len = (cmd >> 16) & 0x3FFF, dir = cmd >> 30;

    if (nr >= 0x20 && nr < 0x40) {                            // EVIOCGBIT(ev, len)
        switch (nr - 0x20) {
        case 0:  return bits_out(arg, len, d->evbit, sizeof d->evbit);
        case 1:  return bits_out(arg, len, d->keybit, sizeof d->keybit);
        case 2:  return bits_out(arg, len, d->relbit, sizeof d->relbit);
        default: return bits_out(arg, len, 0, 0);
        }
    }
    if (nr >= 0x40 && nr < 0x80) return -22;                  // EVIOCGABS: no absolute axes

    switch (nr) {
    case 0x01:                                                // EVIOCGVERSION
        if (!uok_w((void *)arg, 4)) return -14;
        *(int *)arg = 0x010001;
        d->tail = d->head;                                    // libevdev calls this first on every open: drop stale events
        return 0;
    case 0x02: {                                              // EVIOCGID: bustype, vendor, product, version
        if (!uok_w((void *)arg, 8)) return -14;
        uint16_t *id = (uint16_t *)arg;
        id[0] = 0x11; id[1] = 1; id[2] = d->product; id[3] = 0x100;
        return 0;
    }
    case 0x03:                                                // EVIOCGREP / EVIOCSREP
        if (dir == 1) return 0;
        if (!uok_w((void *)arg, 8)) return -14;
        ((int *)arg)[0] = 250; ((int *)arg)[1] = 33;
        return 0;
    case 0x06: return str_out(arg, len, d->name);
    case 0x07: return str_out(arg, len, d->phys);
    case 0x08: return -2;                                     // EVIOCGUNIQ: none
    case 0x09: case 0x19: case 0x1A: case 0x1B:               // PROP, LED, SND, SW: nothing set
        return bits_out(arg, len, 0, 0);
    case 0x18: return bits_out(arg, len, d->keystate, sizeof d->keystate);   // EVIOCGKEY
    case 0x90: case 0x91: case 0xA0: return 0;                // EVIOCGRAB, EVIOCREVOKE, EVIOCSCLOCKID
    case 0x92: case 0x93: return -22;                         // EVIOCGMASK / EVIOCSMASK: callers fall back
    }
    return -25;
}

const struct file_ops input_ops = { .read = in_read, .write = in_write, .ioctl = in_ioctl, .poll = in_poll };