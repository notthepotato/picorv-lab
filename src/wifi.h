#ifndef PICORV_WIFI_H
#define PICORV_WIFI_H
#include <stdbool.h>

typedef enum { NET_DOWN = 0, NET_CONNECTING, NET_STA, NET_AP } net_mode_t;

bool        wifi_start(void);
void        wifi_poll(void);
net_mode_t  wifi_mode(void);
const char *wifi_ip(void);
const char *wifi_ssid(void);
void        wifi_release_led(void);   /* user program took over the LED */

#endif
