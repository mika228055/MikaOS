// pci.c
#include "pci.h"
#include "ioport.h"
#include "term/term.h"

#define PCI_MAX 32
static struct pci_dev devs[PCI_MAX];
static int ndev;

static uint32_t cfg_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFC);
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    pio_outl(0xCF8, cfg_addr(bus, slot, func, off));
    return pio_inl(0xCFC);
}
uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) { return (pci_read32(bus, slot, func, off) >> ((off & 2) * 8)) & 0xFFFF; }
uint8_t  pci_read8 (uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) { return (pci_read32(bus, slot, func, off) >> ((off & 3) * 8)) & 0xFF; }

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v)
{
    pio_outl(0xCF8, cfg_addr(bus, slot, func, off));
    pio_outl(0xCFC, v);
}

void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint16_t v)
{
    uint32_t old = pci_read32(bus, slot, func, off);
    uint32_t sh = (off & 2) * 8;
    pci_write32(bus, slot, func, off, (old & ~(0xFFFFu << sh)) | ((uint32_t)v << sh));
}

void pci_enable_busmaster(struct pci_dev *d)
{
    uint16_t cmd = pci_read16(d->bus, d->slot, d->func, 0x04);
    cmd |= 0x0007;                                                 // I/O space, memory space, bus master
    pci_write16(d->bus, d->slot, d->func, 0x04, cmd);
}

int pci_init(void)
{
    ndev = 0;
    for (int bus = 0; bus < 8; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            if (pci_read16(bus, slot, 0, 0) == 0xFFFF) continue;                 // nothing in this slot
            int funcs = (pci_read8(bus, slot, 0, 0x0E) & 0x80) ? 8 : 1;          // multi-function device?
            for (int f = 0; f < funcs; f++) {
                uint16_t ven = pci_read16(bus, slot, f, 0);
                if (ven == 0xFFFF || ndev >= PCI_MAX) continue;

                struct pci_dev *d = &devs[ndev++];
                d->bus = bus; d->slot = slot; d->func = f;
                d->vendor = ven;
                d->device = pci_read16(bus, slot, f, 2);
                d->class_code = pci_read8(bus, slot, f, 0x0B);
                d->subclass   = pci_read8(bus, slot, f, 0x0A);
                d->prog_if    = pci_read8(bus, slot, f, 0x09);
                d->irq        = pci_read8(bus, slot, f, 0x3C);
                for (int i = 0; i < 6; i++) d->bar[i] = pci_read32(bus, slot, f, 0x10 + 4 * i);
                print("PCI %u:%u.%u  %X:%X  class %X.%X\n", bus, slot, f, d->vendor, d->device, d->class_code, d->subclass);
            }
        }
    }
    return ndev;
}

struct pci_dev *pci_find(uint16_t vendor, uint16_t device)
{
    for (int i = 0; i < ndev; i++)
        if (devs[i].vendor == vendor && devs[i].device == device) return &devs[i];
    return 0;
}