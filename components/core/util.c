#include "util.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void sb_free(sbuf *b) { free(b->s); memset(b, 0, sizeof *b); }

static bool grow(sbuf *b, size_t extra) {
    if (b->oom) return false;
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) cap *= 2;
    char *s = realloc(b->s, cap);
    if (!s) { b->oom = true; return false; }
    b->s = s; b->cap = cap;
    return true;
}

void sb_addn(sbuf *b, const char *s, size_t n) {
    if (!grow(b, n)) return;
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

void sb_add(sbuf *b, const char *s) { if (s) sb_addn(b, s, strlen(s)); }

void sb_fmt(sbuf *b, const char *fmt, ...) {
    va_list a, c;
    va_start(a, fmt);
    va_copy(c, a);
    int n = vsnprintf(NULL, 0, fmt, a);
    va_end(a);
    if (n >= 0 && grow(b, (size_t)n)) {
        vsnprintf(b->s + b->len, (size_t)n + 1, fmt, c);
        b->len += (size_t)n;
    }
    va_end(c);
}

void sb_xml(sbuf *b, const char *s) {
    for (; s && *s; s++) {
        switch (*s) {
        case '&': sb_add(b, "&amp;"); break;
        case '<': sb_add(b, "&lt;"); break;
        case '>': sb_add(b, "&gt;"); break;
        case '"': sb_add(b, "&quot;"); break;
        default:
            // Control characters are illegal in XML 1.0 and would break the whole reply.
            if ((unsigned char)*s >= 0x20 || *s == '\t' || *s == '\n' || *s == '\r') sb_addn(b, s, 1);
        }
    }
}

void sb_json(sbuf *b, const char *s) {
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { sb_addn(b, "\\", 1); sb_addn(b, s, 1); }
        else if (c < 0x20) sb_fmt(b, "\\u%04x", c);
        else sb_addn(b, s, 1);
    }
}

const char *sb_str(const sbuf *b) { return b->s ? b->s : ""; }

char *xstrndup(const char *s, size_t n) {
    char *d = malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}

char *xstrdup(const char *s) { return xstrndup(s ? s : "", s ? strlen(s) : 0); }

void copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memmove(dst, src, n);
    dst[n] = 0;
}

static void put_utf8(char **o, unsigned long c) {
    char *p = *o;
    if (c < 0x80) *p++ = (char)c;
    else if (c < 0x800) { *p++ = (char)(0xC0 | c >> 6); *p++ = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) {
        *p++ = (char)(0xE0 | c >> 12); *p++ = (char)(0x80 | (c >> 6 & 63)); *p++ = (char)(0x80 | (c & 63));
    } else {
        *p++ = (char)(0xF0 | c >> 18); *p++ = (char)(0x80 | (c >> 12 & 63));
        *p++ = (char)(0x80 | (c >> 6 & 63)); *p++ = (char)(0x80 | (c & 63));
    }
    *o = p;
}

