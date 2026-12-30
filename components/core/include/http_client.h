// A small HTTP/1.1 GET client on plain sockets. No TLS on purpose: https URLs are turned into
// http on the LAN before they get here (see stream_url.h).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef bool (*http_abort_fn)(void *arg);   // polled at least every 200 ms

typedef struct {
    int fd;
    int status;
    int64_t length;         // Content-Length, -1 when not declared
    int64_t range_start;    // from Content-Range on a 206
    char type[48];          // Content-Type, lower case, without parameters
    // private
    int64_t left;
    bool chunked, done;
    char buf[1024];
    int pos, end, wait_ms;
    http_abort_fn abort;
    void *arg;
} http_stream;

typedef enum {
    HTTP_OK = 0, HTTP_ABORTED = -1, HTTP_BAD_URL = -2, HTTP_NO_TLS = -3, HTTP_NO_HOST = -4,
    HTTP_NO_CONNECT = -5, HTTP_BROKEN = -6
} http_err;

const char *http_err_text(int err);

// Follows up to three redirects. range_from > 0 asks for the rest of the file from that byte.
http_err http_open(http_stream *h, const char *url, int64_t range_from, http_abort_fn abort, void *arg);
// >0 bytes, 0 at the proper end of the body, <0 an http_err (a cut connection is HTTP_BROKEN).
int http_read(http_stream *h, void *dst, int cap);
// Copies the first bytes of the body without taking them. Only for a body that is not chunked.
int http_peek(http_stream *h, void *dst, int n);
void http_close(http_stream *h);

// Sends one request and reads the status line. For event NOTIFYs. Returns the status or an http_err.
int http_send(const char *host, int port, const char *data, int len, int timeout_ms);

typedef struct { char host[96]; int port; const char *path; bool tls; } url_parts;
bool url_split(const char *url, url_parts *u);
