// Tests of the parts that need no network.
#include "app.h"
#include "improv.h"
#include "stream_url.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed, count;
#define CHECK(x) do { count++; if (!(x)) { failed++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)
static bool eq_free(char *got, const char *want) {
    bool ok = got && want ? !strcmp(got, want) : !got && !want;
    if (!ok) printf("  got  %s\n  want %s\n", got ? got : "(null)", want ? want : "(null)");
    free(got);
    return ok;
}

static void urls(void) {
    ts_config c = {.max_bitrate = 192};
    const char *https = "https://music.example.com/rest/stream?u=me&s=ab&t=cd&v=1.15&c=Tempus&maxBitRate=0&format=raw&id=42";
    CHECK(eq_free(url_for_fetch(https, &c, 0, false), "https://music.example.com/rest/stream?u=me&s=ab&t=cd&v=1.15&c=Tempus&id=42&format=mp3&maxBitRate=192"));
    strcpy(c.server_url, "http://192.168.1.10:4747");
    CHECK(eq_free(url_for_fetch(https, &c, 0, false), "http://192.168.1.10:4747/rest/stream?u=me&s=ab&t=cd&v=1.15&c=Tempus&id=42&format=mp3&maxBitRate=192"));
    CHECK(eq_free(url_for_fetch(https, &c, 90, false), "http://192.168.1.10:4747/rest/stream?u=me&s=ab&t=cd&v=1.15&c=Tempus&id=42&format=mp3&maxBitRate=192&timeOffset=90"));
    CHECK(eq_free(url_for_fetch("http://h/music/rest/stream.view?timeOffset=30&id=1&estimateContentLength=true", &c, 60, false),
                  "http://192.168.1.10:4747/rest/stream.view?id=1&format=mp3&maxBitRate=192&timeOffset=90"));
    // A parameter whose name only contains "format" stays, and so does a value with an encoded '&'.
    CHECK(eq_free(url_for_fetch("http://h/rest/stream?xformat=1&u=a%26format=b", &c, 0, false),
                  "http://192.168.1.10:4747/rest/stream?xformat=1&u=a%26format=b&format=mp3&maxBitRate=192"));
    // Radio stations and other servers are left alone.
    CHECK(eq_free(url_for_fetch("http://radio.example/live.mp3?format=raw", &c, 0, false), "http://radio.example/live.mp3?format=raw"));
    CHECK(eq_free(url_for_fetch("http://evil/x?y=/rest/stream", &c, 0, false), "http://evil/x?y=/rest/stream"));
    CHECK(!url_is_subsonic("http://h/rest/streamer?id=1") && !url_is_subsonic("") && !url_is_subsonic("nonsense"));
    c.keep_format = true;
    CHECK(eq_free(url_for_fetch("http://h/rest/stream?format=mp3&maxBitRate=128&id=1", &c, 0, false), "http://192.168.1.10:4747/rest/stream?format=mp3&maxBitRate=128&id=1"));
    CHECK(eq_free(url_for_fetch("http://h/rest/stream?format=raw&maxBitRate=0&id=pe-7", &c, 60, true), "http://192.168.1.10:4747/rest/stream?id=pe-7&format=mp3&timeOffset=60"));
    CHECK(eq_free(url_redacted(https), "https://music.example.com/rest/stream"));
    CHECK(eq_free(url_redacted("http://bob:secret@radio/x@y?p=1"), "http://radio/x@y"));
}

static void xml(void) {
    const char *b = "<s:Body><u:SetAVTransportURI xmlns:u=\"x\"><InstanceID>0</InstanceID><CurrentURI>http://h/a?b=1&amp;c=2</CurrentURI>"
                    "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;dc:title&gt;Tom &amp;amp; J&lt;/dc:title&gt;&lt;res protocolInfo=\"a:b\" duration=\"0:03:45\"&gt;u&lt;/res&gt;</CurrentURIMetaData></u:SetAVTransportURI>";
    CHECK(eq_free(xml_text(b, "CurrentURI"), "http://h/a?b=1&c=2"));
    char *m = xml_text(b, "CurrentURIMetaData");
    CHECK(eq_free(xml_text(m, "title"), "Tom & J"));
    char *d = xml_attr(m, "res", "duration");
    CHECK(parse_clock_ms(d) == 225000);
    free(d);
    free(m);
    CHECK(eq_free(xml_text("<a/>", "a"), ""));
    CHECK(eq_free(xml_text("<a>x", "a"), NULL));
    CHECK(eq_free(xml_text("<ab>x</ab><a>y</a>", "a"), "y"));
    CHECK(eq_free(xml_text("<a>&#230;&#x1F3B5;&bogus;&#0;</a>", "a"), "æ🎵&bogus;&#0;"));
    CHECK(eq_free(xml_attr("<res broken", "res", "duration"), NULL));
    CHECK(eq_free(xml_attr("<res duration=\"1", "res", "duration"), NULL));
    CHECK(parse_clock_ms("00:01:02.500") == 62500 && parse_clock_ms("0:61:00") == -1 && parse_clock_ms("x") == -1 &&
          parse_clock_ms("") == -1 && parse_clock_ms("-1:00:00") == -1 && parse_clock_ms("NOT_IMPLEMENTED") == -1);
    char *f = form_value("a=1&name=K%C3%B8kken+2&b=", "name");
    CHECK(eq_free(f, "Køkken 2"));
    CHECK(eq_free(form_value("aname=1", "name"), NULL));
}

