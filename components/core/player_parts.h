// What player.c (commands and output), fetch.c and decode.c share. Nobody else includes this.
#pragma once
#include "flac.h"
#include "http_client.h"
#include "loudness.h"
#include "player.h"
#include "stream_url.h"
#include "util.h"
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#define MINIMP3_FLOAT_OUTPUT
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#include "minimp3.h"

// Two threads share one ring of compressed audio:
//   fetch: HTTP -> ring. When the current track is complete it goes on with the next one, so the
//          ring can hold the end of one track and the start of the next. track_end marks the border.
//   audio: ring -> MP3 or FLAC decoder -> volume -> I2S. Runs all the time and writes silence when there is
//          nothing to play: the DAC keeps its clock, so nothing pops.
// Commands only change flags under the lock and never wait for either thread. Two generation
// counters tell the threads that what they are doing is no longer wanted.

#define IN_BYTES 16384          // what the decoder looks at
#define MIN_DECODE 4096         // more than two of the largest MP3 frames
#define START_BYTES 32768       // buffered before a track starts…
#define START_WAIT_MS 1500      // …or this long after the first byte, for low bitrates
// The same for FLAC, which needs about five times as much: a line that loses a few packets can stand
// still for more than a second. So it starts with two seconds of music, and with four after a dropout.
#define FLAC_START_MS 2000
#define FLAC_AGAIN_MS 4000
#define FLAC_START_WAIT_MS 4000
#define FLAC_MIN_RING (512 * 1024)
#define NO_END UINT64_MAX
#define MAX_GARBAGE (512 * 1024)
#define SILENCE_FRAMES 256

typedef struct {
    float pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];   // interleaved stereo
    int n, rate;
    unsigned track;
} frame;

// What the fetch thread found out about a track, for the audio thread.
typedef struct {
    bool flac;
    flac_info info;
    int64_t file_bytes;         // size of a file that is fetched from its first byte, else 0
    int bytes_per_s;            // on average, for FLAC
    int64_t target;             // FLAC after a seek: the sample to begin with. What comes before it is dropped
} source;

typedef enum { NEXT_IDLE, NEXT_OPENING, NEXT_STREAMING, NEXT_DONE, NEXT_FAILED } next_state;

struct player {
    pthread_mutex_t m;
    pthread_cond_t cv;
    audio_ops audio;
    void (*on_change)(void *, int);
    void *arg;

    // --- everything below is guarded by m ---
    app_config cfg;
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
    source src, next_src;
    url_ask ask, next_ask;      // what the server had to be asked for, so a seek need not find out again
    int dropouts;

    int tone_frames;
    int load;

    // --- audio thread only ---
    mp3dec_t dec;
    uint8_t mp3_in[IN_BYTES], *flac_in;     // flac_in is NULL on a board without room for FLAC
    uint8_t *in;                // one of the two
    int inlen, in_cap;
    bool begun;                 // it is known what the track is made of
    bool is_flac;
    flac_info flac;
    int32_t *flac_pcm[2];       // one decoded frame, played from flac_at to flac_have
    int flac_at, flac_have;
    int64_t flac_next;          // number of the sample that should come next, -1 after a start or a seek
    bool flac_magic;            // "fLaC" has been read, the blocks before the music are next
    bool flac_wait;             // those are done: see whether enough music came with them
    bool at_start;
    float before[2];            // the last sample, for filling in between two frames
    uint32_t skip;              // ID3v2 bytes still to drop
    int garbage;
    uint32_t tag_bytes;
    bool estimating;            // the length is worked out from the bitrate so far
    int first_kbps;
    int64_t est_bytes, est_us;
    frame fr[2];
    int32_t out[1152 * 2];
    float gain;
    loudness loud;
    int hw_rate;
    unsigned my_gen;
    uint64_t busy_us, sound_us;

    // --- fetch thread only ---
    http_stream http;
    uint8_t chunk[4096];
};

static inline void lock(player *p) { pthread_mutex_lock(&p->m); }
static inline void unlock(player *p) { pthread_mutex_unlock(&p->m); }
static inline void changed(player *p, int what) { if (p->on_change) p->on_change(p->arg, what); }

static inline void set_error(player *p, const char *why) {
    p->failed = true;
    copy_str(p->error, sizeof p->error, why);
}

// Size of an ID3v2 tag, from its first ten bytes. Cover art makes these megabytes long.
static inline uint32_t id3_size(const uint8_t *h) {
    if (memcmp(h, "ID3", 3)) return 0;
    return 10 + ((h[6] & 127u) << 21 | (h[7] & 127u) << 14 | (h[8] & 127u) << 7 | (h[9] & 127u)) + (h[5] & 0x10 ? 10 : 0);
}

static inline int64_t flac_length(const source *s) { return s->flac ? s->info.samples * 1000 / s->info.rate : 0; }

typedef enum { GOT, STARVED, WAIT_NEXT, TRACK_END, UNPLAYABLE, NEW_TRACK, SKIPPED } decode_result;

void drop_session(player *p);                   // with the lock held: stop everything that runs
int64_t duration_of(const char *meta);          // as the phone says, 0 = it does not
void *fetch_main(void *player);

// decode.c, for the audio thread
void decoder_reset(player *p, bool from_start);
void decoder_begin(player *p, bool from_start); // with the lock held, once it is known what the track is made of
decode_result decode(player *p, frame *f);      // goes on with the next track by itself
uint64_t flac_bytes(const player *p, const source *s, int ms);  // that many ms of this file
