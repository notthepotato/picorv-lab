#ifndef PICORV_DHCPD_H
#define PICORV_DHCPD_H
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"

void dhcpd_start(struct netif *netif, const ip4_addr_t *ip, const ip4_addr_t *mask);
void dhcpd_stop(void);

#endif
