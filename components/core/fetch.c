// The fetch thread: asks the server for a track in the right format and from the right place, and
// fills the ring with it.
#include "player_parts.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    player *p;
    unsigned gen;
    bool flac;          // FLAC may be played
    source src;
    url_ask ask;
    int pending;        // music already waiting in p->chunk
} fetch_ctx;

static bool fetch_stale(void *arg) {
    fetch_ctx *c = arg;
    return c->p->fetch_gen != c->gen;
}

static bool nap(fetch_ctx *c, int ms) {     // false when cancelled
    for (; ms > 0; ms -= 100) {
        if (fetch_stale(c)) return false;
        port_sleep_ms(100);
    }
    return !fetch_stale(c);
}

static bool ring_put(fetch_ctx *c, const uint8_t *d, int n) {
    player *p = c->p;
    lock(p);
    while (n > 0) {
        while (p->fetch_gen == c->gen && p->wpos - p->rpos >= p->ring_size) pthread_cond_wait(&p->cv, &p->m);
        if (p->fetch_gen != c->gen) { unlock(p); return false; }
        uint32_t room = p->ring_size - (uint32_t)(p->wpos - p->rpos);
        uint32_t at = (uint32_t)(p->wpos % p->ring_size);
        uint32_t k = p->ring_size - at;
        if (k > room) k = room;
        if (k > (uint32_t)n) k = (uint32_t)n;
        memcpy(p->ring + at, d, k);
        if (p->fetch_next) { if (p->next == NEXT_OPENING) p->next = NEXT_STREAMING; }
        else if (!p->first_byte_ms) p->first_byte_ms = port_ms();
        p->wpos += k;
        d += k;
        n -= (int)k;
    }
    unlock(p);
    return true;
}

static bool is_mp3(const char *type) {
    return !*type || !strcmp(type, "audio/mpeg") || !strcmp(type, "audio/mp3") || !strcmp(type, "audio/x-mp3")
        || !strcmp(type, "audio/x-mpeg") || !strcmp(type, "application/octet-stream") || !strcmp(type, "binary/octet-stream");
}

// Servers without a list of file types call a FLAC or M4A file "octet-stream", so look inside.
static bool other_format(const uint8_t *b, int n) {
    return n >= 12 && (!memcmp(b, "fLaC", 4) || !memcmp(b, "OggS", 4) || !memcmp(b, "RIFF", 4) || !memcmp(b, "FORM", 4) ||
                       !memcmp(b + 4, "ftyp", 4) || (b[0] == 0xFF && (b[1] & 0xF6) == 0xF0));     // the last one is AAC
}

static bool is_flac(const char *type) { return !strcmp(type, "audio/flac") || !strcmp(type, "audio/x-flac"); }

// Opens url and checks that the answer can be played. On failure `why` says what went wrong, and *other is
// true when it is music in another format.
static http_err open_checked(fetch_ctx *c, const char *url, int64_t from, bool *other, char *why, size_t cap) {
    http_stream *h = &c->p->http;
    http_err e = HTTP_BROKEN;
    *other = false;
    if (!from) c->src.flac = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        e = http_open(h, url, from, fetch_stale, c);
        // A name that does not resolve is reported at once: Tempus then retries with the IP address.
        if (e == HTTP_OK || e == HTTP_ABORTED || e == HTTP_BAD_URL || e == HTTP_NO_TLS || e == HTTP_NO_HOST) break;
        if (!nap(c, 500)) return HTTP_ABORTED;
    }
    if (e) { snprintf(why, cap, "%s", http_err_text(e)); return e; }
    if (h->status != 200 && h->status != 206) {
        snprintf(why, cap, "the server answered %d", h->status);
    } else if (strstr(h->type, "xml") || strstr(h->type, "json") || !strncmp(h->type, "text/", 5)) {
        // Subsonic reports a wrong login or a missing song as 200 with an XML or JSON body.
        snprintf(why, cap, "the server sent an error message instead of music (login or song not accepted)");
    } else if (!is_mp3(h->type) && !(c->flac && is_flac(h->type))) {
        *other = true;
        snprintf(why, cap, "the server sent %s, and only MP3%s can be played", h->type, c->flac ? " and FLAC" : "");
    } else {
        uint8_t b[FLAC_HEAD];
        bool flac = is_flac(h->type);
        flac_info f;
        int n = from || (!flac && !strncmp(h->type, "audio/", 6)) ? 0 : http_peek(h, b, sizeof b);
        if (n == HTTP_ABORTED) { http_close(h); return HTTP_ABORTED; }
        *other = true;
        if (c->flac && n == FLAC_HEAD && flac_open(b, &f)) {
            if (flac_supported(&f)) {
                *other = false;
                c->src.flac = true;
                c->src.info = f;
                return HTTP_OK;
            }
            snprintf(why, cap, "this FLAC file has %d channels, %d bits and %d Hz, which is more than can be played", f.channels, f.bits, f.rate);
        } else if ((flac && !from) || (n >= 12 && other_format(b, n))) {
            snprintf(why, cap, "the server sent a file that cannot be played");
        } else {
            *other = false;
            return HTTP_OK;
        }
    }
    http_close(h);
    return HTTP_BROKEN;
}

