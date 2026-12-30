// The Improv conversation over stdin/stdout, for improv.test.mjs.
#include "improv.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static bool online;
static void w(void *a, const uint8_t *d, int n) { (void)a; printf("I (12) wifi: half a log line"); fflush(stdout); if (write(1, d, (size_t)n) < 0) return; }
static bool conn(void *a, const char *s, const char *p) { (void)a; return online = !strcmp(s, "Hjemme æøå") && !strcmp(p, "kode 123"); }
static bool url(void *a, char *o, int cap) { (void)a; snprintf(o, (size_t)cap, "http://192.168.1.50/"); return online; }
static void scan(void *a, void (*f)(void *, const char *, int, bool), void *c) { (void)a; f(c, "Hjemme æøå", -50, true); f(c, "Open", -80, false); }
static void name(void *a, char *o, int cap) { (void)a; snprintf(o, (size_t)cap, "ESP Speaker"); }
int main(void) {
    improv_parser p = {0};
    improv_io io = {w, conn, url, scan, "1.0.0", "ESP32-S3", name, 0};
    for (int c; (c = getchar()) != EOF;) improv_input(&p, &io, (uint8_t)c);
    return 0;
}
