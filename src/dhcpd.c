/*
 * dhcpd.c - minimal DHCP server for hotspot mode (hands out 192.168.4.16+).
 * Just enough DHCP for phones and laptops: DISCOVER->OFFER, REQUEST->ACK.
 */
#include <string.h>

#include "pico/stdlib.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"

#include "dhcpd.h"

#define PORT_SERVER   67
#define PORT_CLIENT   68
#define FIRST_HOST    16
#define MAX_LEASES    8
#define LEASE_SECS    (24u * 3600u)

#define OPT_PAD        0
#define OPT_MASK       1
#define OPT_ROUTER     3
#define OPT_DNS        6
#define OPT_REQ_IP     50
#define OPT_LEASE      51
#define OPT_MSG_TYPE   53
#define OPT_SERVER_ID  54
#define OPT_END        255

#define DISCOVER 1
#define OFFER    2
#define REQUEST  3
#define DECLINE  4
#define ACK      5
#define NAK      6
#define RELEASE  7

typedef struct __attribute__((packed)) {
    uint8_t  op, htype, hlen, hops;
    uint32_t xid;
    uint16_t secs, flags;
    uint8_t  ciaddr[4], yiaddr[4], siaddr[4], giaddr[4];
    uint8_t  chaddr[16];
    uint8_t  sname[64];
    uint8_t  file[128];
    uint8_t  options[312];
} dhcp_msg_t;

static struct udp_pcb *pcb;
static struct netif *srv_netif;
static uint8_t srv_ip[4], srv_mask[4];
static struct { uint8_t mac[6]; uint32_t expiry_s; } leases[MAX_LEASES];

static uint32_t now_s(void) { return to_ms_since_boot(get_absolute_time()) / 1000u; }

static const uint8_t *find_opt(const uint8_t *o, size_t len, uint8_t code) {
    size_t i = 4;   /* skip magic cookie */
    while (i < len) {
        uint8_t c = o[i];
        if (c == OPT_END) break;
        if (c == OPT_PAD) { i++; continue; }
        if (i + 1 >= len) break;
        uint8_t l = o[i + 1];
        if (i + 2 + l > len) break;
        if (c == code) return &o[i];
        i += 2u + l;
    }
    return NULL;
}

static uint8_t *put_opt(uint8_t *p, uint8_t code, uint8_t len, const void *val) {
    *p++ = code;
    *p++ = len;
    memcpy(p, val, len);
    return p + len;
}

static int lease_for(const uint8_t *mac, bool create) {
    uint32_t t = now_s();
    for (int i = 0; i < MAX_LEASES; i++)
        if (memcmp(leases[i].mac, mac, 6) == 0) return i;
    if (!create) return -1;
    for (int i = 0; i < MAX_LEASES; i++) {
        bool empty = true;
        for (int k = 0; k < 6; k++) if (leases[i].mac[k]) empty = false;
        if (empty || (int32_t)(t - leases[i].expiry_s) > 0) {
            memcpy(leases[i].mac, mac, 6);
            leases[i].expiry_s = t + 60;    /* short until ACKed */
            return i;
        }
    }
    return -1;
}

static void reply(const dhcp_msg_t *req, uint8_t type, int lease) {
    dhcp_msg_t m;
    memset(&m, 0, sizeof m);
    m.op = 2;
    m.htype = req->htype;
    m.hlen = req->hlen;
    m.xid = req->xid;
    m.flags = req->flags;
    memcpy(m.chaddr, req->chaddr, sizeof m.chaddr);
    memcpy(m.siaddr, srv_ip, 4);
    if (lease >= 0) {
        memcpy(m.yiaddr, srv_ip, 3);
        m.yiaddr[3] = (uint8_t)(FIRST_HOST + lease);
    }
    uint8_t *o = m.options;
    *o++ = 99; *o++ = 130; *o++ = 83; *o++ = 99;    /* magic cookie */
    o = put_opt(o, OPT_MSG_TYPE, 1, &type);
    o = put_opt(o, OPT_SERVER_ID, 4, srv_ip);
    if (type != NAK) {
        uint32_t lt = lwip_htonl(LEASE_SECS);
        o = put_opt(o, OPT_MASK, 4, srv_mask);
        o = put_opt(o, OPT_ROUTER, 4, srv_ip);
        o = put_opt(o, OPT_DNS, 4, srv_ip);
        o = put_opt(o, OPT_LEASE, 4, &lt);
    }
    *o++ = OPT_END;
    size_t len = (size_t)(o - (uint8_t *)&m);
    if (len < 300) len = 300;   /* some clients want a BOOTP-sized packet */

    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!p) return;
    pbuf_take(p, &m, (u16_t)len);
    udp_sendto_if(pcb, p, IP_ADDR_BROADCAST, PORT_CLIENT, srv_netif);
    pbuf_free(p);
}

static void on_recv(void *arg, struct udp_pcb *upcb, struct pbuf *p,
                    const ip_addr_t *addr, u16_t port) {
    (void)arg; (void)upcb; (void)addr; (void)port;
    dhcp_msg_t m;
    memset(&m, 0, sizeof m);
    size_t len = pbuf_copy_partial(p, &m, sizeof m, 0);
    pbuf_free(p);
    if (len < 240 + 4 || m.op != 1 || m.hlen != 6) return;
    size_t olen = len - 236;
    if (m.options[0] != 99 || m.options[1] != 130 || m.options[2] != 83 || m.options[3] != 99) return;
    const uint8_t *t = find_opt(m.options, olen, OPT_MSG_TYPE);
    if (!t || t[1] != 1) return;

    switch (t[2]) {
    case DISCOVER: {
        int l = lease_for(m.chaddr, true);
        if (l >= 0) reply(&m, OFFER, l);
        break;
    }
    case REQUEST: {
        int l = lease_for(m.chaddr, true);
        if (l < 0) return;
        const uint8_t *rq = find_opt(m.options, olen, OPT_REQ_IP);
        const uint8_t *want = rq && rq[1] == 4 ? rq + 2 : m.ciaddr;
        uint8_t mine[4] = {srv_ip[0], srv_ip[1], srv_ip[2], (uint8_t)(FIRST_HOST + l)};
        if (memcmp(want, mine, 4) != 0) { reply(&m, NAK, -1); return; }
        leases[l].expiry_s = now_s() + LEASE_SECS;
        reply(&m, ACK, l);
        break;
    }
    case RELEASE: case DECLINE: {
        int l = lease_for(m.chaddr, false);
        if (l >= 0) memset(&leases[l], 0, sizeof leases[l]);
        break;
    }
    default:
        break;
    }
}

void dhcpd_start(struct netif *netif, const ip4_addr_t *ip, const ip4_addr_t *mask) {
    if (pcb) return;
    srv_netif = netif;
    uint32_t a = ip4_addr_get_u32(ip), m = ip4_addr_get_u32(mask);
    memcpy(srv_ip, &a, 4);      /* network byte order already */
    memcpy(srv_mask, &m, 4);
    memset(leases, 0, sizeof leases);
    pcb = udp_new();
    if (!pcb) return;
    ip_set_option(pcb, SOF_BROADCAST);
    udp_bind_netif(pcb, netif);
    if (udp_bind(pcb, IP_ANY_TYPE, PORT_SERVER) != ERR_OK) { udp_remove(pcb); pcb = NULL; return; }
    udp_recv(pcb, on_recv, NULL);
}

void dhcpd_stop(void) {
    if (pcb) { udp_remove(pcb); pcb = NULL; }
}
