#include "net/net.h"

void eth_input(struct netdev *d, const uint8_t *f, uint32_t len)
{
    if (len < sizeof(struct eth_hdr)) return;
    const struct eth_hdr *eh = (const struct eth_hdr *)f;
    const uint8_t *payload = f + sizeof *eh;
    uint32_t plen = len - sizeof *eh;

    switch (ntohs(eh->type)) {
    case 0x0806: arp_input(d, payload, plen); break;
    case 0x0800: ip_input(d, payload, plen, eh->src); break;
    default: break;                                                   // IPv6 etc.: ignored
    }
}

int eth_send(struct netdev *d, const uint8_t *dst, uint16_t type, const void *payload, uint32_t len)
{
    uint8_t frame[1514];
    if (len > 1500) return -1;
    struct eth_hdr *eh = (struct eth_hdr *)frame;
    ncopy(eh->dst, dst, 6);
    ncopy(eh->src, d->mac, 6);
    eh->type = htons(type);
    ncopy(frame + sizeof *eh, payload, len);
    return d->send(d, frame, sizeof *eh + len);
}