#pragma once
#include "common.h"
struct pci_dev {
    uint8_t  bus, slot, func;
    uint16_t vendor, device;
    uint8_t  class_code, subclass, prog_if, irq;
    uint32_t bar[6];
};

int      pci_init(void);                                       // scan, print what's found; returns the device count
struct pci_dev *pci_find(uint16_t vendor, uint16_t device);
uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
uint8_t  pci_read8 (uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
void     pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v);
void     pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint16_t v);
void     pci_enable_busmaster(struct pci_dev *d);              // I/O space + memory space + DMA