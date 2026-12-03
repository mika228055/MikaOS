#pragma once
#include "common.h"
#include "net/netdev.h"

#define SOCK_RXQ 16

struct dgram { uint32_t src_ip; uint16_t src_port, len; uint8_t data[1472]; };

struct tcb;
struct socket {
    int kind;                              // 1 = UDP, 2 = TCP
    uint16_t lport, rport;
    uint32_t laddr, raddr;
    int connected, err;
    struct usock *un;
    struct dgram *q;                       // UDP only: receive queue, allocated on creation
    int qhead, qcount;
    struct tcb *tcp;                       // TCP only
    struct socket *next; 
};

struct socket *udp_socket_new(void);
int  udp_bind(struct socket *s, uint32_t addr, uint16_t port);      // port 0 = pick an ephemeral port
int  udp_sendto(struct socket *s, uint32_t dst, uint16_t dport, const void *data, uint32_t len);   // bytes sent, or -errno
int  udp_recv(struct socket *s, void *buf, uint32_t n, uint32_t *src, uint16_t *sport, int nonblock);
int  udp_recv_wait(struct socket *s, void *buf, uint32_t n, uint32_t *src, uint16_t *sport, uint32_t waits);   // works at boot too
void udp_close(struct socket *s);
void udp_input(struct netdev *d, uint32_t src, uint32_t dst, const uint8_t *p, uint32_t len);
struct socket *tcp_socket_new(void);
int  tcp_bind(struct socket *s, uint32_t addr, uint16_t port);
int  tcp_connect(struct socket *s, uint32_t ip, uint16_t port, int nonblock);
int  tcp_send(struct socket *s, const void *buf, uint32_t n, int nonblock, int nosignal);
int  tcp_recv(struct socket *s, void *buf, uint32_t n, int nonblock);
int  tcp_shutdown_wr(struct socket *s);
void tcp_close(struct socket *s);
uint32_t tcp_poll_mask(struct socket *s);
int  tcp_take_error(struct socket *s);
uint32_t tcp_rcv_avail(struct socket *s);
void tcp_addrs(struct socket *s, uint32_t *la, uint16_t *lp, uint32_t *ra, uint16_t *rp);
void tcp_input(struct netdev *d, uint32_t src, uint32_t dst, const uint8_t *src_mac, const uint8_t *p, uint32_t len);
void tcp_tick(void);
struct usock;
struct superblock;
struct socket *unix_socket_new(void);
int  unix_bind_fs(struct socket *s, const struct superblock *sb, uint32_t ino, const char *path);
int  unix_bind_abstract(struct socket *s, const char *name, uint32_t len);
int  unix_listen(struct socket *s, int backlog);
int  unix_connect_fs(struct socket *c, const struct superblock *sb, uint32_t ino, int nonblock);
int  unix_connect_abstract(struct socket *c, const char *name, uint32_t len, int nonblock);
struct socket *unix_accept(struct socket *l, int nonblock, int *err);
int  unix_send(struct socket *s, const void *buf, uint32_t n, int nonblock, int nosignal);
int  unix_recv(struct socket *s, void *buf, uint32_t n, int nonblock);
int  unix_shutdown(struct socket *s, int how);
int  unix_pair(struct socket **a, struct socket **b);
void unix_close(struct socket *s);
uint32_t unix_poll_mask(struct socket *s);
uint32_t unix_rcv_avail(struct socket *s);
uint32_t unix_get_name(struct socket *s, int want_peer, char *out);
int  unix_connected(struct socket *s);
int  unix_is_listening(struct socket *s);
void unix_peer_pid(struct socket *s, uint32_t *pid);

struct socket *netlink_socket_new(void);
int netlink_bind(struct socket *s, uint32_t pid);
uint32_t netlink_pid(struct socket *s);
uint32_t netlink_poll(struct socket *s);
int netlink_send(struct socket *s, const void *buf, uint32_t n);
int netlink_recv(struct socket *s, void *buf, uint32_t n);