// Builds the URL and opens it. If the server answers with another format, it is asked once more in a
// way that leaves it less choice. c->ask remembers that for the rest of this fetch.
static http_err open_music(fetch_ctx *c, const char *uri, const app_config *cfg, int offset_s, int64_t from,
                           char **url, char *why, size_t cap) {
    for (;;) {
        bool other;
        free(*url);
        *url = url_for_fetch(uri, cfg, offset_s, c->ask);
        if (!*url) { snprintf(why, cap, "not enough memory"); return HTTP_BROKEN; }
        http_err e = open_checked(c, *url, from, &other, why, cap);
        if (!e || !other || c->ask == ASK_ANY_MP3 || !url_is_subsonic(uri)) return e;
        LOGI("%s: asking for a conversion", why);
        c->ask++;
    }
}

static http_err read_all(http_stream *h, uint8_t *dst, int n) {
    for (int r; n > 0; dst += r, n -= r) if ((r = http_read(h, dst, n)) <= 0) return r ? (http_err)r : HTTP_BROKEN;
    return HTTP_OK;
}

static http_err skip_bytes(fetch_ctx *c, int64_t n) {
    http_err e = HTTP_OK;
    for (int k; n > 0 && !e; n -= k) {
        k = n < (int64_t)sizeof c->p->chunk ? (int)n : (int)sizeof c->p->chunk;
        e = read_all(&c->p->http, c->p->chunk, k);
    }
    return e;
}

static int64_t be64(const uint8_t *b) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = v << 8 | b[i];
    return (int64_t)v;
}

// Reads on until a frame begins whose samples lie between lo and hi. Leaves the stream there, with
// what was read too far in p->chunk. 1 found, 0 not found, or an http_err.
static int find_frame(fetch_ctx *c, int64_t lo, int64_t hi, int64_t *at, int64_t *first) {
    uint8_t *d = c->p->chunk;
    int64_t start = *at;
    for (int have = 0;;) {
        int n = http_read(&c->p->http, d + have, (int)sizeof c->p->chunk - have);
        if (n < 0) return n;
        have += n;
        flac_header f;
        for (int i = 0, k; i < have && (k = flac_find(d + i, have - i, &c->src.info, &f)) >= 0; i++) {
            i += k;
            if (f.first < lo || f.first > hi) continue;     // it only looked like one
            memmove(d, d + i, (size_t)(have - i));
            c->pending = have - i;
            *at += i;
            *first = f.first;
            return 1;
        }
        if (!n || *at - start > 4 * FLAC_MAX_FRAME) return 0;
        int keep = have < 15 ? have : 15;
        memmove(d, d + have - keep, (size_t)keep);
        *at += have - keep;
        have = keep;
    }
}

