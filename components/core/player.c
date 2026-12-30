#include "player.h"
#include "http_client.h"
#include "stream_url.h"
#include "util.h"
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_FLOAT_OUTPUT
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#include "minimp3.h"

// Two threads share one ring of compressed audio:
//   fetch: HTTP -> ring. When the current track is complete it goes on with the next one, so the
//          ring can hold the end of one track and the start of the next. track_end marks the border.
//   audio: ring -> MP3 decoder -> volume -> I2S. Runs all the time and writes silence when there is
//          nothing to play: the DAC keeps its clock, so nothing pops.
// Commands only change flags under the lock and never wait for either thread. Two generation
// counters tell the threads that what they are doing is no longer wanted.

#define IN_BYTES 16384          // what the decoder looks at
#define MIN_DECODE 4096         // more than two of the largest MP3 frames
#define START_BYTES 32768       // buffered before a track starts…
#define START_WAIT_MS 1500      // …or this long after the first byte, for low bitrates
#define NO_END UINT64_MAX
#define MAX_GARBAGE (512 * 1024)
#define SILENCE_FRAMES 256

typedef struct {
    float pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];   // interleaved stereo
    int n, rate;
    unsigned track;
} frame;

typedef enum { NEXT_IDLE, NEXT_OPENING, NEXT_STREAMING, NEXT_DONE, NEXT_FAILED } next_state;

struct player {
    pthread_mutex_t m;
    pthread_cond_t cv;
    audio_ops audio;
    void (*on_change)(void *, int);
    void *arg;

    // --- everything below is guarded by m ---
    ts_config cfg;
    int volume;
    bool mute;

    char *uri, *meta, *next_uri, *next_meta;
    int64_t duration_ms;
    bool active, paused, audible;
    bool failed;
    char error[160];

    // position = base + (samples out - samples still in the DMA buffer) / rate
    int64_t base_ms, samples_out;
    int in_dma, rate;
    unsigned track;             // changes with every session and every hand-over

    uint8_t *ring;
    uint32_t ring_size;
    uint64_t rpos, wpos, track_end;
    uint64_t first_byte_ms;
    bool from_start;            // the track's bytes begin at byte 0, so tags may come first

    _Atomic unsigned play_gen, fetch_gen;
    bool fetch_req;
    int64_t fetch_offset_ms;
    bool fetch_next;            // the running fetch fills the next track
    next_state next;
    uint64_t next_end;
    bool fail_at_end;           // the stream broke for good, stop when the buffer runs out
    int64_t total_len;          // length of the current file, -1 not declared, -2 not known yet

    int tone_frames;
    int load;

    // --- audio thread only ---
    mp3dec_t dec;
    uint8_t in[IN_BYTES];
    int inlen;
    bool at_start;
    uint32_t skip;              // ID3v2 bytes still to drop
    int garbage;
    frame fr[2];
    int32_t out[1152 * 2];
    float gain;
    int hw_rate;
    unsigned my_gen;
    uint64_t busy_us, sound_us;

    // --- fetch thread only ---
    http_stream http;
    uint8_t chunk[4096];
};

float player_gain(int v) {
    if (v <= 0) return 0;
    if (v >= 100) return 1;
    // -60 dB at 1, -25 dB at 50, 0 dB at 100
    return powf(10.f, -60.f * powf((100 - v) / 99.f, 1.2817f) / 20.f);
}

const char *player_state_name(player_state s) {
    static const char *const n[] = {"NO_MEDIA_PRESENT", "STOPPED", "TRANSITIONING", "PLAYING", "PAUSED_PLAYBACK"};
    return n[s];
}

static void lock(player *p) { pthread_mutex_lock(&p->m); }
static void unlock(player *p) { pthread_mutex_unlock(&p->m); }
static void changed(player *p, int what) { if (p->on_change) p->on_change(p->arg, what); }

static void set_str(char **dst, const char *s) { free(*dst); *dst = xstrdup(s); }

static int64_t duration_of(const char *meta) {
    char *d = xml_attr(meta, "res", "duration");
    int64_t ms = d ? parse_clock_ms(d) : 0;
    free(d);
    return ms > 0 ? ms : 0;
}

static void set_error(player *p, const char *why) {
    p->failed = true;
    copy_str(p->error, sizeof p->error, why);
}

