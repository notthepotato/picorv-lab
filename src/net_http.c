/*
 * net_http.c - HTTP server for the web app plus a single WebSocket.
 *
 *   GET /        -> the whole web app (one gzipped HTML file, from flash)
 *   GET /ws      -> WebSocket used by the app (binary protocol, see app.c)
 *
 * Only one WebSocket is active at a time: opening the app in a second tab
 * takes over and the first tab is told why it was disconnected.
 */
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"

#include "net_http.h"
#include "sha1.h"
#include "web_index_gz.h"   /* generated at build time from web/index.html */

#define HTTP_PORT   80
#define MAX_CONN    8
#define REQ_MAX     2048
#define WS_RX_MAX   (56 * 1024)
#define WS_TX_SIZE  (24 * 1024)

enum { CS_FREE = 0, CS_REQ, CS_SEND, CS_WS };

typedef struct {
    struct tcp_pcb *pcb;
    uint8_t  state;
    uint16_t req_len;
    char     req[REQ_MAX];
    char     hdr[400];
    uint16_t hdr_len, hdr_sent;
    const uint8_t *body;
    uint32_t body_len, body_sent;
    uint32_t last_ms;
} conn_t;

static conn_t conns[MAX_CONN];
static struct tcp_pcb *listen_pcb;

static conn_t  *ws;
static uint8_t  ws_rx[WS_RX_MAX];
static size_t   ws_rx_len;
static uint8_t  ws_tx[WS_TX_SIZE];
static size_t   ws_tx_head, ws_tx_tail;     /* free-running counters */
static uint32_t ws_last_rx_ms;

static uint32_t now_ms(void) { return to_ms_since_boot(get_absolute_time()); }
static size_t min_sz(size_t a, size_t b) { return a < b ? a : b; }

/* ---- connection bookkeeping --------------------------------------------- */
static void conn_free(conn_t *c) {
    bool was_ws = (c == ws);
    c->pcb = NULL;
    c->state = CS_FREE;
    c->req_len = 0;
    if (was_ws) {
        ws = NULL;
        ws_rx_len = 0;
        ws_tx_head = ws_tx_tail = 0;
        app_ws_closed();
    }
}

/* Returns ERR_ABRT if the pcb had to be aborted (callbacks must return it). */
static err_t conn_close(conn_t *c) {
    struct tcp_pcb *pcb = c->pcb;
    err_t r = ERR_OK;
    if (pcb) {
        tcp_arg(pcb, NULL);
        tcp_recv(pcb, NULL);
        tcp_sent(pcb, NULL);
        tcp_err(pcb, NULL);
        tcp_poll(pcb, NULL, 0);
        if (tcp_close(pcb) != ERR_OK) { tcp_abort(pcb); r = ERR_ABRT; }
    }
    conn_free(c);
    return r;
}

/* ---- WebSocket output ---------------------------------------------------- */
static size_t tx_used(void) { return ws_tx_head - ws_tx_tail; }

static void tx_put(const void *d, size_t n) {
    const uint8_t *p = d;
    while (n) {
        size_t idx = ws_tx_head % WS_TX_SIZE;
        size_t k = min_sz(n, WS_TX_SIZE - idx);
        memcpy(ws_tx + idx, p, k);
        ws_tx_head += k; p += k; n -= k;
    }
}

static void ws_flush(void) {
    if (!ws || !ws->pcb) return;
    struct tcp_pcb *pcb = ws->pcb;
    bool wrote = false;
    while (tx_used()) {
        size_t idx = ws_tx_tail % WS_TX_SIZE;
        size_t n = min_sz(tx_used(), WS_TX_SIZE - idx);
        u16_t space = tcp_sndbuf(pcb);
        if (space == 0 || tcp_sndqueuelen(pcb) >= TCP_SND_QUEUELEN - 1) break;
        n = min_sz(n, space);
        if (tcp_write(pcb, ws_tx + idx, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        ws_tx_tail += n;
        wrote = true;
    }
    if (wrote) tcp_output(pcb);
}

bool ws_connected(void) { return ws != NULL; }

size_t ws_send_space(void) {
    if (!ws) return 0;
    size_t free = WS_TX_SIZE - tx_used();
    return free > 10 ? free - 10 : 0;
}

static bool ws_send_frame(int opcode, const void *data, size_t len) {
    if (!ws) return false;
    uint8_t h[10];
    size_t hl;
    h[0] = (uint8_t)(0x80 | (opcode & 0x0f));
    if (len < 126) { h[1] = (uint8_t)len; hl = 2; }
    else if (len < 65536) { h[1] = 126; h[2] = (uint8_t)(len >> 8); h[3] = (uint8_t)len; hl = 4; }
    else {
        h[1] = 127;
        for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)len >> (8 * (7 - i)));
        hl = 10;
    }
    if (WS_TX_SIZE - tx_used() < hl + len) return false;
    tx_put(h, hl);
    if (len) tx_put(data, len);
    ws_flush();
    return true;
}

