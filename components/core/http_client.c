#include "http_client.h"
#include "port.h"
#include "util.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CONNECT_MS 5000
#define READ_MS 15000
// The first byte may take long: a server that converts a podcast from the middle has to read its way
// there, and gonic lets a second request for the same track wait until the first one is done.
#define FIRST_BYTE_MS 60000
#define SLICE_MS 200

const char *http_err_text(int err) {
    switch (err) {
    case HTTP_ABORTED: return "cancelled";
    case HTTP_BAD_URL: return "the address is not a valid URL";
    case HTTP_NO_TLS: return "https is not supported: enter the server's local address in the settings";
    case HTTP_NO_HOST: return "the server name could not be found";
    case HTTP_NO_CONNECT: return "could not connect to the server";
    case HTTP_BROKEN: return "the connection was lost";
    default: return "unknown error";
    }
}

bool url_split(const char *url, url_parts *u) {
    memset(u, 0, sizeof *u);
    if (!strncasecmp(url, "http://", 7)) { url += 7; u->port = 80; }
    else if (!strncasecmp(url, "https://", 8)) { url += 8; u->port = 443; u->tls = true; }
    else return false;
    size_t n = strcspn(url, "/?#");
    u->path = url + n;
    for (size_t i = n; i-- > 0;) if (url[i] == '@') { url += i + 1; n -= i + 1; break; }
    size_t h;
    if (*url == '[') {          // [IPv6]
        const char *e = memchr(url, ']', n);
        if (!e) return false;
        h = (size_t)(e - url) - 1;
        if (!h || h >= sizeof u->host) return false;
        memcpy(u->host, url + 1, h);
        h += 2;
    } else {
        h = strcspn(url, ":/?#");
        if (!h || h >= sizeof u->host) return false;
        memcpy(u->host, url, h);
    }
    for (const char *p = u->host; *p; p++) if ((unsigned char)*p <= ' ') return false;
    if (h < n) {
        if (url[h] != ':') return false;
        if (h + 1 < n) u->port = atoi(url + h + 1);
    }
    return u->port > 0 && u->port < 65536;
}

// 1 ready, 0 timeout, HTTP_ABORTED, HTTP_BROKEN
static int wait_fd(int fd, bool write, int ms, http_abort_fn abort, void *arg) {
    uint64_t end = port_ms() + (uint64_t)ms;
    for (;;) {
        if (abort && abort(arg)) return HTTP_ABORTED;
        uint64_t now = port_ms();
        if (now >= end) return 0;
        int slice = end - now < SLICE_MS ? (int)(end - now) : SLICE_MS;
        fd_set f;
        FD_ZERO(&f);
        FD_SET(fd, &f);
        struct timeval tv = {0, slice * 1000};
        int r = select(fd + 1, write ? NULL : &f, write ? &f : NULL, NULL, &tv);
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return HTTP_BROKEN;
    }
}

static int dial(const char *host, int port, int ms, http_abort_fn abort, void *arg) {
    char service[8];
    snprintf(service, sizeof service, "%d", port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *list = NULL;
    if (getaddrinfo(host, service, &hints, &list) || !list) return HTTP_NO_HOST;
    int result = HTTP_NO_CONNECT;
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        int r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r && errno == EINPROGRESS) {
            r = wait_fd(fd, true, ms, abort, arg);
            if (r == HTTP_ABORTED) { close(fd); result = r; break; }
            int e = 0;
            socklen_t l = sizeof e;
            if (r == 1 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) && !e) r = 0;
            else r = -1;
        }
        if (!r) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            result = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(list);
    return result;
}

