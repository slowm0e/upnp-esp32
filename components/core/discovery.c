// How the speaker is found: SSDP for Tempus, and a tiny mDNS responder for http://<name>.local/.
#include "app.h"
#include "port.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_AGE 1800
#define ALIVE_MS (14 * 60 * 1000)

static const char *const targets[] = {
    "upnp:rootdevice", NULL /* the UDN */, "urn:schemas-upnp-org:device:MediaRenderer:1",
    "urn:schemas-upnp-org:service:AVTransport:1", "urn:schemas-upnp-org:service:RenderingControl:1",
    "urn:schemas-upnp-org:service:ConnectionManager:1"};
#define TARGETS 6

static void usn(const app *a, int i, char *out, size_t cap) {
    if (targets[i]) snprintf(out, cap, "%s::%s", a->udn, targets[i]);
    else snprintf(out, cap, "%s", a->udn);
}

static bool header(const char *packet, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    for (const char *p = packet; (p = strchr(p, '\n')); ) {
        p++;
        if (strncasecmp(p, name, n) || p[n] != ':') continue;
        p += n + 1;
        p += strspn(p, " \t");
        size_t w = strcspn(p, "\r\n");
        while (w && p[w - 1] == ' ') w--;
        if (w >= cap) w = cap - 1;
        memcpy(out, p, w);
        out[w] = 0;
        return true;
    }
    return false;
}

int ssdp_answer(app *a, const char *packet, const char *ip, sbuf out[], int max, int *mx) {
    char st[96], man[32], num[8] = "";
    if (strncmp(packet, "M-SEARCH ", 9) || !header(packet, "ST", st, sizeof st) ||
        !header(packet, "MAN", man, sizeof man) || !strstr(man, "ssdp:discover")) return 0;
    header(packet, "MX", num, sizeof num);
    *mx = atoi(num);
    int n = 0;
    for (int i = 0; i < TARGETS && n < max; i++) {
        const char *t = targets[i] ? targets[i] : a->udn;
        if (strcmp(st, "ssdp:all") && strcmp(st, t)) continue;
        char u[128];
        usn(a, i, u, sizeof u);
        out[n] = (sbuf){0};
        sb_fmt(&out[n++], "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=%d\r\nEXT:\r\nLOCATION: http://%s:%d/desc.xml\r\n"
                          "SERVER: FreeRTOS UPnP/1.0 tempus-speaker/%s\r\nST: %s\r\nUSN: %s\r\n\r\n",
               MAX_AGE, ip, a->http_port, a->version, t, u);
    }
    return n;
}

static struct sockaddr_in group(const char *ip, int port) {
    struct sockaddr_in s = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    inet_pton(AF_INET, ip, &s.sin_addr);
    return s;
}

static void announce(app *a, int fd, const char *ip, bool alive) {
    struct sockaddr_in to = group("239.255.255.250", a->ssdp_port);
    for (int i = 0; i < TARGETS; i++) {
        char u[128];
        usn(a, i, u, sizeof u);
        sbuf b = {0};
        sb_fmt(&b, "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nNT: %s\r\nNTS: %s\r\nUSN: %s\r\n",
               targets[i] ? targets[i] : a->udn, alive ? "ssdp:alive" : "ssdp:byebye", u);
        if (alive) sb_fmt(&b, "CACHE-CONTROL: max-age=%d\r\nLOCATION: http://%s:%d/desc.xml\r\nSERVER: FreeRTOS UPnP/1.0 tempus-speaker/%s\r\n",
                          MAX_AGE, ip, a->http_port, a->version);
        sb_add(&b, "\r\n");
        if (!b.oom) sendto(fd, b.s, b.len, 0, (struct sockaddr *)&to, sizeof to);
        sb_free(&b);
    }
}

void app_bye(app *a) {
    char ip[16];
    int fd = port_local_ip(ip) ? socket(AF_INET, SOCK_DGRAM, 0) : -1;
    if (fd < 0) return;
    announce(a, fd, ip, false);
    close(fd);
}

