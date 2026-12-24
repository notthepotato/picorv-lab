/*
 * app.c - the WebSocket protocol between the web app and the firmware.
 *
 * Browser -> Pico: binary messages, first byte = command (little-endian):
 *   0x01 HELLO      [u8 op][3 pad][u32 client_version]
 *   0x02 LOAD       [op][3][u32 prog_id][u32 entry_off][u32 text_len][u32 data_len][text][data]
 *   0x03 RUN        [op]
 *   0x04 STEP       [op]
 *   0x05 STOP       [op]
 *   0x06 SET_BP     [op][1][u16 n][u32 addr]*n
 *   0x07 READ_MEM   [op][3][u32 addr][u32 len][u32 tag]
 *   0x08 WRITE_MEM  [op][3][u32 addr][bytes]
 *   0x09 SET_STATE  [op][3][u32 x0..x31][u32 pc][u32 brk]
 *   0x0A GET_STATE  [op]
 *   0x0B SET_LIMIT  [op][3][u32 ms]
 *   0x0C RESET_CORE1[op]
 *   0x0D PING       [op]
 *
 * Pico -> browser:
 *   text frames: JSON  {"t":"info",...} {"t":"msg",...} {"t":"err",...}
 *   0x82 STATE   (layout in send_state)
 *   0x83 CONSOLE [op][bytes]
 *   0x84 MEM     [op][3][u32 tag][u32 addr][u32 len][bytes]
 *   0x8D PONG    [op]
 */
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "config.h"
#include "net_http.h"
#include "rv_core1.h"
#include "wifi.h"

#define FW_VERSION   "1.0.0"
#define PROTO_VERSION 1

static uint32_t sent_seq = 0xffffffffu;
static uint64_t last_live_us;
static bool     want_info;

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint8_t *wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    return p + 4;
}
static uint8_t *wr64(uint8_t *p, uint64_t v) {
    p = wr32(p, (uint32_t)v);
    return wr32(p, (uint32_t)(v >> 32));
}

/* JSON string escape into dst (always NUL-terminated). */
static void json_esc(char *dst, size_t n, const char *s) {
    size_t o = 0;
    while (*s && o + 7 < n) {
        unsigned char ch = (unsigned char)*s++;
        if (ch == '"' || ch == '\\') { dst[o++] = '\\'; dst[o++] = (char)ch; }
        else if (ch < 0x20) o += (size_t)snprintf(dst + o, n - o, "\\u%04x", ch);
        else dst[o++] = (char)ch;
    }
    dst[o] = 0;
}

static void send_json_msg(const char *type, int level, const char *text, int op) {
    char esc[300], buf[400];
    json_esc(esc, sizeof esc, text);
    int n = snprintf(buf, sizeof buf, "{\"t\":\"%s\",\"lvl\":%d,\"op\":%d,\"text\":\"%s\"}",
                     type, level, op, esc);
    if (n > 0) ws_send(WS_OP_TEXT, buf, (size_t)n);
}

static void send_info(void) {
    const rv_info_t *i = rvc_info();
    const rv_state_t *s = rvc_state();
    char err[160], ssid[80], buf[1024];
    json_esc(err, sizeof err, i->err);
    json_esc(ssid, sizeof ssid, wifi_ssid());
    const char *net = wifi_mode() == NET_AP ? "hotspot" : wifi_mode() == NET_STA ? "wifi" : "connecting";
    int n = snprintf(buf, sizeof buf,
        "{\"t\":\"info\",\"fw\":\"" FW_VERSION "\",\"proto\":%d,"
        "\"sandbox\":%lu,\"text\":%lu,\"textSize\":%lu,\"rw\":%lu,\"rwSize\":%lu,"
        "\"end\":%lu,\"sp\":%lu,\"heapLimit\":%lu,\"maxText\":%lu,\"maxData\":%lu,"
        "\"gpioMask\":%lu,\"clk\":%lu,\"mtimeHz\":%lu,\"cal\":[%lu,%lu],"
        "\"core1\":{\"ok\":%s,\"archsel\":%lu,\"launches\":%lu,\"err\":\"%s\"},"
        "\"prog\":%lu,\"limitMs\":%lu,\"maxBp\":%d,"
        "\"net\":{\"mode\":\"%s\",\"ip\":\"%s\",\"ssid\":\"%s\",\"host\":\"" HOSTNAME "\"}}",
        PROTO_VERSION,
        (unsigned long)i->sandbox, (unsigned long)i->text_base, (unsigned long)TEXT_SIZE,
        (unsigned long)i->rw_base, (unsigned long)RW_SIZE, (unsigned long)i->sandbox_end,
        (unsigned long)i->stack_top, (unsigned long)i->heap_limit,
        (unsigned long)MAX_TEXT_BYTES, (unsigned long)MAX_DATA_BYTES,
        (unsigned long)i->gpio_mask, (unsigned long)i->clk_hz, (unsigned long)i->mtime_hz,
        (unsigned long)i->cal_cyc, (unsigned long)i->cal_ins,
        i->core1_ok ? "true" : "false", (unsigned long)i->archsel_status,
        (unsigned long)i->launches, err,
        (unsigned long)s->prog_id, (unsigned long)i->time_limit_ms, MAX_BREAKPOINTS,
        net, wifi_ip(), ssid);
    if (n > 0 && n < (int)sizeof buf) ws_send(WS_OP_TEXT, buf, (size_t)n);
}

