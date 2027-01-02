// The commands, and the audio thread that plays what decode.c makes of the bytes from fetch.c.
#include "player_parts.h"
#include <math.h>
#include <stdlib.h>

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

static void set_str(char **dst, const char *s) { free(*dst); *dst = xstrdup(s); }

int64_t duration_of(const char *meta) {
    char *d = xml_attr(meta, "res", "duration");
    int64_t ms = d ? parse_clock_ms(d) : 0;
    free(d);
    return ms > 0 ? ms : 0;
}

static int64_t position_locked(const player *p) {
    if (!p->rate) return p->base_ms;
    int64_t heard = p->samples_out - p->in_dma;
    return p->base_ms + (heard > 0 ? heard * 1000 / p->rate : 0);
}

// ---------------------------------------------------------------- commands

void drop_session(player *p) {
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
    p->src = p->next_src = (source){0};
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
    p->ask = ASK_AS_SET;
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

void player_config(player *p, const app_config *cfg) {
    lock(p);
    if (p->cfg.format != cfg->format) {
        p->ask = ASK_AS_SET;
        p->total_len = -2;
    }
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
    s->flac = p->src.flac;
    s->bits = p->src.flac ? p->src.info.bits : 0;
    s->dropouts = p->dropouts;
    s->buffered_bytes = (int)(p->wpos - p->rpos);
    s->load = p->active ? p->load : 0;
    unlock(p);
}

void player_snapshot_free(player_snapshot *s) {
    free(s->uri); free(s->meta); free(s->next_uri); free(s->next_meta);
}

// ---------------------------------------------------------------- audio thread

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
    bool mono = p->cfg.mono, loud = p->cfg.loudness;
    float target = fade || p->mute ? 0 : player_gain(p->volume);
    unlock(p);
    set_hw_rate(p, f->rate);

    uint64_t begin = port_us();
    const float most = powf(10.f, -LOUDNESS_HEADROOM_DB / 20.f);
    if (loud && target > most) target = most;
    for (int i = 0; mono && i < f->n; i++)      // halved, so it cannot clip
        f->pcm[2 * i] = f->pcm[2 * i + 1] = (f->pcm[2 * i] + f->pcm[2 * i + 1]) * 0.5f;
    if (p->gain == 0) loudness_reset(&p->loud);
    loudness_run(&p->loud, f->pcm, f->n, f->rate, mono, loud);
    int glide = f->n < 1152 ? f->n : 1152;
    float g = p->gain, step = (target - g) / (float)glide;
    for (int i = 0; i < f->n; i++) {
        g = i + 1 < glide ? g + step : target;
        p->out[2 * i] = to_i32(f->pcm[2 * i] * g);
        p->out[2 * i + 1] = to_i32(f->pcm[2 * i + 1] * g);
    }
    p->busy_us += port_us() - begin;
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
        copy_str(msg, sizeof msg, why ? why : failed ? p->error : "there was no music in the stream");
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
                bool flac = p->src.flac;
                uint64_t start = !flac ? START_BYTES : flac_bytes(p, &p->src, p->samples_out ? FLAC_AGAIN_MS : FLAC_START_MS);
                bool enough = p->track_end != NO_END || have + (uint64_t)p->inlen >= start ||
                              (p->first_byte_ms && have >= (flac ? start / 2 : MIN_DECODE * 2) &&
                               port_ms() - p->first_byte_ms > (flac ? FLAC_START_WAIT_MS : START_WAIT_MS));
                bool was = p->audible;
                p->audible = false;
                if (enough && !p->begun) decoder_begin(p, p->from_start);
                unlock(p);
                if (was) changed(p, PLAYER_CHANGED_TRANSPORT);
                if (!enough) { write_silence(p); continue; }
                buffering = false;
            }
            decode_result r = decode(p, a);
            if (r == GOT) continue;
            if (r == SKIPPED) {         // on the way to the place of a seek: keep the DAC fed meanwhile
                for (int i = 0; i < 3; i++) write_silence(p);
                continue;
            }
            if (r == TRACK_END) {
                for (int left = p->audio.buffered_frames; left > 0; left -= SILENCE_FRAMES) write_silence(p);
                finish(p, NULL);
            } else if (r == UNPLAYABLE) finish(p, p->is_flac ? "the FLAC file is damaged" : "the stream is not MP3");
            else {
                if (r == STARVED) {
                    buffering = true;
                    lock(p);
                    if (p->first_byte_ms) p->first_byte_ms = port_ms();
                    if (p->samples_out && p->play_gen == p->my_gen) p->dropouts++;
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

player *player_create(const app_config *cfg, const audio_ops *audio, int ring_bytes, void (*on_change)(void *, int), void *arg) {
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
    p->in = p->mp3_in;
    p->in_cap = IN_BYTES;
    if (ring_bytes >= FLAC_MIN_RING) {      // without this much it stays with MP3
        p->flac_pcm[0] = port_big_alloc(FLAC_MAX_BLOCK * sizeof(int32_t));
        p->flac_pcm[1] = port_big_alloc(FLAC_MAX_BLOCK * sizeof(int32_t));
        if (p->flac_pcm[0] && p->flac_pcm[1]) p->flac_in = port_big_alloc(FLAC_MAX_FRAME);
    }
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