// Goes to offset_ms in a FLAC file that is open at its first byte. Every frame carries its own number,
// so a guess can be checked and made better until it is right. The audio thread then drops the last
// bit, which makes the seek exact to the sample.
static http_err flac_seek(fetch_ctx *c, const char *uri, const app_config *cfg, int64_t offset_ms, int64_t duration_ms,
                          char **url, int64_t *from, int64_t *at_ms, char *why, size_t cap) {
    http_stream *h = &c->p->http;
    const flac_info info = c->src.info;
    int64_t size = h->length, end = info.samples ? info.samples : duration_ms * info.rate / 1000;
    int64_t want = offset_ms * info.rate / 1000;
    *at_ms = 0;
    if (size <= 0 || end <= 0) return HTTP_OK;      // no way to tell where: from the beginning
    if (want >= end) want = end - 1;

    // The blocks before the music: their length, and the two nearest points of a seek table.
    int64_t audio = 4, lo = 0, hi = end, lo_at = 0, hi_at = -1;
    http_err e = skip_bytes(c, 4);
    for (bool last = false; !last && !e;) {
        uint8_t b[18];
        if ((e = read_all(h, b, 4))) break;
        int type = b[0] & 127, len = b[1] << 16 | b[2] << 8 | b[3];
        last = b[0] & 128;
        audio += 4 + len;
        if (type == 3) {
            for (; len >= 18 && !e; len -= 18) {
                if ((e = read_all(h, b, 18))) break;
                int64_t sample = be64(b), at = be64(b + 8);
                if (sample < 0 || at < 0 || at >= size) continue;       // a placeholder
                if (sample <= want && sample >= lo) { lo = sample; lo_at = at; }
                if (sample > want && sample < hi) { hi = sample; hi_at = at; }
            }
        }
        if (last || e) break;
        if (len > 65536) {      // a big cover: jump over it
            http_close(h);
            if ((e = open_music(c, uri, cfg, 0, audio, url, why, cap))) return e;
            if (h->status != 206) break;
        } else e = skip_bytes(c, len);
    }
    http_close(h);
    if (e == HTTP_ABORTED) return e;
    if (e || audio >= size) { snprintf(why, cap, "the FLAC file is damaged"); return HTTP_BROKEN; }
    lo_at += audio;
    hi_at = hi_at < 0 || hi_at + audio > size ? size : hi_at + audio;
    if (lo_at >= hi_at) { lo = 0; lo_at = audio; hi = end; hi_at = size; }

    bool halve = false;         // the last guess did not help much, as in a file with a loud second half
    for (int tries = 0;; tries++) {
        // Aim half a second early: a little too early costs nothing, too late costs another request.
        int64_t aim = want - info.rate / 2, at = lo_at;
        if (halve && tries < 16 && hi_at - lo_at > FLAC_MAX_FRAME) at += (hi_at - lo_at) / 2;
        else if (aim > lo && tries < 16 && hi_at - lo_at > FLAC_MAX_FRAME) at += (int64_t)((double)(hi_at - lo_at) * (double)(aim - lo) / (double)(hi - lo));
        int64_t guess = at, first = 0, width = hi_at - lo_at;
        if ((e = open_music(c, uri, cfg, 0, at, url, why, cap))) return e;
        if (h->status != 206) return HTTP_OK;       // the server cannot do it: from the beginning
        int r = find_frame(c, lo, hi, &at, &first);
        if (r == HTTP_ABORTED) { http_close(h); return HTTP_ABORTED; }
        if (r == 1 && first <= want && (want - first < 2 * info.rate || guess == lo_at)) {
            *from = at;
            *at_ms = offset_ms;
            c->src.target = want;
            return HTTP_OK;
        }
        http_close(h);
        c->pending = 0;
        if (r == 1 && first <= want) { lo = first; lo_at = at; }
        else if (guess > lo_at) { hi = r == 1 ? first : want + 1 > lo + 1 ? want + 1 : lo + 1; hi_at = guess; }
        else if (lo_at > audio) { lo = 0; lo_at = audio; hi = end; hi_at = size; }      // a wrong seek table
        else {
            if (r < 0) snprintf(why, cap, "%s", http_err_text(r));
            else snprintf(why, cap, "the FLAC file is damaged");
            return HTTP_BROKEN;
        }
        halve = hi_at - lo_at > width / 2;
        if (tries > 30) { snprintf(why, cap, "the place could not be found in the FLAC file"); return HTTP_BROKEN; }
    }
}