static int64_t position_locked(const player *p) {
    if (!p->rate) return p->base_ms;
    int64_t heard = p->samples_out - p->in_dma;
    return p->base_ms + (heard > 0 ? heard * 1000 / p->rate : 0);
}

// ---------------------------------------------------------------- commands

static void drop_session(player *p) {
    p->play_gen++;
    p->fetch_gen++;
    p->track++;
    p->fetch_req = p->fetch_next = p->fail_at_end = p->audible = p->active = false;
    p->next = NEXT_IDLE;
    p->rpos = p->wpos = 0;
    p->track_end = NO_END;
    p->first_byte_ms = 0;
    p->samples_out = p->in_dma = p->rate = 0;
    p->base_ms = 0;
}

static void start_session(player *p, int64_t offset_ms) {
    drop_session(p);
    p->active = true;
    p->base_ms = p->fetch_offset_ms = offset_ms;
    p->fetch_req = true;
    p->failed = false;
    p->error[0] = 0;
    p->tone_frames = 0;
}

void player_set_uri(player *p, const char *uri, const char *meta) {
    lock(p);
    drop_session(p);
    p->paused = p->failed = false;
    p->error[0] = 0;
    set_str(&p->uri, uri);
    set_str(&p->meta, meta);
    set_str(&p->next_uri, NULL);
    set_str(&p->next_meta, NULL);
    p->duration_ms = duration_of(p->meta);
    p->total_len = -2;
    pthread_cond_broadcast(&p->cv);
    unlock(p);
    changed(p, PLAYER_CHANGED_TRANSPORT);
}

void player_set_next(player *p, const char *uri, const char *meta) {
    lock(p);
    bool same = *p->next_uri && !strcmp(p->next_uri, uri);
    set_str(&p->next_meta, meta);
    if (!same || p->next == NEXT_FAILED) {
        set_str(&p->next_uri, uri);
        if (p->next != NEXT_IDLE) {     // throw away what was already fetched of the old one
            p->fetch_gen++;
            p->fetch_next = false;
            if (p->track_end != NO_END) p->wpos = p->track_end;
            p->next = NEXT_IDLE;
        }
    }
    pthread_cond_broadcast(&p->cv);
    unlock(p);
}

player_result player_play(player *p) {
    player_result r = PLAYER_OK;
    lock(p);
    if (!*p->uri) r = PLAYER_WRONG_STATE;
    else {
        if (!p->active) start_session(p, 0);
        p->paused = false;
        pthread_cond_broadcast(&p->cv);
    }
    unlock(p);
    if (!r) changed(p, PLAYER_CHANGED_TRANSPORT);
    return r;
}

player_result player_pause(player *p) {
    lock(p);
    bool ok = p->active;
    if (ok) p->paused = true;
    unlock(p);
    if (ok) changed(p, PLAYER_CHANGED_TRANSPORT);
    return ok ? PLAYER_OK : PLAYER_WRONG_STATE;
}

void player_stop(player *p) {
    lock(p);
    drop_session(p);
    p->paused = p->failed = false;
    p->tone_frames = 0;
    pthread_cond_broadcast(&p->cv);
    unlock(p);
    changed(p, PLAYER_CHANGED_TRANSPORT);
}

player_result player_seek(player *p, int64_t ms) {
    player_result r = PLAYER_OK;
    lock(p);
    if (!p->active) r = PLAYER_WRONG_STATE;
    else if (ms < 0 || (p->duration_ms > 0 && ms >= p->duration_ms)) r = PLAYER_BAD_TARGET;
    else {
        start_session(p, ms / 1000 * 1000);     // timeOffset counts whole seconds; paused is kept
        pthread_cond_broadcast(&p->cv);
    }
    unlock(p);
    if (!r) changed(p, PLAYER_CHANGED_TRANSPORT);
    return r;
}

void player_set_volume(player *p, int v) {
    lock(p);
    p->volume = v < 0 ? 0 : v > p->cfg.vol_max ? p->cfg.vol_max : v;
    unlock(p);
    changed(p, PLAYER_CHANGED_VOLUME);
}

void player_set_mute(player *p, bool mute) {
    lock(p);
    p->mute = mute;
    unlock(p);
    changed(p, PLAYER_CHANGED_VOLUME);
}

