// The speaker as a program on a computer: the real core, a plain web server instead of the ESP32's,
// and a sound card that is a file. It keeps real time, so positions and gaps mean something.
//   speaker <http port> <ssdp port> <output.raw> [key=value …]
#include "app.h"
#include "port.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

uint64_t port_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
uint64_t port_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}
void port_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
uint32_t port_random(void) { return (uint32_t)random(); }
void *port_big_alloc(size_t n) { return malloc(n); }
void *port_fast_alloc(size_t n) { return calloc(1, n); }
bool port_thread(const char *name, void *(*fn)(void *), void *arg, int stack, int prio, int core) {
    (void)name; (void)stack; (void)prio; (void)core;
    pthread_t t;
    return !pthread_create(&t, NULL, fn, arg);
}
bool port_local_ip(char out[16]) { strcpy(out, "127.0.0.1"); return true; }
void port_log(char level, const char *fmt, ...) {
    char line[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    fprintf(stderr, "%8.3f %c %s\n", (double)port_ms() / 1000, level, line);
}

// ---- sound card: DMA frames of buffer, drained at the sample rate. File: "R"+rate or "D"+n+samples.
#define DMA 3840
static FILE *raw;
static int rate = 44100;
static double play_until;       // when the buffer will be empty, seconds
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static bool set_rate(int hz) {
    rate = hz;
    int32_t h[2] = {'R', hz};
    fwrite(h, 4, 2, raw);
    return true;
}
static void write_audio(const int32_t *lr, int n) {
    double now = now_s();
    if (play_until < now) {
        if (play_until > 0 && now - play_until > 0.02) port_log('U', "UNDERRUN %.0f ms", (now - play_until) * 1000);
        play_until = now;
    }
    play_until += (double)n / rate;
    double wait = play_until - now - (double)DMA / rate;
    if (wait > 0) usleep((useconds_t)(wait * 1e6));
    int32_t h[2] = {'D', n};
    fwrite(h, 4, 2, raw);
    fwrite(lr, 8, (size_t)n, raw);
}

// ---- web server
static app A;
static void saved(const app_config *c) { port_log('I', "SAVED %s %s", c->name, c->address.fixed ? c->address.ip : "auto"); }
static void network(net_info *n) {
    app_config c;
    app_get_config(&A, &c);
    *n = (net_info){.now = {c.address.fixed, "192.168.0.31", "255.255.255.0", "192.168.0.1", "192.168.0.1"}, .ssid = "Home", .mac = "aa:bb:cc:dd:ee:ff", .rssi = -49};
}
static bool ip_taken(const char *ip) { return !strcmp(ip, "192.168.0.10"); }

static void head(const char *buf, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    *out = 0;
    for (const char *p = buf; (p = strstr(p, "\r\n")) && p[2] != '\r';) {
        p += 2;
        if (strncasecmp(p, name, n) || p[n] != ':') continue;
        p += n + 1;
        p += strspn(p, " ");
        size_t w = strcspn(p, "\r");
        if (w >= cap) w = cap - 1;
        memcpy(out, p, w);
        out[w] = 0;
        return;
    }
}

static void *client(void *arg) {
    int fd = (int)(intptr_t)arg;
    char *buf = malloc(70000);
    int n = 0;
    for (;;) {
        char *end;
        buf[n] = 0;
        while (!(end = strstr(buf, "\r\n\r\n"))) {
            ssize_t r = n < 65000 ? recv(fd, buf + n, (size_t)(65000 - n), 0) : 0;
            if (r <= 0) goto done;
            n += (int)r;
            buf[n] = 0;
        }
        char len[16];
        head(buf, "Content-Length", len, sizeof len);
        int total = (int)(end - buf) + 4 + atoi(len);
        if (total > 65000) goto done;
        while (n < total) {
            ssize_t r = recv(fd, buf + n, (size_t)(total - n), 0);
            if (r <= 0) goto done;
            n += (int)r;
        }
        char keep = buf[total];
        buf[total] = 0;
        request rq = {.body = end + 4};
        char method[16], path[512];
        sscanf(buf, "%15s %511s", method, path);
        path[strcspn(path, "?")] = 0;
        rq.path = path;
        rq.method = !strcmp(method, "GET") ? M_GET : !strcmp(method, "POST") ? M_POST : !strcmp(method, "SUBSCRIBE") ? M_SUBSCRIBE
                  : !strcmp(method, "UNSUBSCRIBE") ? M_UNSUBSCRIBE : M_OTHER;
        strcpy(rq.peer, "127.0.0.1");
        head(buf, "SOAPAction", rq.soap_action, sizeof rq.soap_action);
        head(buf, "CALLBACK", rq.callback, sizeof rq.callback);
        head(buf, "SID", rq.sid, sizeof rq.sid);
        head(buf, "NT", rq.nt, sizeof rq.nt);
        head(buf, "TIMEOUT", rq.timeout, sizeof rq.timeout);
        head(buf, "X-Speaker", rq.x_speaker, sizeof rq.x_speaker);
        response rs;
        app_handle(&A, &rq, &rs);
        const char *body = rs.fixed ? rs.fixed : sb_str(&rs.body);
        sbuf o = {0};
        sb_fmt(&o, "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\n", rs.status, rs.type, strlen(body));
        if (*rs.sid) sb_fmt(&o, "SID: %s\r\nTIMEOUT: %s\r\n", rs.sid, rs.timeout);
        sb_add(&o, "\r\n");
        sb_add(&o, body);
        send(fd, o.s, o.len, MSG_NOSIGNAL);
        sb_free(&o);
        sb_free(&rs.body);
        buf[total] = keep;
        memmove(buf, buf + total, (size_t)(n - total));
        n -= total;
    }
done:
    free(buf);
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    srandom((unsigned)time(NULL) ^ (unsigned)getpid());
    A.cfg = (app_config){.name = "Køkken", .format = FMT_MP3, .max_bitrate = 192, .vol_start = 30, .vol_max = 100};
    int ring = 1280 * 1024;
    for (int i = 4; i < argc; i++) {
        char *v = strchr(argv[i], '=');
        *v++ = 0;
        if (!strcmp(argv[i], "server")) copy_str(A.cfg.server_url, sizeof A.cfg.server_url, v);
        if (!strcmp(argv[i], "channels")) A.cfg.mono = !strcmp(v, "mono");
        if (!strcmp(argv[i], "loudness")) A.cfg.loudness = atoi(v);
        if (!strcmp(argv[i], "volmax")) A.cfg.vol_max = atoi(v);
        if (!strcmp(argv[i], "volstart")) A.cfg.vol_start = atoi(v);
        if (!strcmp(argv[i], "format")) format_parse(v, &A.cfg.format);
        if (!strcmp(argv[i], "ring")) ring = atoi(v);
    }
    A.http_port = atoi(argv[1]);
    A.ssdp_port = atoi(argv[2]);
    strcpy(A.udn, "uuid:7e3b5c1a-0000-4000-8000-aabbccddeeff");
    strcpy(A.version, "test");
    A.save_config = saved;
    A.network = network;
    A.ip_taken = ip_taken;
    raw = fopen(argv[3], "wb");
    audio_ops ops = {set_rate, write_audio, DMA};
    if (!raw || !app_start(&A, &ops, ring)) return 1;

    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)A.http_port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 16)) { perror("bind"); return 1; }
    fprintf(stderr, "READY\n");
    for (;;) {
        int fd = accept(s, NULL, NULL);
        pthread_t t;
        if (fd >= 0 && !pthread_create(&t, NULL, client, (void *)(intptr_t)fd)) pthread_detach(t);
    }
}