static int send_all(int fd, const char *p, int n, int ms, http_abort_fn abort, void *arg) {
    while (n > 0) {
        int r = wait_fd(fd, true, ms, abort, arg);
        if (r != 1) return r == HTTP_ABORTED ? r : HTTP_BROKEN;
        ssize_t w = send(fd, p, (size_t)n, MSG_NOSIGNAL);
        if (w < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (w <= 0) return HTTP_BROKEN;
        p += w;
        n -= (int)w;
    }
    return 0;
}

static int raw_recv(http_stream *h, void *dst, int cap) {
    for (;;) {
        int r = wait_fd(h->fd, false, h->wait_ms, h->abort, h->arg);
        if (r != 1) return r == HTTP_ABORTED ? r : HTTP_BROKEN;
        ssize_t n = recv(h->fd, dst, (size_t)cap, 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        return n < 0 ? HTTP_BROKEN : (int)n;
    }
}

static int buffered(http_stream *h, char *dst, int cap) {
    if (h->pos == h->end) {
        if (cap >= (int)sizeof h->buf) return raw_recv(h, dst, cap);    // big read: skip the copy
        int n = raw_recv(h, h->buf, sizeof h->buf);
        if (n <= 0) return n;
        h->pos = 0;
        h->end = n;
    }
    int n = h->end - h->pos < cap ? h->end - h->pos : cap;
    memcpy(dst, h->buf + h->pos, (size_t)n);
    h->pos += n;
    return n;
}

// Reads one line without its CRLF. Overlong lines are cut, not refused.
static int read_line(http_stream *h, char *out, int cap) {
    int n = 0;
    for (int total = 0; total < 16384; total++) {
        char c;
        int r = buffered(h, &c, 1);
        if (r <= 0) return r < 0 ? r : HTTP_BROKEN;
        if (c == '\n') {
            if (n && out[n - 1] == '\r') n--;
            out[n] = 0;
            return n;
        }
        if (n < cap - 1) out[n++] = c;
    }
    return HTTP_BROKEN;
}

static const char *header_is(const char *line, const char *name) {
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) || line[n] != ':') return NULL;
    line += n + 1;
    return line + strspn(line, " \t");
}

static http_err open_once(http_stream *h, const char *url, int64_t from, char **redirect) {
    url_parts u;
    if (!url_split(url, &u)) return HTTP_BAD_URL;
    if (u.tls) return HTTP_NO_TLS;
    int fd = dial(u.host, u.port, CONNECT_MS, h->abort, h->arg);
    if (fd < 0) return (http_err)fd;
    h->fd = fd;
    int rcvbuf = 32 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);

    sbuf b = {0};
    sb_add(&b, "GET ");
    if (*u.path != '/') sb_add(&b, "/");
    sb_addn(&b, u.path, strcspn(u.path, "#"));
    sb_fmt(&b, strchr(u.host, ':') ? " HTTP/1.1\r\nHost: [%s]" : " HTTP/1.1\r\nHost: %s", u.host);
    if (u.port != 80) sb_fmt(&b, ":%d", u.port);
    sb_add(&b, "\r\nUser-Agent: tempus-speaker\r\nAccept: */*\r\nConnection: close\r\n");
    if (from > 0) sb_fmt(&b, "Range: bytes=%lld-\r\n", (long long)from);
    sb_add(&b, "\r\n");
    int r = b.oom ? HTTP_BROKEN : send_all(fd, b.s, (int)b.len, CONNECT_MS, h->abort, h->arg);
    sb_free(&b);
    if (r) return (http_err)r;

    char line[1024];
    do {                        // a 1xx reply comes before the real one
        if ((r = read_line(h, line, sizeof line)) < 0) return (http_err)r;
        if (strncmp(line, "HTTP/1.", 7) || strlen(line) < 12) return HTTP_BROKEN;
        h->status = atoi(line + 9);
        h->length = -1;
        h->chunked = false;
        h->range_start = 0;
        h->type[0] = 0;
        while ((r = read_line(h, line, sizeof line)) > 0) {
            const char *v;
            if ((v = header_is(line, "Content-Length"))) h->length = strtoll(v, NULL, 10);
            else if ((v = header_is(line, "Transfer-Encoding"))) h->chunked = strcasestr(v, "chunked") != NULL;
            else if ((v = header_is(line, "Content-Range"))) sscanf(v, "bytes %lld", (long long *)&h->range_start);
            else if ((v = header_is(line, "Location")) && !*redirect) *redirect = xstrdup(v);
            else if ((v = header_is(line, "Content-Type"))) {
                copy_str(h->type, sizeof h->type, v);
                h->type[strcspn(h->type, "; ")] = 0;
                for (char *c = h->type; *c; c++) *c = (char)tolower((unsigned char)*c);
            }
        }
        if (r < 0) return (http_err)r;
    } while (h->status / 100 == 1);
    h->wait_ms = READ_MS;
    if (h->chunked) h->length = -1;
    h->left = h->chunked ? 0 : h->length;
    return HTTP_OK;
}

