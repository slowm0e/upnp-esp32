// From the bytes in the ring to samples: MP3, FLAC, and the hand-over to the next track.
#define MINIMP3_IMPLEMENTATION
#include "player_parts.h"
#include <stdlib.h>

void decoder_reset(player *p, bool from_start) {
    mp3dec_init(&p->dec);
    p->inlen = 0;
    p->skip = 0;
    p->garbage = 0;
    p->tag_bytes = 0;
    p->estimating = false;
    p->at_start = from_start;
    p->begun = false;
    p->flac_at = p->flac_have = 0;
    p->flac_next = -1;
    p->flac_magic = p->flac_wait = false;
    p->before[0] = p->before[1] = 0;
}

void decoder_begin(player *p, bool from_start) {
    p->begun = true;
    p->at_start = from_start;
    p->is_flac = p->src.flac;
    p->flac = p->src.info;
    p->in = p->is_flac ? p->flac_in : p->mp3_in;
    p->in_cap = p->is_flac ? FLAC_MAX_FRAME : IN_BYTES;
}

// Moves bytes of the current track from the ring to the decoder. Returns true when all were taken.
static bool refill(player *p) {
    lock(p);
    uint64_t end = p->wpos < p->track_end ? p->wpos : p->track_end;
    while (p->play_gen == p->my_gen && p->rpos < end && (p->skip || p->inlen < p->in_cap)) {
        uint32_t at = (uint32_t)(p->rpos % p->ring_size), k = p->ring_size - at;
        if (k > end - p->rpos) k = (uint32_t)(end - p->rpos);
        if (p->skip) {
            if (k > p->skip) k = p->skip;
            p->skip -= k;
        } else {
            if (k > (uint32_t)(p->in_cap - p->inlen)) k = (uint32_t)(p->in_cap - p->inlen);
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

// How much FLAC to have before the music starts. Not more than fits, and sane for an odd file.
uint64_t flac_bytes(const player *p, const source *s, int ms) {
    int64_t n = (int64_t)s->bytes_per_s * ms / 1000, most = p->ring_size * 5LL / 8;
    return (uint64_t)(n < 65536 ? 65536 : n > most ? most : n);
}

// At the end of a track: go on with the next one if it is there. This is the gapless hand-over.
static decode_result next_track(player *p) {
    decode_result r = GOT;
    lock(p);
    if (p->play_gen != p->my_gen || p->fail_at_end || !*p->next_uri || p->next == NEXT_FAILED) r = TRACK_END;
    else {
        uint64_t enough = p->next_src.flac ? flac_bytes(p, &p->next_src, FLAC_START_MS / 2) : MIN_DECODE * 2;
        bool ready = p->next == NEXT_DONE || (p->next == NEXT_STREAMING && p->wpos - p->rpos >= enough);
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
            p->src = p->next_src;
            p->ask = p->next_ask;
            p->next_src = (source){0};
            if (!p->duration_ms) p->duration_ms = flac_length(&p->src);
            p->base_ms = p->samples_out = 0;
            p->in_dma = 0;
            p->track++;
            pthread_cond_broadcast(&p->cv);
        }
    }
    unlock(p);
    if (r == GOT) {
        decoder_reset(p, true);
        lock(p);
        if (p->play_gen == p->my_gen) decoder_begin(p, true);
        unlock(p);
        r = NEW_TRACK;
        changed(p, PLAYER_CHANGED_TRANSPORT);
    }
    return r;
}

static bool is_info_frame(const uint8_t *f, int n) {    // Xing/LAME header: a silent frame of data
    if (n > 64) n = 64;
    for (int i = 4; i + 4 <= n; i++) if (!memcmp(f + i, "Xing", 4) || !memcmp(f + i, "Info", 4)) return true;
    return false;
}

static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }

// Length in ms from the Xing/LAME header, or 0. Podcasts are often glued together from several
// files, and then the header only describes the first: it has to match the size of the whole.
static int64_t info_length(const uint8_t *f, int n, int samples, int hz, int64_t audio_bytes) {
    for (int i = 4; i + 16 <= n && i <= 60; i++) {
        if (memcmp(f + i, "Xing", 4) && memcmp(f + i, "Info", 4)) continue;
        if ((be32(f + i + 4) & 3) != 3) return 0;
        int64_t frames = be32(f + i + 8), bytes = be32(f + i + 12), off = bytes > audio_bytes ? bytes - audio_bytes : audio_bytes - bytes;
        return off > audio_bytes / 50 ? 0 : frames * samples * 1000 / hz;
    }
    return 0;
}

// The phone did not say how long this track is, which happens with podcasts. Without a length Tempus
// has no time bar to drag and a plain file cannot be seeked, so it is worked out from the file itself.
static void find_length(player *p, const uint8_t *f, const mp3dec_frame_info_t *info, int samples, bool first, bool header) {
    if (!first && !p->estimating) return;
    lock(p);
    int64_t audio = p->play_gen == p->my_gen && (p->estimating || !p->duration_ms) ? p->src.file_bytes - p->tag_bytes : 0;
    int64_t ms = 0;
    if (audio <= 0 || info->hz <= 0 || info->bitrate_kbps <= 0) p->estimating = false;
    else if (header && (ms = info_length(f, info->frame_bytes - info->frame_offset, samples, info->hz, audio))) p->estimating = false;
    else if (header) {          // the next frame tells the bitrate
        p->estimating = true;
        p->first_kbps = 0;
        p->est_bytes = p->est_us = 0;
    } else {
        if (first || !p->first_kbps) {
            p->estimating = true;
            p->first_kbps = info->bitrate_kbps;
            p->est_bytes = p->est_us = 0;
            ms = audio * 8 / info->bitrate_kbps;
        }
        // A variable bitrate: go by the average so far, which gets better all the time.
        int64_t before = p->est_us / 1000000;
        p->est_bytes += info->frame_bytes;
        p->est_us += (int64_t)samples * 1000000 / info->hz;
        if (info->bitrate_kbps != p->first_kbps) p->first_kbps = -1;
        if (p->first_kbps < 0 && p->est_us / 1000000 != before) ms = (int64_t)((double)audio * (double)p->est_us / (double)p->est_bytes / 1000);
    }
    bool told = ms > 0 && !p->duration_ms;
    if (ms > 0) p->duration_ms = ms;
    unlock(p);
    if (told) changed(p, PLAYER_CHANGED_TRANSPORT);
}

static void consume(player *p, int n) {
    p->inlen -= n;
    memmove(p->in, p->in + n, (size_t)p->inlen);
}

// Speech is often 22 or 24 kHz. Without a master clock the DAC may not lock to that, so it is played
// at twice the rate, with the samples in between filled in.
static void finish_frame(player *p, frame *f, int n, int rate) {
    if (rate < 32000 && n * 2 <= 1152) {
        for (int ch = 0; ch < 2; ch++) {
            float last = f->pcm[2 * (n - 1) + ch];
            for (int i = n - 1; i >= 0; i--) {
                float v = f->pcm[2 * i + ch], before = i ? f->pcm[2 * (i - 1) + ch] : p->before[ch];
                f->pcm[4 * i + ch] = (before + v) * 0.5f;
                f->pcm[4 * i + 2 + ch] = v;
            }
            p->before[ch] = last;
        }
        n *= 2;
        rate *= 2;
    }
    f->n = n;
    f->rate = rate;
    lock(p);
    f->track = p->track;
    unlock(p);
}

// A whole FLAC frame has been decoded: see which part of it is to be played. False when none is.
static bool flac_place(player *p, const flac_header *h) {
    int at = 0;
    lock(p);
    if (p->play_gen == p->my_gen) {
        int64_t target = p->src.target;
        if (p->flac_next < 0 && target > 0) {       // the first ones after a seek
            if (h->first + h->samples <= target) { unlock(p); return false; }
            if (h->first < target) at = (int)(target - h->first);
            else p->base_ms = h->first * 1000 / p->flac.rate;
        } else if (p->flac_next >= 0 && h->first > p->flac_next && h->first - p->flac_next < 60 * (int64_t)p->flac.rate) {
            p->base_ms += (h->first - p->flac_next) * 1000 / p->flac.rate;      // damaged music was left out
        }
        p->flac_next = h->first + h->samples;
    }
    unlock(p);
    p->flac_at = at;
    p->flac_have = h->samples;
    return true;
}

// Fills f completely, from several FLAC frames if need be: a short one could not glide out softly.
static decode_result decode_flac(player *p, frame *f) {
    const float scale = 1.f / (float)(1 << (p->flac.bits - 1));
    const int most = p->flac.rate < 32000 ? 576 : 1152;
    int have = 0;
    for (;;) {
        if (p->flac_at < p->flac_have) {
            int n = p->flac_have - p->flac_at;
            if (n > most - have) n = most - have;
            const int32_t *l = p->flac_pcm[0] + p->flac_at, *r = p->flac_pcm[1] + p->flac_at;
            for (int i = 0; i < n; i++) {
                f->pcm[2 * (have + i)] = (float)l[i] * scale;
                f->pcm[2 * (have + i) + 1] = (float)r[i] * scale;
            }
            p->flac_at += n;
            have += n;
            if (have < most) continue;
            finish_frame(p, f, have, p->flac.rate);
            return GOT;
        }
        bool all = refill(p);
        if (p->play_gen != p->my_gen) return STARVED;
        if (p->inlen < (p->at_start ? 4 : 1)) {
            if (have) break;
            return all ? next_track(p) : STARVED;
        }
        if (p->at_start) {              // tags and covers
            if (!p->flac_magic) {
                p->flac_magic = true;
                consume(p, 4);
                continue;
            }
            int len = 4 + (p->in[1] << 16 | p->in[2] << 8 | p->in[3]);
            if (p->in[0] & 128) p->at_start = false;
            if (len <= p->inlen) consume(p, len);
            else { p->skip = (uint32_t)(len - p->inlen); p->inlen = 0; }
            p->flac_wait = !p->at_start;
            continue;
        }
        if (p->flac_wait && !p->skip) {     // a big cover is not music: now see how much of that there is
            p->flac_wait = false;
            lock(p);
            bool thin = !p->audible && p->track_end == NO_END && p->wpos - p->rpos + (uint64_t)p->inlen < flac_bytes(p, &p->src, FLAC_START_MS);
            unlock(p);
            if (thin) return STARVED;
        }
        flac_header h;
        int used = flac_decode(p->in, p->inlen, &p->flac, &h, p->flac_pcm);
        if (used > 0) {
            consume(p, used);
            p->garbage = 0;
            if (!flac_place(p, &h)) return SKIPPED;
            continue;
        }
        if (used == FLAC_MORE && !all && p->inlen < p->in_cap) {
            if (have) break;
            return STARVED;
        }
        // Damaged, or something behind the music: go on with the next frame.
        int next = flac_find(p->in + 1, p->inlen - 1, &p->flac, &h);
        int drop = next >= 0 ? next + 1 : all ? p->inlen : p->inlen > 16 ? p->inlen - 15 : 1;
        consume(p, drop);
        p->garbage += drop;
        if (p->garbage > MAX_GARBAGE) return UNPLAYABLE;
    }
    finish_frame(p, f, have, p->flac.rate);
    return GOT;
}

static decode_result decode_mp3(player *p, frame *f) {
    for (;;) {
        bool all = refill(p);
        if (p->play_gen != p->my_gen) return STARVED;       // the main loop sorts it out
        if (!all && p->inlen < MIN_DECODE) return STARVED;
        if (p->inlen < 4 && all) {
            return next_track(p);
        }
        if (p->at_start && p->inlen >= 10 && !memcmp(p->in, "ID3", 3)) {    // cover art can be megabytes
            uint32_t size = id3_size(p->in);
            p->tag_bytes += size;
            if ((int)size <= p->inlen) consume(p, (int)size);
            else { p->skip = size - (uint32_t)p->inlen; p->inlen = 0; }
            continue;
        }
        mp3dec_frame_info_t info;
        int n = mp3dec_decode_frame(&p->dec, p->in, p->inlen, f->pcm, &info);
        bool header = p->at_start && n > 0 && is_info_frame(p->in + info.frame_offset, info.frame_bytes - info.frame_offset);
        if (n > 0) find_length(p, p->in + info.frame_offset, &info, n, p->at_start, header);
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
        finish_frame(p, f, n, info.hz);
        return GOT;
    }
}

decode_result decode(player *p, frame *f) {
    decode_result r;
    do r = p->is_flac ? decode_flac(p, f) : decode_mp3(p, f);
    while (r == NEW_TRACK);
    return r;
}