// The result is never longer than the input, so it is done in place.
static char *unescape(char *s) {
    static const struct { const char *e; char c; } ents[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    if (!s) return NULL;
    char *o = s;
    for (const char *i = s; *i;) {
        if (*i != '&') { *o++ = *i++; continue; }
        bool hit = false;
        for (size_t k = 0; k < sizeof ents / sizeof *ents && !hit; k++) {
            size_t n = strlen(ents[k].e);
            if (!strncmp(i, ents[k].e, n)) { *o++ = ents[k].c; i += n; hit = true; }
        }
        if (hit) continue;
        if (i[1] == '#') {
            bool hex = i[2] == 'x';
            const char *d = i + (hex ? 3 : 2);
            char *end;
            unsigned long c = isxdigit((unsigned char)*d) ? strtoul(d, &end, hex ? 16 : 10) : 0;
            if (c > 0 && c < 0x110000 && *end == ';') { put_utf8(&o, c); i = end + 1; continue; }
        }
        *o++ = *i++;
    }
    *o = 0;
    return s;
}

// Finds "<name" or "<prefix:name" followed by a delimiter. Returns a pointer just past the name.
static const char *find_open(const char *xml, const char *name) {
    size_t n = strlen(name);
    for (const char *p = xml; (p = strchr(p, '<')); p++) {
        const char *q = p + 1;
        size_t w = strcspn(q, " \t\r\n/>:");
        if (q[w] == ':') { q += w + 1; w = strcspn(q, " \t\r\n/>"); }
        if (w == n && !strncmp(q, name, n)) return q + n;
    }
    return NULL;
}

char *xml_text(const char *xml, const char *name) {
    const char *p = xml ? find_open(xml, name) : NULL;
    if (!p) return NULL;
    const char *gt = strchr(p, '>');
    if (!gt) return NULL;
    if (gt[-1] == '/') return xstrdup("");
    size_t n = strlen(name);
    for (const char *e = gt + 1; (e = strstr(e, "</")); e += 2) {
        const char *q = e + 2;
        size_t w = strcspn(q, " \t\r\n>:");
        if (q[w] == ':') { q += w + 1; w = strcspn(q, " \t\r\n>"); }
        if (w == n && !strncmp(q, name, n)) return unescape(xstrndup(gt + 1, (size_t)(e - gt - 1)));
    }
    return NULL;
}

char *xml_attr(const char *xml, const char *elem, const char *attr) {
    const char *p = xml ? find_open(xml, elem) : NULL;
    size_t n = strlen(attr);
    while (p && *p && *p != '>') {
        p += strspn(p, " \t\r\n/");
        size_t w = strcspn(p, "= \t\r\n/>");
        const char *v = p + w;
        v += strspn(v, " \t\r\n");
        if (*v != '=') { if (!w) return NULL; p += w; continue; }
        v++;
        v += strspn(v, " \t\r\n");
        if (*v != '"' && *v != '\'') return NULL;
        const char *end = strchr(v + 1, *v);
        if (!end) return NULL;
        if (w == n && !strncmp(p, attr, n)) return unescape(xstrndup(v + 1, (size_t)(end - v - 1)));
        p = end + 1;
    }
    return NULL;
}

static int hexv(char c) { return isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10); }

void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            *o++ = (char)(hexv(s[1]) << 4 | hexv(s[2]));
            s += 2;
        } else *o++ = *s == '+' ? ' ' : *s;
    }
    *o = 0;
}

char *form_value(const char *body, const char *key) {
    size_t n = strlen(key);
    for (const char *p = body; p && *p;) {
        size_t w = strcspn(p, "&");
        if (w > n && p[n] == '=' && !strncmp(p, key, n)) {
            char *v = xstrndup(p + n + 1, w - n - 1);
            if (v) url_decode(v);
            return v;
        }
        p += w;
        if (*p) p++;
    }
    return NULL;
}

int64_t parse_clock_ms(const char *s) {
    if (!s) return -1;
    unsigned h, m, sec;
    int n = 0;
    s += strspn(s, " ");
    if (!isdigit((unsigned char)*s) || sscanf(s, "%5u:%2u:%2u%n", &h, &m, &sec, &n) != 3 || m > 59 || sec > 59) return -1;
    int64_t ms = ((int64_t)h * 3600 + m * 60 + sec) * 1000;
    if (s[n] == '.') {
        int scale = 100;
        for (const char *p = s + n + 1; isdigit((unsigned char)*p) && scale; p++, scale /= 10) ms += (*p - '0') * scale;
    } else if (s[n] && s[n] != ' ') return -1;
    return ms;
}

void format_clock(char out[16], int64_t ms) {
    if (ms < 0) ms = 0;
    unsigned t = (unsigned)(ms / 1000 % 3600000);
    snprintf(out, 16, "%02u:%02u:%02u", t / 3600, t / 60 % 60, t % 60);
}