static void settings(void) {
    char h[33];
    config_hostname("Køkken & Bad", h, sizeof h); CHECK(!strcmp(h, "koekken-bad"));
    config_hostname("  ♫  ", h, sizeof h); CHECK(!strcmp(h, "esp-speaker"));
    config_hostname("A very long name that goes on and on for ever", h, sizeof h); CHECK(strlen(h) <= 32);
    ts_config c = {.name = " ", .server_url = "https://x", .max_bitrate = 9999, .vol_start = 90, .vol_max = 50, .channels = 9};
    config_sanitize(&c);
    CHECK(!strcmp(c.name, "ESP Speaker") && !*c.server_url && c.max_bitrate == 320 && c.vol_start == 50 && c.channels == CH_STEREO);
    strcpy(c.server_url, "http://10.0.0.2:4533/music//");
    config_sanitize(&c);
    CHECK(!strcmp(c.server_url, "http://10.0.0.2:4533/music"));
    char cut[5];
    copy_str(cut, sizeof cut, "abcø"); CHECK(!strcmp(cut, "abc"));
}

static void volume(void) {
    CHECK(player_gain(0) == 0 && player_gain(100) == 1 && player_gain(-5) == 0);
    CHECK(fabsf(20 * log10f(player_gain(50)) + 25) < 0.2f && fabsf(20 * log10f(player_gain(1)) + 60) < 0.1f);
    for (int v = 1; v <= 100; v++) CHECK(player_gain(v) > player_gain(v - 1));
}

static void improv(void) {
    improv_parser p = {0};
    improv_command c;
    uint8_t good[] = "IMPROV\x01\x03\x0E\x01\x0C\x04" "Home" "\x06" "secret";
    uint8_t sum = 0;
    int n = 9 + 14, hits = 0, r = 0;
    for (int i = 0; i < n; i++) sum = (uint8_t)(sum + good[i]);
    const char *noise = "I (123) wifi: IMIMPRO\n";
    for (const char *s = noise; *s; s++) hits += improv_feed(&p, (uint8_t)*s, &c) != 0;
    for (int i = 0; i < n; i++) hits += improv_feed(&p, good[i], &c) != 0;
    r = improv_feed(&p, sum, &c);
    CHECK(!hits && r == 1 && c.cmd == IMPROV_CMD_WIFI && !strcmp(c.ssid, "Home") && !strcmp(c.password, "secret"));
    for (int i = 0; i < n; i++) improv_feed(&p, good[i], &c);
    CHECK(improv_feed(&p, (uint8_t)(sum + 1), &c) == -1);
    good[11] = 40;      // a name longer than the packet
    sum = 0;
    for (int i = 0; i < n; i++) { sum = (uint8_t)(sum + good[i]); improv_feed(&p, good[i], &c); }
    CHECK(improv_feed(&p, sum, &c) == -1);
    srand(1);           // random bytes must never crash or read outside the packet
    for (int k = 0; k < 20000; k++) {
        uint8_t b[300];
        int len = rand() % 40, total = 9 + len;
        memcpy(b, "IMPROV\x01\x03", 8);
        b[8] = (uint8_t)len;
        uint8_t s = 0;
        for (int i = 9; i < total; i++) b[i] = (uint8_t)(rand() % 48);
        if (len > 1) { b[9] = 1; b[10] = (uint8_t)(len - 2); }
        for (int i = 0; i < total; i++) { s = (uint8_t)(s + b[i]); improv_feed(&p, b[i], &c); }
        r = improv_feed(&p, s, &c);
        CHECK(r != 1 || strlen(c.ssid) <= 32);
    }
}

static void mdns(void) {
    uint8_t ip[4] = {192, 168, 1, 50}, out[160];
    uint8_t q[] = "\x12\x34\0\0\0\1\0\0\0\0\0\0\7KITCHEN\5local\0\0\1\0\1";
    int n = mdns_answer(q, sizeof q - 1, "kitchen", ip, false, out, sizeof out);
    CHECK(n > 0 && out[2] == 0x84 && out[7] == 1 && out[11] == 1 && memmem(out, (size_t)n, ip, 4));
    n = mdns_answer(q, sizeof q - 1, "kitchen", ip, true, out, sizeof out);
    CHECK(n > 0 && out[0] == 0x12 && out[1] == 0x34 && out[5] == 1);
    CHECK(!mdns_answer(q, sizeof q - 1, "kitche", ip, false, out, sizeof out));
    for (int i = 0; i < (int)sizeof q - 1; i++) mdns_answer(q, i, "kitchen", ip, false, out, sizeof out);
    srand(2);
    for (int k = 0; k < 20000; k++) {
        uint8_t *r = malloc(64);       // its own block, so the address sanitizer sees any overrun
        int len = rand() % 64;
        for (int i = 0; i < len; i++) r[i] = (uint8_t)(rand() % (k % 2 ? 256 : 9));
        if (len > 5) { r[2] = 0; r[4] = 0; r[5] = 3; }
        uint8_t *exact = malloc((size_t)len + 1);
        memcpy(exact, r, (size_t)len);
        exact = realloc(exact, (size_t)(len ? len : 1));
        mdns_answer(exact, len, "kitchen", ip, false, out, sizeof out);
        free(exact);
        free(r);
    }
}

int main(void) {
    urls(); xml(); settings(); volume(); improv(); mdns();
    printf("%d checks, %d failed\n", count, failed);
    return failed != 0;
}
