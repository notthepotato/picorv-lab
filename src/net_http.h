/*
 * net_http.h - tiny HTTP server (serves the web app) + one WebSocket.
 * lwIP raw API, poll mode: everything runs from the main loop.
 */
#ifndef PICORV_NET_HTTP_H
#define PICORV_NET_HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WS_OP_TEXT   1
#define WS_OP_BINARY 2

void   http_init(void);
void   http_poll(void);

bool   ws_connected(void);
size_t ws_send_space(void);                 /* bytes of payload that fit now */
bool   ws_send(int opcode, const void *data, size_t len);   /* false: no room */
void   ws_close(uint16_t code, const char *reason);

/* Implemented by app.c */
void app_ws_open(void);
void app_ws_message(const uint8_t *data, size_t len, bool binary);
void app_ws_closed(void);

#endif