// Opens the track at offset_ms. *from is the file position of the first byte, *at_ms the time it
// stands for (0 when seeking was not possible).
static http_err open_at(fetch_ctx *c, const char *uri, const app_config *cfg, int64_t offset_ms, int64_t duration_ms,
                        int64_t *total, char **url, int64_t *from, int64_t *at_ms, char *why, size_t cap) {
    http_stream *h = &c->p->http;
    http_err e;
    bool subsonic = url_is_subsonic(uri), raw = cfg->format == FMT_ORIGINAL && subsonic;
    int offset_s = (int)(offset_ms / 1000);
    *from = 0;
    *at_ms = offset_ms;
    if (cfg->format == FMT_MP3 && c->ask == ASK_AS_SET) c->ask = ASK_MP3;
    bool opened = false;
    if (offset_ms > 0 && raw && c->ask == ASK_AS_SET) {
        bool other;
        free(*url);
        if (!(*url = url_for_fetch(uri, cfg, 0, c->ask))) return HTTP_BROKEN;
        e = open_checked(c, *url, 0, &other, why, cap);
        if (e && !other) return e;
        if (e) c->ask = ASK_MP3;        // it has to be converted, and then it can begin at timeOffset
        else opened = true;
    }
    if (offset_ms > 0 && subsonic && !opened) {
        // A converted stream starts at timeOffset. But a server sends an MP3 that is already small
        // enough as the plain file and ignores timeOffset, which shows in an unchanged length.
        if ((e = open_music(c, uri, cfg, offset_s, 0, url, why, cap))) return e;
        int64_t got = h->length;
        if (got < 0) return HTTP_OK;
        if (*total == -2) {
            http_close(h);
            if ((e = open_music(c, uri, cfg, 0, 0, url, why, cap))) return e;
            *total = h->length;
            http_close(h);
            if (got != *total && (e = open_music(c, uri, cfg, offset_s, 0, url, why, cap))) return e;
        }
        if (got != *total) return HTTP_OK;
        http_close(h);
    }
    if (!opened && (e = open_music(c, uri, cfg, 0, 0, url, why, cap))) return e;
    *total = h->length;
    if (offset_ms <= 0) return HTTP_OK;
    if (c->src.flac) return flac_seek(c, uri, cfg, offset_ms, duration_ms, url, from, at_ms, why, cap);
    if (*total > 0 && duration_ms > 0) {
        // A plain file: ask for the byte that lies as far into the audio as the wanted time.
        uint8_t head[10] = {0};
        int n = 0, r = 1;
        while (n < 10 && (r = http_read(h, head + n, 10 - n)) > 0) n += r;
        http_close(h);
        if (r == HTTP_ABORTED) return HTTP_ABORTED;
        int64_t tag = id3_size(head);
        if (tag >= *total) tag = 0;
        int64_t want = tag + (int64_t)((double)(*total - tag) * (double)offset_ms / (double)duration_ms);
        if ((e = open_music(c, uri, cfg, 0, want, url, why, cap))) return e;
        if (h->status == 206) { *from = h->range_start; return HTTP_OK; }
    }
    *at_ms = 0;
    return HTTP_OK;
}

static void fetch_failed(fetch_ctx *c, const char *why, bool got_any) {
    player *p = c->p;
    bool tell = false;
    lock(p);
    if (p->fetch_gen == c->gen) {
        if (p->fetch_next) {
            // Not reported: the queue stops at the end of this track, Tempus then sends the next one
            // itself and gets the error for the right track.
            p->next = NEXT_FAILED;
            p->fetch_next = false;
            p->wpos = p->track_end;
        } else if (got_any) {
            p->track_end = p->wpos;
            p->fail_at_end = true;
            copy_str(p->error, sizeof p->error, why);
        } else {
            drop_session(p);
            set_error(p, why);
            tell = true;
        }
        pthread_cond_broadcast(&p->cv);
    }
    unlock(p);
    LOGW("stream failed: %s", why);
    if (tell) changed(p, PLAYER_CHANGED_TRANSPORT);
}