// ---------------------------------------------------------------- mDNS

int mdns_answer(const uint8_t *q, int len, const char *hostname, const uint8_t ip[4], bool legacy, uint8_t *out, int cap) {
    if (len < 12 || (q[2] & 0x80)) return 0;            // too short, or an answer and not a question
    int count = q[4] << 8 | q[5], at = 12;
    size_t hl = strlen(hostname);
    bool hit = false;
    for (int i = 0; i < count && at < len && !hit; i++) {
        int label = 0;
        bool match = true;
        while (at < len && q[at]) {
            int n = q[at];
            if (n >= 0xC0) { match = false; at++; break; }      // compressed: never the first question for us
            if (at + 1 + n > len) return 0;
            const char *t = (const char *)q + at + 1;
            if (label == 0) match = match && (size_t)n == hl && !strncasecmp(t, hostname, hl);
            else if (label == 1) match = match && n == 5 && !strncasecmp(t, "local", 5);
            else match = false;
            label++;
            at += 1 + n;
        }
        at++;
        if (at + 4 > len) return 0;
        int type = q[at] << 8 | q[at + 1];
        at += 4;
        hit = match && label == 2 && (type == 1 || type == 28 || type == 255);
    }
    if (!hit) return 0;

    // An A record, and an NSEC saying "there is nothing but A", which saves phones the wait for IPv6.
    int need = 12 + (1 + (int)hl + 7) + (legacy ? 4 : 0) + 2 + 14 + 2 + 10 + 5;
    if (need > cap || hl > 63) return 0;
    uint8_t *o = out;
    memset(o, 0, 12);
    if (legacy) { o[0] = q[0]; o[1] = q[1]; o[5] = 1; }
    o[2] = 0x84;
    o[7] = 1;                                           // one answer
    o[11] = 1;                                          // one additional
    o += 12;
    *o++ = (uint8_t)hl;
    memcpy(o, hostname, hl); o += hl;
    memcpy(o, "\x05local", 7); o += 7;                  // with its zero
    if (legacy) { memcpy(o, "\0\1\0\1\xC0\x0C", 6); o += 6; }
    uint8_t cls = legacy ? 0 : 0x80;                    // "flush your cache" is not for plain DNS clients
    memcpy(o, "\0\1", 2); o += 2; *o++ = cls; *o++ = 1;
    memcpy(o, legacy ? "\0\0\0\x0A" : "\0\0\0\x78", 4); o += 4;
    memcpy(o, "\0\4", 2); o += 2;
    memcpy(o, ip, 4); o += 4;
    memcpy(o, "\xC0\x0C\0\x2F", 4); o += 4; *o++ = cls; *o++ = 1;
    memcpy(o, legacy ? "\0\0\0\x0A" : "\0\0\0\x78", 4); o += 4;
    memcpy(o, "\0\5\xC0\x0C\0\1\x40", 7); o += 7;
    return (int)(o - out);
}

// ---------------------------------------------------------------- the thread

static int open_group(const char *addr, int port, const char *ip, int ttl) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct ip_mreq mr;
    inet_pton(AF_INET, addr, &mr.imr_multiaddr);
    inet_pton(AF_INET, ip, &mr.imr_interface);
    if (bind(fd, (struct sockaddr *)&any, sizeof any) || setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr)) {
        LOGW("cannot listen on %s:%d (%d)", addr, port, errno);
        close(fd);
        return -1;
    }
    uint8_t t = (uint8_t)ttl;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &t, sizeof t);
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &mr.imr_interface, sizeof mr.imr_interface);
    return fd;
}

typedef struct { uint64_t at; struct sockaddr_in to; sbuf msg; } later;
#define LATER 24

