#include "config.h"
#include "util.h"
#include <string.h>
#include <strings.h>

static const char *const names[] = {"stereo", "mono", "left", "right"};

const char *channel_mode_name(channel_mode m) { return names[(unsigned)m < 4 ? m : 0]; }

bool channel_mode_parse(const char *s, channel_mode *out) {
    for (int i = 0; i < 4; i++) if (s && !strcmp(s, names[i])) { *out = (channel_mode)i; return true; }
    return false;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void config_sanitize(ts_config *c) {
    if (!c->name[strspn(c->name, " ")]) copy_str(c->name, sizeof c->name, "ESP Speaker");
    if ((unsigned)c->channels > CH_RIGHT) c->channels = CH_STEREO;
    size_t n = strlen(c->server_url);
    while (n && (c->server_url[n - 1] == '/' || c->server_url[n - 1] == ' ')) c->server_url[--n] = 0;
    if (n && (strncasecmp(c->server_url, "http://", 7) || n < 8 || strpbrk(c->server_url, " ?#\"<>")))
        c->server_url[0] = 0;
    c->max_bitrate = clampi(c->max_bitrate, 32, 320);
    c->vol_max = clampi(c->vol_max, 1, 100);
    c->vol_start = clampi(c->vol_start, 0, c->vol_max);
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
