#include "ata/ata.h"
#include "term/term.h"

#define ATA_DATA  0x1F0
#define ATA_COUNT 0x1F2
#define ATA_LBA0  0x1F3
#define ATA_LBA1  0x1F4
#define ATA_LBA2  0x1F5
#define ATA_DRIVE 0x1F6
#define ATA_STATUS 0x1F7                   // reads status, writes command
#define ATA_CTRL  0x3F6

#define ST_ERR 0x01
#define ST_DRQ 0x08
#define ST_DF  0x20
#define ST_BSY 0x80

static int ata_present;
static uint32_t ata_sectors;

static inline void    pout(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint8_t pin(uint16_t p)             { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void insw(uint16_t port, void *addr, uint32_t cnt)
{ asm volatile("rep insw" : "+D"(addr), "+c"(cnt) : "d"(port) : "memory"); }
static inline void outsw(uint16_t port, const void *addr, uint32_t cnt)
{ asm volatile("rep outsw" : "+S"(addr), "+c"(cnt) : "d"(port) : "memory"); }

static void delay400ns(void) { for (int i = 0; i < 4; i++) pin(ATA_CTRL); }   // alt-status reads take ~100 ns each

static int wait_idle(void)                                   // BSY clear
{
    for (int i = 0; i < 2000000; i++) {
        uint8_t s = pin(ATA_STATUS);
        if (s & ST_BSY) continue;
        return (s & (ST_ERR | ST_DF)) ? -1 : 0;
    }
    return -2;
}

int ata_flush(void)
{
    if (!ata_present) return -1;
    pout(ATA_STATUS, 0xE7);                                  // CACHE FLUSH
    return wait_idle();
}


static int wait_drq(void)                                    // BSY clear and DRQ set
{
    for (int i = 0; i < 2000000; i++) {
        uint8_t s = pin(ATA_STATUS);
        if (s & ST_BSY) continue;
        if (s & (ST_ERR | ST_DF)) return -1;
        if (s & ST_DRQ) return 0;
    }
    return -2;
}

int ata_init(void)
{
    ata_present = 0;
    if (pin(ATA_STATUS) == 0xFF) return -1;                  // floating bus: no controller at all
    pout(ATA_CTRL, 0x02);                                    // nIEN: we poll, no IRQ14
    pout(ATA_DRIVE, 0xA0);                                   // select master
    delay400ns();
    pout(ATA_COUNT, 0); pout(ATA_LBA0, 0); pout(ATA_LBA1, 0); pout(ATA_LBA2, 0);
    pout(ATA_STATUS, 0xEC);                                  // IDENTIFY
    if (pin(ATA_STATUS) == 0) return -1;                     // no drive
    for (int i = 0; i < 2000000 && (pin(ATA_STATUS) & ST_BSY); i++) ;
    if (pin(ATA_LBA1) || pin(ATA_LBA2)) return -2;           // ATAPI / SATA signature: not a plain ATA disk
    if (wait_drq() < 0) return -3;

    uint16_t id[256];
    insw(ATA_DATA, id, 256);
    ata_sectors = (uint32_t)id[60] | ((uint32_t)id[61] << 16);

    char model[41];
    for (int i = 0; i < 20; i++) { model[2 * i] = id[27 + i] >> 8; model[2 * i + 1] = id[27 + i] & 0xFF; }
    model[40] = 0;
    for (int i = 39; i >= 0 && model[i] == ' '; i--) model[i] = 0;

    ata_present = 1;
    print("ATA: %s, %u sectors (%u MiB)\n", model, ata_sectors, ata_sectors / 2048);
    return 0;
}

uint32_t ata_sector_count(void) { return ata_sectors; }

int ata_read(uint32_t lba, uint32_t count, void *buf)
{
    if (!ata_present || lba > ata_sectors || count > ata_sectors - lba) return -1;
    uint8_t *p = buf;
    while (count) {
        uint32_t n = count > 255 ? 255 : count;              // the count register is 8 bits; avoid the "0 = 256" case
        if (wait_idle() < 0) return -1;
        pout(ATA_DRIVE, 0xE0 | ((lba >> 24) & 0x0F));        // master, LBA mode
        pout(ATA_COUNT, n);
        pout(ATA_LBA0, lba & 0xFF);
        pout(ATA_LBA1, (lba >> 8) & 0xFF);
        pout(ATA_LBA2, (lba >> 16) & 0xFF);
        pout(ATA_STATUS, 0x20);                              // READ SECTORS
        for (uint32_t s = 0; s < n; s++) {
            delay400ns();
            if (wait_drq() < 0) return -1;
            insw(ATA_DATA, p, 256);
            p += 512;
        }
        lba += n; count -= n;
    }
    return 0;
}

int ata_write(uint32_t lba, uint32_t count, const void *buf)
{
    if (!ata_present || lba > ata_sectors || count > ata_sectors - lba) return -1;
    const uint8_t *p = buf;
    while (count) {
        uint32_t n = count > 255 ? 255 : count;
        if (wait_idle() < 0) return -1;
        pout(ATA_DRIVE, 0xE0 | ((lba >> 24) & 0x0F));
        pout(ATA_COUNT, n);
        pout(ATA_LBA0, lba & 0xFF);
        pout(ATA_LBA1, (lba >> 8) & 0xFF);
        pout(ATA_LBA2, (lba >> 16) & 0xFF);
        pout(ATA_STATUS, 0x30);                              // WRITE SECTORS
        for (uint32_t s = 0; s < n; s++) {
            delay400ns();
            if (wait_drq() < 0) return -1;
            outsw(ATA_DATA, p, 256);
            p += 512;
        }
        if (wait_idle() < 0) return -1;
        lba += n; count -= n;
    }
    return 0;
}