static void on_ssdp(app *a, int fd, const char *ip, later *queue) {
    char buf[1024];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0) return;
    buf[n] = 0;
    sbuf out[TARGETS];
    int mx = 0;
    int k = ssdp_answer(a, buf, ip, out, TARGETS, &mx);
    // Spread over at most 300 ms: polite to a busy network, and well inside Tempus's 3 seconds.
    // Every answer goes out twice, since Wi-Fi drops some of these packets.
    uint32_t first = mx > 0 ? port_random() % 300 : 0;
    for (int i = 0; i < k; i++) {
        for (int copy = 0; copy < 2; copy++)
            for (int j = 0; j < LATER; j++) {
                if (queue[j].msg.s) continue;
                queue[j] = (later){port_ms() + first + (uint64_t)(i * 10 + copy * 200), from, {0}};
                sb_add(&queue[j].msg, sb_str(&out[i]));
                break;
            }
        sb_free(&out[i]);
    }
}

static void on_mdns(app *a, int fd, const char *ip) {
    uint8_t in[512], out[160], addr[4];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(fd, in, sizeof in, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0) return;
    char host[33];
    pthread_mutex_lock(&a->m);
    memcpy(host, a->hostname, sizeof host);
    pthread_mutex_unlock(&a->m);
    inet_pton(AF_INET, ip, addr);
    bool legacy = ntohs(from.sin_port) != 5353;
    int len = mdns_answer(in, (int)n, host, addr, legacy, out, sizeof out);
    if (len <= 0) return;
    struct sockaddr_in to = legacy ? from : group("224.0.0.251", a->mdns_port);
    sendto(fd, out, (size_t)len, 0, (struct sockaddr *)&to, sizeof to);
}

void *discovery_main(void *arg) {
    app *a = arg;
    static later queue[LATER];
    int ssdp = -1, mdns = -1;
    char ip[16] = "", now_ip[16];
    uint64_t next_alive = 0;
    int bursts = 0;
    for (;;) {
        bool online = port_local_ip(now_ip);
        if (!online || strcmp(ip, now_ip)) {        // offline, or a new address: start over
            if (ssdp >= 0) close(ssdp);
            if (mdns >= 0) close(mdns);
            ssdp = mdns = -1;
            ip[0] = 0;
            if (!online) { port_sleep_ms(500); continue; }
            strcpy(ip, now_ip);
            next_alive = 0;
            bursts = 3;
        }
        if (ssdp < 0) ssdp = open_group("239.255.255.250", a->ssdp_port, ip, 4);
        if (mdns < 0 && a->mdns_port) mdns = open_group("224.0.0.251", a->mdns_port, ip, 255);
        if (ssdp < 0) { port_sleep_ms(1000); continue; }

        pthread_mutex_lock(&a->m);
        if (a->announce) { a->announce = false; bursts = 2; next_alive = 0; }
        pthread_mutex_unlock(&a->m);
        uint64_t now = port_ms();
        if (now >= next_alive) {
            announce(a, ssdp, ip, true);
            next_alive = now + (bursts > 0 && --bursts > 0 ? 1000 : ALIVE_MS);
        }
        for (int i = 0; i < LATER; i++) {
            if (!queue[i].msg.s || queue[i].at > now) continue;
            sendto(ssdp, queue[i].msg.s, queue[i].msg.len, 0, (struct sockaddr *)&queue[i].to, sizeof queue[i].to);
            sb_free(&queue[i].msg);
        }
        fd_set f;
        FD_ZERO(&f);
        FD_SET(ssdp, &f);
        if (mdns >= 0) FD_SET(mdns, &f);
        struct timeval tv = {0, 50 * 1000};
        if (select((ssdp > mdns ? ssdp : mdns) + 1, &f, NULL, NULL, &tv) <= 0) continue;
        if (FD_ISSET(ssdp, &f)) on_ssdp(a, ssdp, ip, queue);
        if (mdns >= 0 && FD_ISSET(mdns, &f)) on_mdns(a, mdns, ip);
    }
    return NULL;
}