void player_config(player *p, const ts_config *cfg) {
    lock(p);
    p->cfg = *cfg;
    bool lower = p->volume > cfg->vol_max;
    if (lower) p->volume = cfg->vol_max;
    unlock(p);
    if (lower) changed(p, PLAYER_CHANGED_VOLUME);
}

bool player_test_tone(player *p) {
    lock(p);
    bool ok = !p->active;
    if (ok) p->tone_frames = 2 * (p->hw_rate ? p->hw_rate : 44100);
    unlock(p);
    return ok;
}

void player_get(player *p, player_snapshot *s) {
    lock(p);
    s->state = !*p->uri ? PL_NO_MEDIA : !p->active ? PL_STOPPED : p->paused ? PL_PAUSED
             : p->audible ? PL_PLAYING : PL_TRANSITIONING;
    s->uri = xstrdup(p->uri);
    s->meta = xstrdup(p->meta);
    s->next_uri = xstrdup(p->next_uri);
    s->next_meta = xstrdup(p->next_meta);
    s->position_ms = position_locked(p);
    s->duration_ms = p->duration_ms;
    s->volume = p->volume;
    s->mute = p->mute;
    s->failed = p->failed;
    memcpy(s->error, p->error, sizeof s->error);
    s->sample_rate = p->rate;
    s->buffered_bytes = (int)(p->wpos - p->rpos);
    s->load = p->active ? p->load : 0;
    unlock(p);
}

void player_snapshot_free(player_snapshot *s) {
    free(s->uri); free(s->meta); free(s->next_uri); free(s->next_meta);
}

// ---------------------------------------------------------------- fetch thread

typedef struct { player *p; unsigned gen; } fetch_ctx;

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

// Opens url and checks that the answer is MP3. On failure `why` says what went wrong, and *other is
// true when it is music in another format.
static http_err open_checked(fetch_ctx *c, const char *url, int64_t from, bool *other, char *why, size_t cap) {
    http_stream *h = &c->p->http;
    http_err e = HTTP_BROKEN;
    *other = false;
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
    } else if (!is_mp3(h->type)) {
        *other = true;
        snprintf(why, cap, "the server sent %s, and only MP3 can be played", h->type);
    } else {
        uint8_t b[12];
        int n = from || !strncmp(h->type, "audio/", 6) ? 0 : http_peek(h, b, sizeof b);
        if (n == HTTP_ABORTED) { http_close(h); return HTTP_ABORTED; }
        if (n < 12 || !other_format(b, n)) return HTTP_OK;
        *other = true;
        snprintf(why, cap, "the server sent a file that is not MP3");
    }
    http_close(h);
    return HTTP_BROKEN;
}

// Builds the URL and opens it. If the server answers with another format, it is asked once more in a
// way that leaves it no choice. *convert remembers that for the rest of this fetch.
static http_err open_music(fetch_ctx *c, const char *uri, const ts_config *cfg, int offset_s, int64_t from, bool *convert,
                           char **url, char *why, size_t cap) {
    for (;;) {
        bool other;
        free(*url);
        *url = url_for_fetch(uri, cfg, offset_s, *convert);
        if (!*url) { snprintf(why, cap, "not enough memory"); return HTTP_BROKEN; }
        http_err e = open_checked(c, *url, from, &other, why, cap);
        if (!e || !other || *convert || !url_is_subsonic(uri)) return e;
        LOGI("%s: asking for a conversion", why);
        *convert = true;
    }
}

// Size of an ID3v2 tag, from its first ten bytes. Cover art makes these megabytes long.
static uint32_t id3_size(const uint8_t *h) {
    if (memcmp(h, "ID3", 3)) return 0;
    return 10 + ((h[6] & 127u) << 21 | (h[7] & 127u) << 14 | (h[8] & 127u) << 7 | (h[9] & 127u)) + (h[5] & 0x10 ? 10 : 0);
}

