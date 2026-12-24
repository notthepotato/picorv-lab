/*
 * wifi.c - join home Wi-Fi, or fall back to our own hotspot.
 */
#include <stdio.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "lwip/apps/mdns.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"

#include "config.h"
#include "dhcpd.h"
#include "wifi.h"

static net_mode_t mode = NET_DOWN;
static uint64_t   t_start_us, t_down_us, t_join_us;
static bool       mdns_started;
static struct netif *mdns_netif;
static char       ip_str[20] = "-";
static bool       status_led_owned = true;

net_mode_t  wifi_mode(void) { return mode; }
const char *wifi_ip(void) { return ip_str; }
const char *wifi_ssid(void) { return mode == NET_AP ? AP_SSID : WIFI_SSID; }
void wifi_release_led(void) { status_led_owned = false; }

static void mdns_on(struct netif *nif) {
#if LWIP_MDNS_RESPONDER
    if (!mdns_started) { mdns_resp_init(); mdns_started = true; }
    if (mdns_netif == nif) return;
    if (mdns_netif) mdns_resp_remove_netif(mdns_netif);
    mdns_resp_add_netif(nif, HOSTNAME);
    mdns_netif = nif;
#else
    (void)nif;
#endif
}

static void start_ap(const char *why) {
    printf("[wifi] %s -> starting hotspot \"%s\"\n", why, AP_SSID);
#if LWIP_MDNS_RESPONDER
    if (mdns_netif) { mdns_resp_remove_netif(mdns_netif); mdns_netif = NULL; }
#endif
    cyw43_arch_disable_sta_mode();
    cyw43_arch_enable_ap_mode(AP_SSID, AP_PASSWORD, CYW43_AUTH_WPA2_AES_PSK);
    struct netif *nif = &cyw43_state.netif[CYW43_ITF_AP];
    ip4_addr_t ip, mask;
    ip4_addr_set_u32(&ip, PP_HTONL(CYW43_DEFAULT_IP_AP_ADDRESS));
    ip4_addr_set_u32(&mask, PP_HTONL(CYW43_DEFAULT_IP_MASK));
    dhcpd_start(nif, &ip, &mask);
    mdns_on(nif);
    snprintf(ip_str, sizeof ip_str, "%s", ip4addr_ntoa(&ip));
    mode = NET_AP;
    printf("[wifi] hotspot up: join \"%s\" (password \"%s\"), then open http://%s\n",
           AP_SSID, AP_PASSWORD, ip_str);
}

static bool join(void) {
    const char *pw = WIFI_PASSWORD[0] ? WIFI_PASSWORD : NULL;
    uint32_t auth = pw ? CYW43_AUTH_WPA2_AES_PSK : CYW43_AUTH_OPEN;
    t_join_us = time_us_64();
    return cyw43_arch_wifi_connect_async(WIFI_SSID, pw, auth) == 0;
}

static void start_sta(void) {
    cyw43_arch_enable_sta_mode();
    netif_set_hostname(&cyw43_state.netif[CYW43_ITF_STA], HOSTNAME);
    printf("[wifi] joining \"%s\"...\n", WIFI_SSID);
    if (!join()) {
        start_ap("could not start connecting");
        return;
    }
    mode = NET_CONNECTING;
    t_start_us = time_us_64();
}

bool wifi_start(void) {
    if (cyw43_arch_init_with_country(WIFI_COUNTRY)) {
        printf("[wifi] cyw43 init failed\n");
        return false;
    }
    if (WIFI_SSID[0]) start_sta();
    else start_ap("no WIFI_SSID configured");
    return true;
}

void wifi_poll(void) {
    uint64_t now = time_us_64();
    if (mode == NET_CONNECTING) {
        if (status_led_owned) cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, (now / 250000u) & 1u);
        int st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (st == CYW43_LINK_UP) {
            struct netif *nif = &cyw43_state.netif[CYW43_ITF_STA];
            snprintf(ip_str, sizeof ip_str, "%s", ip4addr_ntoa(netif_ip4_addr(nif)));
            mode = NET_STA;
            mdns_on(nif);
            if (status_led_owned) cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
            printf("[wifi] connected: open http://%s  or  http://%s.local\n", ip_str, HOSTNAME);
        } else if (st == CYW43_LINK_BADAUTH) {
            start_ap("wrong Wi-Fi password");
        } else if (now - t_start_us > (uint64_t)WIFI_CONNECT_TIMEOUT_MS * 1000u) {
            start_ap(st == CYW43_LINK_NONET ? "network not found" : "could not connect");
        } else if ((st == CYW43_LINK_NONET || st == CYW43_LINK_FAIL) && now - t_join_us > 1000000u) {
            /* One scan easily misses a network: look again until the time is up. */
            if (!join()) start_ap("could not start connecting");
        }
    } else if (mode == NET_STA) {
        int st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (st == CYW43_LINK_UP) {
            t_down_us = 0;
        } else {
            if (!t_down_us) t_down_us = now;
            if (now - t_down_us > 10000000u) {   /* lost it for 10 s: reconnect */
                printf("[wifi] connection lost, reconnecting\n");
                t_down_us = 0;
                start_sta();
            }
        }
    }
}