/* STATE layout (little-endian):
 *   0 u8 0x82, 1 u8 status, 2 u8 reason, 3 u8 flags (1=step record, 2=step escaped, 4=sleeping)
 *   4 u32 seq, 8 u32 pc, 12 u32 x[32], 140 u32 exit_code, 144 u32 cause,
 *   148 u32 fault_addr, 152 u32 brk, 156 u32 ecalls, 160 u64 cycles,
 *   168 u64 instret, 176 u64 run_cycles, 184 u64 run_instret,
 *   192 u32 wall_us, 196 u32 run_wall_us, 200 u32 prog_id,
 *   204 u32 step_seq, 208 u32 st_addr, 212 u8 st_len, 213..215 pad, 216 old bytes
 */
static bool send_state(void) {
    const rv_state_t *s = rvc_state();
    uint8_t b[216 + 64], *p = b;
    *p++ = 0x82;
    *p++ = s->status;
    *p++ = s->reason;
    *p++ = (uint8_t)((s->st_len ? 1 : 0) | (s->step_escaped ? 2 : 0) | (s->sleeping ? 4 : 0));
    p = wr32(p, s->seq);
    p = wr32(p, s->pc);
    for (int r = 0; r < 32; r++) p = wr32(p, s->regs[r]);
    p = wr32(p, s->exit_code);
    p = wr32(p, s->cause);
    p = wr32(p, s->fault_addr);
    p = wr32(p, s->brk);
    p = wr32(p, s->ecalls);
    p = wr64(p, s->cycles);
    p = wr64(p, s->instret);
    p = wr64(p, s->run_cycles);
    p = wr64(p, s->run_instret);
    p = wr32(p, s->wall_us);
    p = wr32(p, s->run_wall_us);
    p = wr32(p, s->prog_id);
    p = wr32(p, s->step_seq);
    p = wr32(p, s->st_addr);
    *p++ = s->st_len;
    *p++ = 0; *p++ = 0; *p++ = 0;
    memcpy(p, s->st_old, s->st_len);
    p += s->st_len;
    return ws_send(WS_OP_BINARY, b, (size_t)(p - b));
}

void app_ws_open(void) {
    printf("[app] browser connected\n");
    want_info = true;
    sent_seq = 0xffffffffu;   /* force a STATE */
}

void app_ws_closed(void) {
    printf("[app] browser disconnected\n");
}

static void cmd_error(int op, const char *text) {
    send_json_msg("err", MSG_ERROR, text, op);
}

