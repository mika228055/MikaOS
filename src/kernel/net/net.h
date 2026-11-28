#pragma once
#include "net/netdev.h"

/* byte order: x86 is little endian, the network is big endian */
static inline uint16_t htons(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
static inline uint16_t ntohs(uint16_t v) { return htons(v); }
static inline uint32_t htonl(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); }
static inline uint32_t ntohl(uint32_t v) { return htonl(v); }

/* IPv4 addresses are kept in host byte order inside the kernel */
#define IP4(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define IPF(ip) (((ip) >> 24) & 255), (((ip) >> 16) & 255), (((ip) >> 8) & 255), ((ip) & 255)     // for print("%u.%u.%u.%u", IPF(x))
static inline uint32_t get_ip(const uint8_t *p) { return IP4(p[0], p[1], p[2], p[3]); }
static inline void     put_ip(uint8_t *p, uint32_t ip) { p[0] = ip >> 24; p[1] = ip >> 16; p[2] = ip >> 8; p[3] = ip; }

static inline void ncopy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static inline void nzero(void *d, uint32_t n)                { uint8_t *a = d; while (n--) *a++ = 0; }
static inline int  nmemeq(const void *a, const void *b, uint32_t n) { const uint8_t *x = a, *y = b; while (n--) if (*x++ != *y++) return 0; return 1; }

struct netcfg { uint32_t ip, mask, gw, dns; };
extern struct netcfg netcfg;

struct eth_hdr  { uint8_t dst[6], src[6]; uint16_t type; } __attribute__((packed));
struct arp_pkt  { uint16_t htype, ptype; uint8_t hlen, plen; uint16_t oper; uint8_t sha[6], spa[4], tha[6], tpa[4]; } __attribute__((packed));
struct ip_hdr   { uint8_t vhl, tos; uint16_t len, id, frag; uint8_t ttl, proto; uint16_t csum; uint8_t src[4], dst[4]; } __attribute__((packed));
struct icmp_hdr { uint8_t type, code; uint16_t csum, id, seq; } __attribute__((packed));
_Static_assert(sizeof(struct eth_hdr) == 14 && sizeof(struct arp_pkt) == 28 &&
               sizeof(struct ip_hdr) == 20 && sizeof(struct icmp_hdr) == 8, "wire format sizes");

struct net_stats { uint32_t arp_rx, arp_tx, ip_rx, ip_bad, ip_other, icmp_echo_in, icmp_reply_in; };
extern struct net_stats netstat;
extern int net_verbose;

uint16_t net_checksum(const void *data, uint32_t len);      // value to store in a header field (already complemented, network order)
void net_init(void);
void net_wait(struct netdev *d);                            // sleep one tick (process context) or poll the card (boot)
void net_boot_test(void);
void net_stats_dump(void);

void eth_input(struct netdev *d, const uint8_t *frame, uint32_t len);
int  eth_send(struct netdev *d, const uint8_t *dst, uint16_t type, const void *payload, uint32_t len);

void arp_input(struct netdev *d, const uint8_t *p, uint32_t len);
void arp_learn(uint32_t ip, const uint8_t *mac);
int  arp_lookup(uint32_t ip, uint8_t *mac);                 // 1 = found in the cache
int  arp_resolve(struct netdev *d, uint32_t ip, uint8_t *mac);   // blocking: asks the network, up to ~1 s
void arp_dump(void);

void ip_input(struct netdev *d, const uint8_t *p, uint32_t len, const uint8_t *src_mac);
int  ip_route(struct netdev *d, uint32_t dst, uint8_t *mac_out); // next-hop MAC (resolves ARP), 0 = ok
int  ip_output(struct netdev *d, uint32_t dst, const uint8_t *dst_mac, uint8_t proto, const void *payload, uint32_t len);

void icmp_input(struct netdev *d, uint32_t src, uint8_t ttl, const uint8_t *src_mac, const uint8_t *p, uint32_t len);
int  net_ping(uint32_t dst, uint32_t timeout_ticks, uint32_t *ttl_out);   // round trip in microseconds, or -errno
static inline uint32_t rdtsc32(void) { uint32_t lo; asm volatile("rdtsc" : "=a"(lo) : : "edx"); return lo; }
int dhcp_configure(struct netdev *d);