http_err http_open(http_stream *h, const char *url, int64_t range_from, http_abort_fn abort, void *arg) {
    char *current = xstrdup(url);
    http_err r = HTTP_BROKEN;
    for (int hop = 0; current && hop < 4; hop++) {
        memset(h, 0, sizeof *h);
        h->fd = -1;
        h->abort = abort;
        h->wait_ms = FIRST_BYTE_MS;
        h->arg = arg;
        char *next = NULL;
        r = open_once(h, current, range_from, &next);
        bool redirect = !r && h->status / 100 == 3 && next && *next;
        if (!redirect) { free(next); break; }
        http_close(h);
        r = HTTP_BROKEN;
        if (*next == '/' && next[1] != '/') {       // relative to the same server
            const char *a = strstr(current, "://") + 3;
            sbuf b = {0};
            sb_addn(&b, current, (size_t)(a - current) + strcspn(a, "/?#"));
            sb_add(&b, next);
            free(next);
            next = b.s;
        }
        free(current);
        current = next;
    }
    free(current);
    if (r) http_close(h);
    return r;
}

int http_read(http_stream *h, void *dst, int cap) {
    if (h->done) return 0;
    if (h->chunked && h->left == 0) {
        char line[64];
        int r = read_line(h, line, sizeof line);
        if (r == 0) r = read_line(h, line, sizeof line);    // the CRLF that ends the chunk before
        if (r < 0) return r;
        char *end;
        long long size = strtoll(line, &end, 16);
        if (end == line || size < 0) return HTTP_BROKEN;
        if (!size) {
            h->done = true;
            return 0;
        }
        h->left = size;
    }
    if (h->left == 0) { h->done = true; return 0; }
    if (h->left > 0 && cap > h->left) cap = (int)h->left;
    int n = buffered(h, dst, cap);
    if (n < 0) return n;
    if (n == 0) {
        if (h->left > 0) return HTTP_BROKEN;        // closed before the declared end
        h->done = true;
        return 0;
    }
    if (h->left > 0) h->left -= n;
    return n;
}

int http_peek(http_stream *h, void *dst, int n) {
    if (h->chunked) return 0;
    if (h->left >= 0 && n > h->left) n = (int)h->left;
    memmove(h->buf, h->buf + h->pos, (size_t)(h->end - h->pos));
    h->end -= h->pos;
    h->pos = 0;
    while (h->end < n) {
        int r = raw_recv(h, h->buf + h->end, (int)sizeof h->buf - h->end);
        if (r < 0) return r;
        if (!r) break;
        h->end += r;
    }
    if (n > h->end) n = h->end;
    memcpy(dst, h->buf, (size_t)n);
    return n;
}

void http_close(http_stream *h) {
    if (h->fd >= 0) close(h->fd);
    h->fd = -1;
}

int http_send(const char *host, int port, const char *data, int len, int timeout_ms) {
    int fd = dial(host, port, timeout_ms, NULL, NULL);
    if (fd < 0) return fd;
    int r = send_all(fd, data, len, timeout_ms, NULL, NULL);
    char buf[64] = {0};
    if (!r) {
        r = wait_fd(fd, false, timeout_ms, NULL, NULL) == 1 && recv(fd, buf, sizeof buf - 1, 0) > 12
            && !strncmp(buf, "HTTP/1.", 7) ? atoi(buf + 9) : HTTP_BROKEN;
    }
    close(fd);
    return r;
}
