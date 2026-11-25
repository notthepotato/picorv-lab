/*
 * config.h - things you are expected to change.
 *
 * Wi-Fi: the Pico first tries to join WIFI_SSID. If that fails (or WIFI_SSID
 * is empty) it starts its own hotspot instead, and you browse to
 * http://192.168.4.1 after joining that network.
 *
 * You can also pass these on the CMake command line, e.g.
 *   -DWIFI_SSID="MyWifi" -DWIFI_PASSWORD="secret"
 * (the VS Code Pico extension lets you add those under CMake configure args).
 */
#ifndef PICORV_CONFIG_H
#define PICORV_CONFIG_H

/* Private credentials, if you made src/wifi_secrets.h (see the .example) */
#if defined(__has_include)
#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"
#endif
#endif

/* ---- home Wi-Fi --------------------------------------------------------- */
#ifndef WIFI_SSID
#define WIFI_SSID           ""          /* leave empty to always use the hotspot */
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD       ""
#endif
#define WIFI_COUNTRY        CYW43_COUNTRY_USA
#define WIFI_CONNECT_TIMEOUT_MS 20000   /* then fall back to the hotspot */

/* ---- fallback hotspot --------------------------------------------------- */
#define AP_SSID             "PicoRV-Lab"
#define AP_PASSWORD         "riscvlab"  /* WPA2: 8..63 characters */

/* Name for http://<HOSTNAME>.local (mDNS; works on iPhone/Mac/Windows 10+) */
#define HOSTNAME            "picorv"

/* ---- sandbox limits ----------------------------------------------------- */
/* Default run time limit in ms (the web UI can change it; 0 = no limit). */
#define DEFAULT_TIME_LIMIT_MS   10000

/* GPIOs your RISC-V programs may touch through the GPIO ecalls.
 * Bit n = GPn. Default: GP0-GP22 and GP26-GP28 (every header pin on the
 * Pico 2 W). GP23/24/25/29 drive the Wi-Fi chip and are never allowed. */
#define USER_GPIO_MASK      0x1C7FFFFFu

#endif
