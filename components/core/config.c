#include "config.h"
#include "util.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <string.h>
#include <strings.h>

static const char *const formats[] = {"mp3", "keep", "original"};

const char *format_name(music_format f) { return formats[(unsigned)f < 3 ? f : FMT_ORIGINAL]; }

bool format_parse(const char *s, music_format *out) {
    for (int i = 0; i < 3; i++) if (s && !strcmp(s, formats[i])) { *out = (music_format)i; return true; }
    return false;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

const char *address_problem(const net_address *a) {
    struct in_addr x[4];
    const char *text[4] = {a->ip, a->mask, a->router, a->dns};
    for (int i = 0; i < 4; i++) if (inet_pton(AF_INET, text[i], &x[i]) != 1) return "An address must look like 192.168.0.20.";
    uint32_t ip = ntohl(x[0].s_addr), mask = ntohl(x[1].s_addr), router = ntohl(x[2].s_addr), host = ip & ~mask;
    if ((~mask & (~mask + 1)) || mask < 0xFF000000 || mask > 0xFFFFFFFC) return "The subnet mask is usually 255.255.255.0.";
    if ((ip ^ router) & mask) return "The IP address and the router must be on the same network.";
    if (ip == router) return "This is the address of the router.";
    if (!host || host == ~mask || ip >> 24 == 0 || ip >> 24 == 127 || ip >> 24 > 223) return "This address cannot be used for a device.";
    return NULL;
}

void config_sanitize(app_config *c) {
    if (!c->name[strspn(c->name, " ")]) copy_str(c->name, sizeof c->name, "ESP Speaker");
    if ((unsigned)c->format > FMT_ORIGINAL) c->format = FMT_ORIGINAL;
    size_t n = strlen(c->server_url);
    while (n && (c->server_url[n - 1] == '/' || c->server_url[n - 1] == ' ')) c->server_url[--n] = 0;
    if (n && (strncasecmp(c->server_url, "http://", 7) || n < 8 || strpbrk(c->server_url, " ?#\"<>")))
        c->server_url[0] = 0;
    c->max_bitrate = c->max_bitrate < 160 ? 128 : c->max_bitrate < 256 ? 192 : 320;
    c->vol_max = clampi(c->vol_max, 1, 100);
    c->vol_start = clampi(c->vol_start, 0, c->vol_max);
    if (c->address.fixed && address_problem(&c->address)) c->address.fixed = false;
}

void config_hostname(const char *name, char *out, int cap) {
    static const struct { const char *u, *a; } map[] = {
        {"æ", "ae"}, {"Æ", "ae"}, {"ø", "oe"}, {"Ø", "oe"}, {"å", "aa"}, {"Å", "aa"},
        {"ä", "ae"}, {"Ä", "ae"}, {"ö", "oe"}, {"Ö", "oe"}, {"ü", "ue"}, {"Ü", "ue"}, {"é", "e"}, {"É", "e"}};
    int n = 0;
    bool dash = false;
    if (cap > 33) cap = 33;     // 32 characters is what the Wi-Fi stack accepts
    for (const char *p = name; *p;) {
        char buf[3] = {0};
        size_t step = 1;
        if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) buf[0] = *p;
        else if (*p >= 'A' && *p <= 'Z') buf[0] = (char)(*p + 32);
        else for (size_t i = 0; i < sizeof map / sizeof *map; i++)
            if (!strncmp(p, map[i].u, 2)) { strcpy(buf, map[i].a); step = 2; break; }
        if (buf[0]) {
            if (dash && n && n < cap - 1) out[n++] = '-';
            dash = false;
            for (char *b = buf; *b && n < cap - 1; b++) out[n++] = *b;
        } else dash = true;
        p += step;
    }
    while (n && out[n - 1] == '-') n--;
    out[n] = 0;
    if (!n) copy_str(out, (size_t)cap, "esp-speaker");
}