static void run_fetch(fetch_ctx *c, const char *uri, const app_config *cfg, int64_t offset_ms, int64_t duration_ms, int64_t total) {
    player *p = c->p;
    http_stream *h = &p->http;
    char why[160] = "";
    char *url = NULL;
    int64_t from = 0, at_ms = 0;

    http_err e = open_at(c, uri, cfg, offset_ms, duration_ms, &total, &url, &from, &at_ms, why, sizeof why);
    if (e) {
        if (e != HTTP_ABORTED) fetch_failed(c, why, false);
        free(url);
        return;
    }
    lock(p);
    if (p->fetch_gen == c->gen && !p->fetch_next) {
        p->total_len = total;
        p->base_ms = at_ms;
        p->from_start = from == 0;
    }
    if (p->fetch_gen == c->gen) {
        c->src.file_bytes = from == 0 && at_ms == 0 && h->length > 0 ? h->length : 0;
        int64_t ms = flac_length(&c->src);
        if (ms < 1) ms = duration_ms;
        c->src.bytes_per_s = total > 0 && ms > 0 ? (int)(total * 1000 / ms) : 125000;
        if (p->fetch_next) { p->next_src = c->src; p->next_ask = c->ask; }
        else {
            p->src = c->src;
            p->ask = c->ask;
            if (!p->duration_ms) p->duration_ms = flac_length(&c->src);
        }
    }
    unlock(p);
    char *shown = url_redacted(url);
    LOGI("fetching %s (%s, %lld bytes, from %lld ms)", shown, h->type, (long long)h->length, (long long)at_ms);
    free(shown);

    bool live = h->length < 0 && !duration_ms && !url_is_subsonic(uri);
    int64_t got = c->pending;   // bytes received so far, counted from `from`
    int tries = 0;
    if (c->pending && !ring_put(c, p->chunk, c->pending)) goto out;
    for (;;) {
        int n = http_read(h, p->chunk, sizeof p->chunk);
        if (n > 0) {
            tries = 0;
            got += n;
            if (!ring_put(c, p->chunk, n)) break;
            continue;
        }
        http_close(h);
        if (n == HTTP_ABORTED) break;
        if (n == 0 && !live) {
            if (!got) { fetch_failed(c, "the server sent an empty stream", false); break; }
            lock(p);
            if (p->fetch_gen == c->gen) {
                if (p->fetch_next) { p->next_end = p->wpos; p->next = NEXT_DONE; p->fetch_next = false; }
                else p->track_end = p->wpos;
                pthread_cond_broadcast(&p->cv);
            }
            unlock(p);
            break;
        }
        // The connection broke. What is buffered keeps playing while the rest is fetched again: by
        // range when the server can, otherwise by reading from the start and dropping what we had.
        bool resumed = false;
        while (!resumed && tries < 6) {
            LOGW("connection lost after %lld bytes, trying again", (long long)got);
            if (!nap(c, tries < 4 ? 250 << tries : 4000)) goto out;
            tries++;
            e = http_open(h, url, live ? 0 : from + got, fetch_stale, c);
            if (e == HTTP_ABORTED) goto out;
            if (e) continue;
            if (!live && h->status == 206 && h->range_start == from + got) { resumed = true; continue; }
            if (h->status != 200) { http_close(h); continue; }
            int64_t drop = live ? 0 : from + got;
            while (drop > 0 && (n = http_read(h, p->chunk, drop < (int64_t)sizeof p->chunk ? (int)drop : (int)sizeof p->chunk)) > 0)
                drop -= n;
            if (drop == 0) resumed = true;
            else http_close(h);
        }
        if (!resumed) { fetch_failed(c, "the connection to the server was lost", got > 0); break; }
    }
out:
    http_close(h);
    free(url);
}

void *fetch_main(void *arg) {
    player *p = arg;
    for (;;) {
        lock(p);
        bool next;
        for (;;) {
            next = p->active && !p->fetch_req && p->track_end != NO_END && !p->fail_at_end && p->next == NEXT_IDLE && *p->next_uri;
            if (p->fetch_req || next) break;
            pthread_cond_wait(&p->cv, &p->m);
        }
        fetch_ctx c = {.p = p, .gen = p->fetch_gen, .ask = next ? ASK_AS_SET : p->ask};
        app_config cfg = p->cfg;
        char *uri = xstrdup(next ? p->next_uri : p->uri);
        int64_t offset = next ? 0 : p->fetch_offset_ms;
        int64_t duration = next ? duration_of(p->next_meta) : p->duration_ms;
        int64_t total = next ? -2 : p->total_len;
        p->fetch_req = false;
        p->fetch_next = next;
        if (next) p->next = NEXT_OPENING;
        unlock(p);
        if (!p->flac_in && cfg.format == FMT_ORIGINAL) cfg.format = FMT_MP3;
        // A server that cannot convert, such as the ones of other apps, may send FLAC in any case.
        c.flac = p->flac_in && (cfg.format != FMT_MP3 || !url_is_subsonic(uri));
        run_fetch(&c, uri, &cfg, offset, duration, total);
        free(uri);
    }
    return NULL;
}
