#include "net/rtl8139.h"
#include "pci.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "idt/idt.h"
#include "ioport.h"
#include "net/netdev.h"
#include "term/term.h"

#define R_IDR0     0x00        // MAC address, 6 bytes
#define R_MAR0     0x08        // multicast hash filter, 8 bytes
#define R_TSD0     0x10        // transmit status of descriptor 0..3 (+4 each)
#define R_TSAD0    0x20        // transmit start address of descriptor 0..3 (+4 each)
#define R_RBSTART  0x30        // receive buffer physical address
#define R_CR       0x37
#define R_CAPR     0x38        // read pointer (software writes offset - 16)
#define R_IMR      0x3C
#define R_ISR      0x3E
#define R_TCR      0x40
#define R_RCR      0x44
#define R_CONFIG1  0x52
#define R_MSR      0x58

#define CR_BUFE    0x01        // receive buffer empty
#define CR_TE      0x04
#define CR_RE      0x08
#define CR_RST     0x10

#define ISR_ROK    0x01
#define ISR_RER    0x02
#define ISR_TOK    0x04
#define ISR_RXOVW  0x10
#define ISR_FOVW   0x40

#define RX_RING    32768
#define RX_PAGES   9           // 8192 + 16 + 1500 (WRAP slack) fits in 12 KiB
#define TX_SLOT    2048
#define TX_PAGES   2           // four 2 KiB transmit buffers

static uint16_t io;
static uint32_t rx_phys, tx_phys;
static uint8_t *rx_buf, *tx_buf;
static uint32_t rx_off, tx_cur;
static int tx_used[4];
static struct netdev dev;

static void kcopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void kzero(void *d, uint32_t n)                { uint8_t *a = d; while (n--) *a++ = 0; }

static void rx_start(void)                       // (re)arm the receiver from a clean state
{
    rx_off = 0;
    pio_outl(io + R_RBSTART, rx_phys);
    pio_outb(io + R_CR, CR_RE | CR_TE);
    pio_outl(io + R_RCR, 0x1000 | 0x8E);                  // WRAP | accept broadcast, multicast, our MAC. Use 0x8F to sniff everything
    pio_outw(io + R_CAPR, 0xFFF0);               // read pointer = offset 0 (the register holds offset - 16)
}

static void rx_poll(struct netdev *d)
{
    for (int budget = 0; budget < 64 && !(pio_inb(io + R_CR) & CR_BUFE); budget++) {
        uint8_t *hdr = rx_buf + rx_off;
        uint16_t status = *(uint16_t *)hdr;
        uint16_t len    = *(uint16_t *)(hdr + 2);               // includes the 4-byte CRC

        if (!(status & 0x0001) || len < 8 || len > 1536) {      // not a good packet, or the ring is out of sync: start over
            //print("rtl8139: bad rx header (status %X len %u), resetting receiver\n", status, len);
            pio_outb(io + R_CR, CR_TE);
            rx_start();
            return;
        }
        net_rx(d, hdr + 4, len - 4);

        rx_off = (rx_off + len + 4 + 3) & ~3u;                  // header + payload, dword aligned
        if (rx_off >= RX_RING) rx_off -= RX_RING;
        pio_outw(io + R_CAPR, (uint16_t)(rx_off - 16));
    }
}

static int rtl_send(struct netdev *d, const void *frame, uint32_t len)
{
    if (len == 0 || len > 1792) return -1;
    uint32_t i = tx_cur;
    if (tx_used[i]) {                                           // wait until the card is done with this buffer (OWN bit)
        int t;
        for (t = 0; t < 1000000 && !(pio_inl(io + R_TSD0 + 4 * i) & (1u << 13)); t++) ;
        if (t == 1000000) return -1;
    }
    uint8_t *buf = tx_buf + i * TX_SLOT;
    kcopy(buf, frame, len);
    if (len < 60) { kzero(buf + len, 60 - len); len = 60; }     // Ethernet minimum (without CRC)

    pio_outl(io + R_TSAD0 + 4 * i, tx_phys + i * TX_SLOT);      // physical address of the frame
    pio_outl(io + R_TSD0 + 4 * i, len);                         // writing the length starts the transmission
    tx_used[i] = 1;
    tx_cur = (i + 1) & 3;
    d->tx_frames++;
    d->tx_bytes += len;
    return 0;
}