// Opens the track at offset_ms. *from is the file position of the first byte, *at_ms the time it
// stands for (0 when seeking was not possible).
static http_err open_at(fetch_ctx *c, const char *uri, const ts_config *cfg, int64_t offset_ms, int64_t duration_ms,
                        int64_t *total, char **url, int64_t *from, int64_t *at_ms, char *why, size_t cap) {
    http_stream *h = &c->p->http;
    http_err e;
    bool convert = false;
    int offset_s = (int)(offset_ms / 1000);
    *from = 0;
    *at_ms = offset_ms;
    if (offset_ms > 0 && url_is_subsonic(uri)) {
        // A converted stream starts at timeOffset. But a server sends an MP3 that is already small
        // enough as the plain file and ignores timeOffset, which shows in an unchanged length.
        if ((e = open_music(c, uri, cfg, offset_s, 0, &convert, url, why, cap))) return e;
        int64_t got = h->length;
        if (got < 0) return HTTP_OK;
        if (*total == -2) {
            http_close(h);
            if ((e = open_music(c, uri, cfg, 0, 0, &convert, url, why, cap))) return e;
            *total = h->length;
            http_close(h);
            if (got != *total && (e = open_music(c, uri, cfg, offset_s, 0, &convert, url, why, cap))) return e;
        }
        if (got != *total) return HTTP_OK;
        http_close(h);
    }
    if ((e = open_music(c, uri, cfg, 0, 0, &convert, url, why, cap))) return e;
    *total = h->length;
    if (offset_ms <= 0) return HTTP_OK;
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
        if ((e = open_music(c, uri, cfg, 0, want, &convert, url, why, cap))) return e;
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

static void run_fetch(fetch_ctx *c, const char *uri, const ts_config *cfg, int64_t offset_ms, int64_t duration_ms, int64_t total) {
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
    unlock(p);
    char *shown = url_redacted(url);
    LOGI("fetching %s (%s, %lld bytes, from %lld ms)", shown, h->type, (long long)h->length, (long long)at_ms);
    free(shown);

    bool live = h->length < 0 && !duration_ms && !url_is_subsonic(uri);
    int64_t got = 0;            // bytes received so far, counted from `from`
    int tries = 0;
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

static void *fetch_main(void *arg) {
    player *p = arg;
    for (;;) {
        lock(p);
        bool next;
        for (;;) {
            next = p->active && !p->fetch_req && p->track_end != NO_END && !p->fail_at_end && p->next == NEXT_IDLE && *p->next_uri;
            if (p->fetch_req || next) break;
            pthread_cond_wait(&p->cv, &p->m);
        }
        fetch_ctx c = {p, p->fetch_gen};
        ts_config cfg = p->cfg;
        char *uri = xstrdup(next ? p->next_uri : p->uri);
        int64_t offset = next ? 0 : p->fetch_offset_ms;
        int64_t duration = next ? duration_of(p->next_meta) : p->duration_ms;
        int64_t total = next ? -2 : p->total_len;
        p->fetch_req = false;
        p->fetch_next = next;
        if (next) p->next = NEXT_OPENING;
        unlock(p);
        run_fetch(&c, uri, &cfg, offset, duration, total);
        free(uri);
    }
    return NULL;
}

// ---------------------------------------------------------------- audio thread

typedef enum { GOT, STARVED, WAIT_NEXT, TRACK_END, UNPLAYABLE } decode_result;

static void set_hw_rate(player *p, int rate) {
    if (p->hw_rate == rate) return;
    if (p->hw_rate) {   // let the end of the old track out before the clock changes
        memset(p->out, 0, SILENCE_FRAMES * 2 * sizeof *p->out);
        for (int left = p->audio.buffered_frames; left > 0; left -= SILENCE_FRAMES) p->audio.write(p->out, SILENCE_FRAMES);
    }
    if (!p->audio.set_rate(rate)) LOGW("cannot output %d Hz", rate);
    lock(p);
    p->hw_rate = rate;
    unlock(p);
}

static void write_silence(player *p) {
    set_hw_rate(p, p->hw_rate ? p->hw_rate : 44100);
    memset(p->out, 0, SILENCE_FRAMES * 2 * sizeof *p->out);
    p->audio.write(p->out, SILENCE_FRAMES);
    lock(p);
    p->in_dma = p->in_dma > SILENCE_FRAMES ? p->in_dma - SILENCE_FRAMES : 0;
    unlock(p);
}

static void write_tone(player *p) {
    static float phase;
    lock(p);
    float target = p->mute ? 0 : 0.1f * player_gain(p->volume);     // -20 dB below music
    int left = p->tone_frames;
    p->tone_frames -= left < SILENCE_FRAMES ? left : SILENCE_FRAMES;
    unlock(p);
    if (left <= SILENCE_FRAMES) target = 0;
    float step = (target - p->gain) / SILENCE_FRAMES;
    for (int i = 0; i < SILENCE_FRAMES; i++) {
        p->gain += step;
        p->out[2 * i] = p->out[2 * i + 1] = (int32_t)(sinf(phase) * p->gain * 2147483000.f);
        phase += 2 * (float)M_PI * 440.f / (float)p->hw_rate;
        if (phase > 2 * (float)M_PI) phase -= 2 * (float)M_PI;
    }
    p->gain = target;
    p->audio.write(p->out, SILENCE_FRAMES);
}

static int32_t to_i32(float v) {
    v *= 2147483648.f;
    return v >= 2147483520.f ? 2147483520 : v <= -2147483648.f ? INT32_MIN : (int32_t)v;
}

// Plays one decoded frame, gliding to the wanted volume. fade = glide to silence instead.
static void emit(player *p, frame *f, bool fade) {
    lock(p);
    channel_mode mode = p->cfg.channels;
    float target = fade || p->mute ? 0 : player_gain(p->volume);
    unlock(p);
    set_hw_rate(p, f->rate);

    int glide = f->n < 1152 ? f->n : 1152;
    float g = p->gain, step = (target - g) / (float)glide;
    for (int i = 0; i < f->n; i++) {
        float l = f->pcm[2 * i], r = f->pcm[2 * i + 1];
        switch (mode) {
        case CH_MONO: l = r = (l + r) * 0.5f; break;    // halved, so it cannot clip
        case CH_LEFT: r = l; break;
        case CH_RIGHT: l = r; break;
        default: break;
        }
        g = i + 1 < glide ? g + step : target;
        p->out[2 * i] = to_i32(l * g);
        p->out[2 * i + 1] = to_i32(r * g);
    }
    p->gain = target;
    p->audio.write(p->out, f->n);

    bool started = false;
    lock(p);
    if (f->track == p->track && p->active) {
        p->rate = f->rate;
        p->samples_out += f->n;
        p->in_dma += f->n;
        if (p->in_dma > p->audio.buffered_frames) p->in_dma = p->audio.buffered_frames;
        started = !p->audible;
        p->audible = true;
    }
    unlock(p);
    f->n = 0;
    if (started) changed(p, PLAYER_CHANGED_TRANSPORT);
}

static void decoder_reset(player *p, bool from_start) {
    mp3dec_init(&p->dec);
    p->inlen = 0;
    p->skip = 0;
    p->garbage = 0;
    p->at_start = from_start;
}

// Moves bytes of the current track from the ring to the decoder. Returns true when all were taken.
static bool refill(player *p) {
    lock(p);
    uint64_t end = p->wpos < p->track_end ? p->wpos : p->track_end;
    while (p->play_gen == p->my_gen && p->rpos < end && (p->skip || p->inlen < IN_BYTES)) {
        uint32_t at = (uint32_t)(p->rpos % p->ring_size), k = p->ring_size - at;
        if (k > end - p->rpos) k = (uint32_t)(end - p->rpos);
        if (p->skip) {
            if (k > p->skip) k = p->skip;
            p->skip -= k;
        } else {
            if (k > (uint32_t)(IN_BYTES - p->inlen)) k = (uint32_t)(IN_BYTES - p->inlen);
            memcpy(p->in + p->inlen, p->ring + at, k);
            p->inlen += (int)k;
        }
        p->rpos += k;
    }
    bool all = p->play_gen != p->my_gen || p->rpos == p->track_end;
    pthread_cond_broadcast(&p->cv);
    unlock(p);
    return all;
}

// At the end of a track: go on with the next one if it is there. This is the gapless hand-over.
static decode_result next_track(player *p) {
    decode_result r = GOT;
    lock(p);
    if (p->play_gen != p->my_gen || p->fail_at_end || !*p->next_uri || p->next == NEXT_FAILED) r = TRACK_END;
    else {
        bool ready = p->next == NEXT_DONE || (p->next == NEXT_STREAMING && p->wpos - p->rpos >= MIN_DECODE * 2);
        if (!ready) r = WAIT_NEXT;
        else {
            free(p->uri);
            free(p->meta);
            p->uri = p->next_uri;
            p->meta = p->next_meta;
            p->next_uri = xstrdup(NULL);
            p->next_meta = xstrdup(NULL);
            p->duration_ms = duration_of(p->meta);
            p->track_end = p->next == NEXT_DONE ? p->next_end : NO_END;
            p->fetch_next = false;      // a fetch still running now fills the current track
            p->next = NEXT_IDLE;
            p->total_len = -2;
            p->base_ms = p->samples_out = 0;
            p->in_dma = 0;
            p->track++;
            pthread_cond_broadcast(&p->cv);
        }
    }
    unlock(p);
    if (r == GOT) {
        decoder_reset(p, true);
        changed(p, PLAYER_CHANGED_TRANSPORT);
    }
    return r;
}

static bool is_info_frame(const uint8_t *f, int n) {    // Xing/LAME header: a silent frame of data
    if (n > 64) n = 64;
    for (int i = 4; i + 4 <= n; i++) if (!memcmp(f + i, "Xing", 4) || !memcmp(f + i, "Info", 4)) return true;
    return false;
}

static void consume(player *p, int n) {
    p->inlen -= n;
    memmove(p->in, p->in + n, (size_t)p->inlen);
}

static decode_result decode(player *p, frame *f) {
    for (;;) {
        bool all = refill(p);
        if (p->play_gen != p->my_gen) return STARVED;       // the main loop sorts it out
        if (!all && p->inlen < MIN_DECODE) return STARVED;
        if (p->inlen < 4 && all) {
            decode_result r = next_track(p);
            if (r != GOT) return r;
            continue;
        }
        if (p->at_start && p->inlen >= 10 && !memcmp(p->in, "ID3", 3)) {    // cover art can be megabytes
            uint32_t size = id3_size(p->in);
            if ((int)size <= p->inlen) consume(p, (int)size);
            else { p->skip = size - (uint32_t)p->inlen; p->inlen = 0; }
            continue;
        }
        mp3dec_frame_info_t info;
        int n = mp3dec_decode_frame(&p->dec, p->in, p->inlen, f->pcm, &info);
        bool header = p->at_start && n > 0 && is_info_frame(p->in + info.frame_offset, info.frame_bytes - info.frame_offset);
        int used = info.frame_bytes;
        if (used <= 0) used = all ? p->inlen : p->inlen / 2;    // cannot happen with 16 KB, but never hang
        consume(p, used);
        if (n > 0) p->at_start = false;
        if (n <= 0 || header) {
            p->garbage += used;
            if (p->garbage > MAX_GARBAGE) return UNPLAYABLE;
            continue;
        }
        p->garbage = 0;
        if (info.channels == 1)
            for (int i = n - 1; i >= 0; i--) f->pcm[2 * i] = f->pcm[2 * i + 1] = f->pcm[i];
        if (info.hz < 32000 && n * 2 <= 1152) {
            // Speech is often 22 or 24 kHz. Without a master clock the DAC may not lock to that, so
            // it is played at twice the rate, with the samples in between filled in.
            for (int i = n - 1; i >= 0; i--)
                for (int ch = 0; ch < 2; ch++) {
                    float v = f->pcm[2 * i + ch], after = i + 1 < n ? f->pcm[4 * (i + 1) + ch] : v;
                    f->pcm[4 * i + ch] = v;
                    f->pcm[4 * i + 2 + ch] = (v + after) * 0.5f;
                }
            n *= 2;
            info.hz *= 2;
        }
        f->n = n;
        f->rate = info.hz;
        lock(p);
        f->track = p->track;
        unlock(p);
        return GOT;
    }
}

// The track is over, or cannot go on. The reported position stays at the end: that is how Tempus
// tells "finished" from "somebody pressed stop".
static void finish(player *p, const char *why) {
    lock(p);
    bool mine = p->play_gen == p->my_gen;
    if (mine) {
        int64_t end = position_locked(p);
        bool failed = p->fail_at_end || why;
        bool nothing = !p->samples_out;
        char msg[160];
        copy_str(msg, sizeof msg, why ? why : failed ? p->error : "there was no MP3 audio in the stream");
        drop_session(p);
        p->base_ms = end;
        if (failed || nothing) set_error(p, msg);
    }
    unlock(p);
    if (mine) changed(p, PLAYER_CHANGED_TRANSPORT);
}

static void *audio_main(void *arg) {
    player *p = arg;
    frame *a = &p->fr[0], *b = &p->fr[1];       // a is played next, b is decoded ahead of it
    bool buffering = true;
    set_hw_rate(p, 44100);
    for (;;) {
        lock(p);
        bool stale = p->play_gen != p->my_gen, active = p->active, paused = p->paused, tone = p->tone_frames > 0;
        unlock(p);

        if (stale) {
            // Stopped, or another track: let the sound glide out instead of cutting it.
            if (a->n && p->gain > 0) emit(p, a, true);
            p->gain = 0;
            a->n = b->n = 0;
            lock(p);
            p->my_gen = p->play_gen;
            unlock(p);
            decoder_reset(p, true);
            buffering = true;
            continue;
        }
        if (!active) {
            if (tone) write_tone(p);
            else { p->gain = 0; write_silence(p); }
            continue;
        }
        if (paused) {
            if (a->n && p->gain > 0) {
                emit(p, a, true);
                if (b->n) { frame *t = a; a = b; b = t; }
            }
            write_silence(p);
            continue;
        }
        if (!a->n) {
            if (buffering) {
                lock(p);
                uint64_t have = p->wpos - p->rpos;
                bool enough = p->track_end != NO_END || have + (uint64_t)p->inlen >= START_BYTES ||
                              (p->first_byte_ms && have >= MIN_DECODE * 2 && port_ms() - p->first_byte_ms > START_WAIT_MS);
                bool was = p->audible;
                p->audible = false;
                if (enough && p->inlen == 0 && !p->samples_out) p->at_start = p->from_start;
                unlock(p);
                if (was) changed(p, PLAYER_CHANGED_TRANSPORT);
                if (!enough) { write_silence(p); continue; }
                buffering = false;
            }
            decode_result r = decode(p, a);
            if (r == GOT) continue;
            if (r == TRACK_END) {
                for (int left = p->audio.buffered_frames; left > 0; left -= SILENCE_FRAMES) write_silence(p);
                finish(p, NULL);
            } else if (r == UNPLAYABLE) finish(p, "the stream is not MP3");
            else {
                if (r == STARVED) {
                    buffering = true;
                    lock(p);
                    if (p->first_byte_ms) p->first_byte_ms = port_ms();
                    unlock(p);
                }
                write_silence(p);
            }
            continue;
        }
        // Decode one ahead, so the last frame before a gap can glide out.
        uint64_t begin = port_us();
        decode_result r = b->n ? GOT : decode(p, b);
        p->busy_us += port_us() - begin;
        p->sound_us += (uint64_t)a->n * 1000000 / (uint64_t)a->rate;
        if (p->sound_us > 2000000) {
            lock(p);
            p->load = (int)(p->busy_us * 100 / p->sound_us);
            unlock(p);
            p->busy_us = p->sound_us = 0;
        }
        emit(p, a, r != GOT);
        if (r == GOT) { frame *t = a; a = b; b = t; }
    }
    return NULL;
}

player *player_create(const ts_config *cfg, const audio_ops *audio, int ring_bytes, void (*on_change)(void *, int), void *arg) {
    player *p = port_fast_alloc(sizeof *p);
    uint8_t *ring = port_big_alloc((size_t)ring_bytes);
    if (!p || !ring) return NULL;   // only at boot, which then restarts
    pthread_mutex_init(&p->m, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->cfg = *cfg;
    p->audio = *audio;
    p->ring = ring;
    p->ring_size = (uint32_t)ring_bytes;
    p->on_change = on_change;
    p->arg = arg;
    p->volume = cfg->vol_start;
    p->uri = xstrdup(NULL);
    p->meta = xstrdup(NULL);
    p->next_uri = xstrdup(NULL);
    p->next_meta = xstrdup(NULL);
    p->track_end = NO_END;
    p->total_len = -2;
    p->http.fd = -1;
    mp3dec_init(&p->dec);
    // The MP3 decoder needs 16 KB of stack for one frame.
    if (!port_thread("audio", audio_main, p, 26 * 1024, 18, 1) || !port_thread("fetch", fetch_main, p, 8 * 1024, 8, 0)) return NULL;
    return p;
}
