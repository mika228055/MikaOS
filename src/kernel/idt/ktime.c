#include "idt/ktime.h"

uint32_t wall_epoch;

static inline void    port_outb(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint8_t port_inb(uint16_t p)             { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }

static uint8_t cmos(uint8_t reg)  { port_outb(0x70, reg); return port_inb(0x71); }
static int rtc_updating(void)     { return cmos(0x0A) & 0x80; }   // update-in-progress flag
#define BCD(x) ((uint8_t)(((x) & 0x0F) + ((x) >> 4) * 10))

static void read_regs(uint8_t r[6])
{
    r[0] = cmos(0x00);   // seconds
    r[1] = cmos(0x02);   // minutes
    r[2] = cmos(0x04);   // hours
    r[3] = cmos(0x07);   // day of month
    r[4] = cmos(0x08);   // month
    r[5] = cmos(0x09);   // year (two digits)
}

void rtc_read(struct rtc_time *t)
{
    uint8_t a[6], b[6];
    int same;
    do {                                                  // read twice until stable, so we never catch a rollover mid-read
        while (rtc_updating()) ;
        read_regs(a);
        while (rtc_updating()) ;
        read_regs(b);
        same = 1;
        for (int i = 0; i < 6; i++) if (a[i] != b[i]) same = 0;
    } while (!same);

    uint8_t regb = cmos(0x0B);
    uint8_t pm = a[2] & 0x80;                             // in 12-hour mode bit 7 of the hour means PM
    a[2] &= 0x7F;
    if (!(regb & 4)) for (int i = 0; i < 6; i++) a[i] = BCD(a[i]);     // BCD -> binary
    if (!(regb & 2)) { a[2] %= 12; if (pm) a[2] += 12; }               // 12-hour -> 24-hour

    t->sec = a[0]; t->min = a[1]; t->hour = a[2];
    t->day = a[3]; t->month = a[4]; t->year = 2000 + a[5];
}

static uint32_t days_from_civil(int y, int m, int d)     // days since 1970-01-01 (proleptic Gregorian)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint32_t)(era * 146097 + (int)doe - 719468);
}

uint32_t rtc_to_unix(const struct rtc_time *t)
{
    return days_from_civil(t->year, t->month, t->day) * 86400u
         + t->hour * 3600u + t->min * 60u + t->sec;
}

void rtc_init(void)
{
    struct rtc_time t;
    rtc_read(&t);
    wall_epoch = rtc_to_unix(&t);
}