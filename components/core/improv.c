#include "improv.h"
#include <stdio.h>
#include <string.h>

static const char magic[] = "IMPROV\x01";   // with the protocol version
enum { T_STATE = 1, T_ERROR = 2, T_RPC = 3, T_RESULT = 4 };

int improv_feed(improv_parser *p, uint8_t c, improv_command *out) {
    if (p->n < 7 && c != (uint8_t)magic[p->n]) p->n = 0;
    if (p->n < 7 && c != (uint8_t)magic[p->n]) return 0;
    p->buf[p->n++] = c;
    if (p->n < 9) return 0;
    int len = p->buf[8];
    if (p->n < 9 + len + 1) return 0;
    p->n = 0;
    uint8_t sum = 0;
    for (int i = 0; i < 9 + len; i++) sum = (uint8_t)(sum + p->buf[i]);
    if (sum != p->buf[9 + len]) return -1;
    if (p->buf[7] != T_RPC) return 0;
    const uint8_t *d = p->buf + 9;
    if (len < 2 || d[1] != len - 2) return -1;
    memset(out, 0, sizeof *out);
    out->cmd = d[0];
    if (out->cmd == IMPROV_CMD_WIFI) {
        int left = len - 2;
        d += 2;
        if (left < 1 || d[0] > left - 1 || d[0] == 0 || d[0] >= sizeof out->ssid) return -1;
        int s = d[0];
        memcpy(out->ssid, d + 1, (size_t)s);
        d += 1 + s;
        left -= 1 + s;
        if (left < 1 || d[0] > left - 1 || d[0] >= sizeof out->password) return -1;
        memcpy(out->password, d + 1, d[0]);
    }
    return 1;
}

static int packet(uint8_t *out, int type, const uint8_t *data, int len) {
    uint8_t *o = out, sum = 0;
    *o++ = '\n';            // the page looks for packets at the start of a line, and logs share the port
    memcpy(o, magic, 7);
    o[7] = (uint8_t)type;
    o[8] = (uint8_t)len;
    memcpy(o + 9, data, (size_t)len);
    for (int i = 0; i < 9 + len; i++) sum = (uint8_t)(sum + o[i]);
    o[9 + len] = sum;
    o[10 + len] = '\n';
    return len + 12;
}

int improv_state(uint8_t *out, int state) { uint8_t d = (uint8_t)state; return packet(out, T_STATE, &d, 1); }
int improv_error(uint8_t *out, int error) { uint8_t d = (uint8_t)error; return packet(out, T_ERROR, &d, 1); }

int improv_result(uint8_t *out, int cmd, const char *const *strings, int count) {
    uint8_t d[255];
    int n = 2;
    for (int i = 0; i < count; i++) {
        int l = (int)strlen(strings[i]);
        if (n + 1 + l > (int)sizeof d) break;
        d[n++] = (uint8_t)l;
        memcpy(d + n, strings[i], (size_t)l);
        n += l;
    }
    d[0] = (uint8_t)cmd;
    d[1] = (uint8_t)(n - 2);
    return packet(out, T_RESULT, d, n);
}

static void send_state(const improv_io *io, int state) {
    uint8_t b[280];
    io->write(io->arg, b, improv_state(b, state));
}
static void send_error(const improv_io *io, int error) {
    uint8_t b[280];
    io->write(io->arg, b, improv_error(b, error));
}
static void send_result(const improv_io *io, int cmd, const char *const *s, int n) {
    uint8_t b[280];
    io->write(io->arg, b, improv_result(b, cmd, s, n));
}

static void on_network(void *ctx, const char *ssid, int rssi, bool secured) {
    char r[8];
    snprintf(r, sizeof r, "%d", rssi);
    send_result(ctx, IMPROV_CMD_SCAN, (const char *[]){ssid, r, secured ? "YES" : "NO"}, 3);
}

void improv_input(improv_parser *p, const improv_io *io, uint8_t byte) {
    improv_command c;
    char url[64], name[64];
    int r = improv_feed(p, byte, &c);
    if (!r) return;
    if (r < 0) { send_error(io, IMPROV_ERR_INVALID); return; }
    switch (c.cmd) {
    case IMPROV_CMD_WIFI:
        send_error(io, IMPROV_ERR_NONE);
        send_state(io, IMPROV_PROVISIONING);
        if (io->connect(io->arg, c.ssid, c.password) && io->url(io->arg, url, sizeof url)) {
            send_state(io, IMPROV_PROVISIONED);
            send_result(io, IMPROV_CMD_WIFI, (const char *[]){url}, 1);
        } else {
            send_state(io, IMPROV_READY);
            send_error(io, IMPROV_ERR_CONNECT);
        }
        memset(&c, 0, sizeof c);
        break;
    case IMPROV_CMD_STATE:
        if (io->url(io->arg, url, sizeof url)) {
            send_state(io, IMPROV_PROVISIONED);
            send_result(io, IMPROV_CMD_STATE, (const char *[]){url}, 1);
        } else send_state(io, IMPROV_READY);
        break;
    case IMPROV_CMD_INFO:
        io->name(io->arg, name, sizeof name);
        send_result(io, IMPROV_CMD_INFO, (const char *[]){"tempus-speaker", io->version, io->chip, name}, 4);
        break;
    case IMPROV_CMD_SCAN:
        io->scan(io->arg, on_network, (void *)io);
        send_result(io, IMPROV_CMD_SCAN, NULL, 0);
        break;
    default: send_error(io, IMPROV_ERR_UNKNOWN);
    }
}
