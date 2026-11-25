/*
 * PicoRV Lab - practice RISC-V assembly on the real Hazard3 core of a
 * Raspberry Pi Pico 2 W, from a Venus-style web page.
 *
 *   core 0 (Arm Cortex-M33): Wi-Fi, web server, and the "debugger"
 *   core 1 (RISC-V Hazard3): runs your program, sandboxed in user mode
 *
 * Open the page at http://picorv.local or the IP printed on USB serial.
 */
#include <stdio.h>

#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

#include "config.h"
#include "net_http.h"
#include "rv_core1.h"
#include "wifi.h"

void app_poll(void);

static bool net_ok;

void board_led_set(bool on) {
    wifi_release_led();     /* the user's program owns the LED from now on */
    if (net_ok) cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
}

int main(void) {
    stdio_init_all();
    /* give a USB serial monitor a moment to attach so the first lines aren't lost */
    for (int i = 0; i < 20 && !stdio_usb_connected(); i++) sleep_ms(100);
    printf("\n=== PicoRV Lab ===\n");

    /* Core 1 first: it doesn't need the network, and errors show up early. */
    rvc_init();

    net_ok = wifi_start();
    if (net_ok) http_init();
    else printf("Wi-Fi chip failed to start - check the board is a Pico 2 W.\n");

    for (;;) {
        if (net_ok) cyw43_arch_poll();  /* Wi-Fi driver + lwIP timers and callbacks */
        rvc_poll();             /* core 1 events, ecalls, watchdog          */
        app_poll();             /* push console/state to the browser        */
        http_poll();
        wifi_poll();
    }
}