void app_ws_message(const uint8_t *d, size_t len, bool binary) {
    if (!binary || len < 1) return;
    int op = d[0];
    char err[128] = {0};

    switch (op) {
    case 0x01:  /* HELLO */
        want_info = true;
        sent_seq = 0xffffffffu;
        break;
    case 0x02: { /* LOAD */
        if (len < 20) { cmd_error(op, "LOAD: short message"); break; }
        uint32_t id = rd32(d + 4), entry = rd32(d + 8), tl = rd32(d + 12), dl = rd32(d + 16);
        if (tl > len || dl > len || 20u + tl + dl != len) { cmd_error(op, "LOAD: bad lengths"); break; }
        if (!rvc_load(d + 20, tl, d + 20 + tl, dl, entry, id, err, sizeof err)) cmd_error(op, err);
        want_info = true;
        break;
    }
    case 0x03:
        if (!rvc_run(err, sizeof err)) cmd_error(op, err);
        break;
    case 0x04:
        if (!rvc_step(err, sizeof err)) cmd_error(op, err);
        break;
    case 0x05:
        rvc_stop();
        break;
    case 0x06: { /* SET_BP */
        if (len < 4) break;
        unsigned n = (unsigned)(d[2] | (d[3] << 8));
        if (4u + 4u * n != len || n > MAX_BREAKPOINTS) { cmd_error(op, "SET_BP: bad message"); break; }
        uint32_t a[MAX_BREAKPOINTS];
        for (unsigned i = 0; i < n; i++) a[i] = rd32(d + 4 + 4 * i);
        rvc_set_breakpoints(a, n);
        break;
    }
    case 0x07: { /* READ_MEM */
        if (len < 16) break;
        uint32_t addr = rd32(d + 4), n = rd32(d + 8), tag = rd32(d + 12);
        if (n > 4096) n = 4096;
        static uint8_t mb[16 + 4096];
        uint32_t got = rvc_read_mem(addr, mb + 16, n);
        mb[0] = 0x84; mb[1] = mb[2] = mb[3] = 0;
        wr32(mb + 4, tag);
        wr32(mb + 8, addr);
        wr32(mb + 12, got);
        if (!ws_send(WS_OP_BINARY, mb, 16 + got)) cmd_error(op, "busy, try again");
        break;
    }
    case 0x08: /* WRITE_MEM */
        if (len < 8) break;
        if (!rvc_write_mem(rd32(d + 4), d + 8, (uint32_t)(len - 8), err, sizeof err)) cmd_error(op, err);
        break;
    case 0x09: { /* SET_STATE */
        if (len != 4 + 128 + 8) { cmd_error(op, "SET_STATE: bad length"); break; }
        uint32_t regs[32];
        for (int r = 0; r < 32; r++) regs[r] = rd32(d + 4 + 4 * r);
        if (!rvc_set_state(regs, rd32(d + 132), rd32(d + 136), err, sizeof err)) cmd_error(op, err);
        break;
    }
    case 0x0A:
        sent_seq = 0xffffffffu;
        break;
    case 0x0B:
        if (len >= 8) { rvc_set_time_limit(rd32(d + 4)); want_info = true; }
        break;
    case 0x0C:
        rvc_hard_reset();
        want_info = true;
        break;
    case 0x0D: {
        uint8_t pong = 0x8D;
        ws_send(WS_OP_BINARY, &pong, 1);
        break;
    }
    default:
        cmd_error(op, "unknown command");
        break;
    }
}

void app_poll(void) {
    if (!ws_connected()) return;
    char text[128];
    int lvl;

    if (want_info && ws_send_space() > 1100) { send_info(); want_info = false; }

    while (ws_send_space() > 450 && rvc_msg_take(&lvl, text, sizeof text))
        send_json_msg("msg", lvl, text, 0);

    /* program output, in chunks */
    static uint8_t cb[1 + 1024];
    while (rvc_console_pending() && ws_send_space() > 128) {
        size_t room = ws_send_space() - 16;
        if (room > 1024) room = 1024;
        size_t n = rvc_console_take(cb + 1, room);
        if (!n) break;
        cb[0] = 0x83;
        ws_send(WS_OP_BINARY, cb, n + 1);
    }

    /* state: on every change, and 4x a second while running */
    const rv_state_t *s = rvc_state();
    uint64_t now = time_us_64();
    bool live = s->status == RV_ST_RUNNING && now - last_live_us > 250000u;
    /* a stop/exit state waits until the console output before it has gone */
    bool changed = s->seq != sent_seq && !rvc_console_pending();
    if ((changed || live) && ws_send_space() > 300) {
        if (live) rvc_live_update();
        if (send_state()) { sent_seq = s->seq; last_live_us = now; }
    }
}
