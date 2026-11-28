#pragma once
#include "common.h"

struct netdev {
    char     name[8];
    uint8_t  mac[6];
    int      (*send)(struct netdev *dev, const void *frame, uint32_t len);   // 0 = queued/sent
    void     (*poll)(struct netdev *dev);                                    // drain received frames (used before interrupts are on)
    uint32_t rx_frames, tx_frames, rx_bytes, tx_bytes;
};

void net_register(struct netdev *dev);
struct netdev *net_default(void);
void net_rx(struct netdev *dev, const uint8_t *frame, uint32_t len);         // drivers call this for every received frame
void net_fmt_mac(char *out, const uint8_t *mac);                             // out: at least 18 bytes
void net_arp_selftest(void);             