static void rtl_irq(struct regs *r)
{
    (void)r;
    uint16_t isr = pio_inw(io + R_ISR);
    pio_outw(io + R_ISR, isr);                                  // acknowledge: write the bits back
    if (isr & (ISR_RXOVW | ISR_FOVW)) { pio_outb(io + R_CR, CR_TE); rx_start(); }
    if (isr & (ISR_ROK | ISR_RER)) rx_poll(&dev);
}

int rtl8139_init(void)
{
    struct pci_dev *p = pci_find(0x10EC, 0x8139);
    if (!p) { print("rtl8139: no card found\n"); return -1; }
    if (!(p->bar[0] & 1)) { print("rtl8139: BAR0 is not an I/O range\n"); return -1; }
    io = (uint16_t)(p->bar[0] & ~3u);
    pci_enable_busmaster(p);

    pio_outb(io + R_CONFIG1, 0x00);                             // power on
    pio_outb(io + R_CR, CR_RST);                                // software reset
    int t;
    for (t = 0; t < 1000000 && (pio_inb(io + R_CR) & CR_RST); t++) ;
    if (t == 1000000) { print("rtl8139: reset timed out\n"); return -1; }

    for (int i = 0; i < 6; i++) dev.mac[i] = pio_inb(io + R_IDR0 + i);      // <- the MAC address

    rx_phys = pmm_alloc_contiguous(RX_PAGES);                   // DMA buffers must be physically contiguous
    tx_phys = pmm_alloc_contiguous(TX_PAGES);
    if (!rx_phys || !tx_phys) { print("rtl8139: out of DMA memory\n"); return -1; }
    rx_buf = P2V(rx_phys);
    tx_buf = P2V(tx_phys);
    kzero(rx_buf, RX_PAGES * PAGE_SIZE);
    kzero(tx_buf, TX_PAGES * PAGE_SIZE);

        if (rx_phys >= ((uint32_t)DIRECT_MAP_MB << 20) || tx_phys >= ((uint32_t)DIRECT_MAP_MB << 20))
        print("rtl8139: DMA buffer in highmem! rx=%X tx=%X\n", rx_phys, tx_phys);

    pio_outl(io + R_RBSTART, rx_phys);
    pio_outb(io + R_CR, CR_RE | CR_TE);                         // enable first, then configure (the chip insists on this order)
    pio_outl(io + R_RCR, 0x8E);
    pio_outl(io + R_TCR, (3u << 24) | (7u << 8));               // normal interframe gap, unlimited DMA burst
    pio_outl(io + R_MAR0, 0xFFFFFFFF);
    pio_outl(io + R_MAR0 + 4, 0xFFFFFFFF);
    pio_outw(io + R_CAPR, 0xFFF0);
    pio_outw(io + R_IMR, ISR_ROK | ISR_TOK | ISR_RXOVW);

    dev.name[0] = 'e'; dev.name[1] = 't'; dev.name[2] = 'h'; dev.name[3] = '0'; dev.name[4] = 0;
    dev.send = rtl_send;
    dev.poll = rx_poll;
    net_register(&dev);

    uint8_t irq = p->irq;
    if (irq && irq < 16) {                                      // the PCI "interrupt line" tells us which PIC input to use
        isr_register(32 + irq, rtl_irq);
        pic_unmask(irq);
    }

    char mac[18];
    net_fmt_mac(mac, dev.mac);
    print("rtl8139: io=%X irq=%u mac=%s link=%s\n", io, irq, mac, (pio_inb(io + R_MSR) & 0x04) ? "down" : "up");
    return 0;
}