bool ws_send(int opcode, const void *data, size_t len) {
    return ws_send_frame(opcode, data, len);
}

static err_t ws_close_conn(conn_t *c, uint16_t code, const char *reason) {
    if (c == ws) {
        uint8_t b[64];
        size_t n = strlen(reason);
        if (n > sizeof b - 2) n = sizeof b - 2;
        b[0] = (uint8_t)(code >> 8);
        b[1] = (uint8_t)code;
        memcpy(b + 2, reason, n);
        ws_send_frame(0x8, b, n + 2);
        ws_flush();
    }
    return conn_close(c);
}

void ws_close(uint16_t code, const char *reason) {
    if (ws) ws_close_conn(ws, code, reason);
}

/* ---- WebSocket input ---------------------------------------------------- */
static err_t ws_process(conn_t *c) {
    size_t off = 0;
    for (;;) {
        size_t avail = ws_rx_len - off;
        if (avail < 2) break;
        uint8_t *f = ws_rx + off;
        bool fin = (f[0] & 0x80) != 0;
        int opc = f[0] & 0x0f;
        bool masked = (f[1] & 0x80) != 0;
        uint64_t plen = f[1] & 0x7f;
        size_t hl = 2;
        if (plen == 126) {
            if (avail < 4) break;
            plen = ((uint64_t)f[2] << 8) | f[3];
            hl = 4;
        } else if (plen == 127) {
            if (avail < 10) break;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | f[2 + i];
            hl = 10;
        }
        if (!masked) return ws_close_conn(c, 1002, "client frames must be masked");
        if (plen > WS_RX_MAX - 14) return ws_close_conn(c, 1009, "message too big");
        if (avail < hl + 4 + plen) break;
        uint8_t *mask = f + hl, *pl = f + hl + 4;
        for (size_t i = 0; i < plen; i++) pl[i] ^= mask[i & 3];
        off += hl + 4 + (size_t)plen;

        if (!fin || opc == 0) return ws_close_conn(c, 1003, "fragmented messages not supported");
        switch (opc) {
        case 1: case 2:
            app_ws_message(pl, (size_t)plen, opc == 2);
            break;
        case 8:
            return ws_close_conn(c, 1000, "bye");
        case 9:
            ws_send_frame(0xA, pl, (size_t)plen);
            break;
        case 10:
            break;
        default:
            return ws_close_conn(c, 1002, "unknown opcode");
        }
        if (c != ws || c->state != CS_WS) return ERR_OK;
    }
    if (off) {
        memmove(ws_rx, ws_rx + off, ws_rx_len - off);
        ws_rx_len -= off;
    }
    return ERR_OK;
}

/* ---- HTTP --------------------------------------------------------------- */
static int lower(int ch) { return (ch >= 'A' && ch <= 'Z') ? ch + 32 : ch; }

static bool ieq(const char *a, const char *b) {
    while (*a && *b) if (lower(*a++) != lower(*b++)) return false;
    return *a == *b;
}

/* Find "Name: value" in the request headers (case-insensitive name). */
static bool header_value(const char *req, const char *name, char *out, size_t n) {
    size_t nl = strlen(name);
    const char *p = strstr(req, "\r\n");
    while (p && p[2] != '\r' && p[2]) {
        const char *line = p + 2;
        bool match = true;
        for (size_t i = 0; i < nl; i++)
            if (lower(line[i]) != lower(name[i])) { match = false; break; }
        if (match && line[nl] == ':') {
            const char *v = line + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t k = 0;
            while (v[k] && v[k] != '\r' && k + 1 < n) { out[k] = v[k]; k++; }
            while (k && (out[k - 1] == ' ' || out[k - 1] == '\t')) k--;
            out[k] = 0;
            return true;
        }
        p = strstr(line, "\r\n");
    }
    return false;
}

static err_t http_pump(conn_t *c) {
    struct tcp_pcb *pcb = c->pcb;
    if (!pcb) return ERR_OK;
    while (c->hdr_sent < c->hdr_len) {
        u16_t space = tcp_sndbuf(pcb);
        if (!space) break;
        u16_t n = (u16_t)min_sz(space, (size_t)(c->hdr_len - c->hdr_sent));
        if (tcp_write(pcb, c->hdr + c->hdr_sent, n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        c->hdr_sent += n;
    }
    if (c->hdr_sent == c->hdr_len) {
        while (c->body_sent < c->body_len) {
            u16_t space = tcp_sndbuf(pcb);
            if (!space || tcp_sndqueuelen(pcb) >= TCP_SND_QUEUELEN - 1) break;
            size_t n = min_sz(space, c->body_len - c->body_sent);
            u8_t flags = (c->body_sent + n < c->body_len) ? TCP_WRITE_FLAG_MORE : 0;
            /* body lives in flash, so lwIP can reference it without copying */
            if (tcp_write(pcb, c->body + c->body_sent, (u16_t)n, flags) != ERR_OK) break;
            c->body_sent += (uint32_t)n;
        }
    }
    tcp_output(pcb);
    if (c->hdr_sent == c->hdr_len && c->body_sent == c->body_len)
        return conn_close(c);   /* graceful: queued data still goes out */
    return ERR_OK;
}

static err_t respond(conn_t *c, const char *status, const char *ctype, const char *extra,
                     const uint8_t *body, uint32_t len) {
    int n = snprintf(c->hdr, sizeof c->hdr,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\n%s"
                     "Cache-Control: no-cache\r\nConnection: close\r\n\r\n",
                     status, ctype, (unsigned long)len, extra ? extra : "");
    c->hdr_len = (uint16_t)((n > 0 && n < (int)sizeof c->hdr) ? n : 0);
    c->hdr_sent = 0;
    c->body = body;
    c->body_len = len;
    c->body_sent = 0;
    c->state = CS_SEND;
    c->last_ms = now_ms();
    return http_pump(c);
}

static err_t respond_text(conn_t *c, const char *status, const char *text) {
    return respond(c, status, "text/plain; charset=utf-8", NULL,
                   (const uint8_t *)text, (uint32_t)strlen(text));
}

static err_t ws_accept(conn_t *c, const char *key) {
    if (ws && ws != c) ws_close_conn(ws, 4000, "The app was opened in another tab or device.");

    char buf[128];
    uint8_t dig[20];
    char acc[32];
    snprintf(buf, sizeof buf, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1(buf, strlen(buf), dig);
    base64_encode(dig, sizeof dig, acc);
    int n = snprintf(c->hdr, sizeof c->hdr,
                     "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                     "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", acc);
    if (tcp_write(c->pcb, c->hdr, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK) return conn_close(c);
    tcp_output(c->pcb);

    c->state = CS_WS;
    ws = c;
    ws_rx_len = 0;
    ws_tx_head = ws_tx_tail = 0;
    ws_last_rx_ms = now_ms();
    app_ws_open();
    return ERR_OK;
}

static err_t handle_request(conn_t *c) {
    char method[8] = {0}, path[160] = {0};
    if (sscanf(c->req, "%7s %159s", method, path) != 2)
        return respond_text(c, "400 Bad Request", "bad request\n");
    char *q = strchr(path, '?');
    if (q) *q = 0;
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0)
        return respond_text(c, "405 Method Not Allowed", "only GET\n");

    if (strcmp(path, "/ws") == 0) {
        char upg[32], key[64];
        if (header_value(c->req, "Upgrade", upg, sizeof upg) && ieq(upg, "websocket") &&
            header_value(c->req, "Sec-WebSocket-Key", key, sizeof key) && key[0])
            return ws_accept(c, key);
        return respond_text(c, "400 Bad Request", "expected a WebSocket upgrade\n");
    }
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)
        return respond(c, "200 OK", "text/html; charset=utf-8", "Content-Encoding: gzip\r\n",
                       web_index_gz, (uint32_t)sizeof web_index_gz);
    if (strcmp(path, "/favicon.ico") == 0)
        return respond(c, "204 No Content", "text/plain", NULL, NULL, 0);
    return respond(c, "302 Found", "text/plain", "Location: /\r\n", NULL, 0);
}

/* ---- lwIP callbacks ------------------------------------------------------ */
static void on_err(void *arg, err_t err) {
    (void)err;
    conn_t *c = arg;
    if (c) conn_free(c);     /* pcb already freed by lwIP */
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    (void)pcb; (void)len;
    conn_t *c = arg;
    if (!c) return ERR_OK;
    c->last_ms = now_ms();
    if (c->state == CS_SEND) return http_pump(c);
    if (c->state == CS_WS) ws_flush();
    return ERR_OK;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    conn_t *c = arg;
    if (!c) {
        if (p) pbuf_free(p);
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    if (!p) return conn_close(c);           /* peer closed */
    if (err != ERR_OK) { pbuf_free(p); return ERR_OK; }

    u16_t n = p->tot_len;
    tcp_recved(pcb, n);
    c->last_ms = now_ms();

    if (c->state == CS_REQ) {
        if ((size_t)c->req_len + n >= REQ_MAX) { pbuf_free(p); return conn_close(c); }
        pbuf_copy_partial(p, c->req + c->req_len, n, 0);
        pbuf_free(p);
        c->req_len += n;
        c->req[c->req_len] = 0;
        if (strstr(c->req, "\r\n\r\n")) return handle_request(c);
        return ERR_OK;
    }
    if (c->state == CS_WS) {
        if (ws_rx_len + n > WS_RX_MAX) { pbuf_free(p); return ws_close_conn(c, 1009, "message too big"); }
        pbuf_copy_partial(p, ws_rx + ws_rx_len, n, 0);
        pbuf_free(p);
        ws_rx_len += n;
        ws_last_rx_ms = c->last_ms;
        return ws_process(c);
    }
    pbuf_free(p);                           /* ignore input while sending */
    return ERR_OK;
}

static err_t on_poll(void *arg, struct tcp_pcb *pcb) {
    (void)pcb;
    conn_t *c = arg;
    if (!c) return ERR_OK;
    uint32_t idle = now_ms() - c->last_ms;
    if ((c->state == CS_REQ || c->state == CS_SEND) && idle > 15000) {
        if (c->pcb) { tcp_abort(c->pcb); }
        conn_free(c);
        return ERR_ABRT;
    }
    if (c->state == CS_SEND) return http_pump(c);
    if (c->state == CS_WS) {
        ws_flush();
        /* the app sends a ping every few seconds; silence means it's gone */
        if (now_ms() - ws_last_rx_ms > 30000) return ws_close_conn(c, 1001, "timed out");
    }
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    conn_t *c = NULL;
    for (int i = 0; i < MAX_CONN; i++) if (conns[i].state == CS_FREE) { c = &conns[i]; break; }
    if (!c) { tcp_abort(pcb); return ERR_ABRT; }
    c->pcb = pcb;
    c->state = CS_REQ;
    c->req_len = 0;
    c->req[0] = 0;
    c->last_ms = now_ms();
    tcp_arg(pcb, c);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    tcp_poll(pcb, on_poll, 2);              /* every ~1 s */
    tcp_nagle_disable(pcb);
    return ERR_OK;
}

void http_init(void) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb) { printf("[http] out of memory\n"); return; }
    if (tcp_bind(pcb, IP_ANY_TYPE, HTTP_PORT) != ERR_OK) {
        printf("[http] can't bind port %d\n", HTTP_PORT);
        tcp_close(pcb);
        return;
    }
    listen_pcb = tcp_listen_with_backlog(pcb, 4);
    if (!listen_pcb) { printf("[http] listen failed\n"); tcp_close(pcb); return; }
    tcp_accept(listen_pcb, on_accept);
    printf("[http] listening on port %d\n", HTTP_PORT);
}

void http_poll(void) {
    ws_flush();
}
