// The "MPD" half: fetches a URL, decodes MP3 or FLAC, applies volume and channel mode, writes I2S,
// and always knows exactly how much of the track has been heard.
#pragma once
#include "config.h"
#include "port.h"
#include <stdint.h>

typedef enum { PL_NO_MEDIA, PL_STOPPED, PL_TRANSITIONING, PL_PLAYING, PL_PAUSED } player_state;
typedef enum { PLAYER_OK, PLAYER_WRONG_STATE, PLAYER_BAD_TARGET } player_result;
#define PLAYER_CHANGED_TRANSPORT 1
#define PLAYER_CHANGED_VOLUME 2

typedef struct {
    player_state state;
    char *uri, *meta, *next_uri, *next_meta;    // exactly as they were sent, never NULL
    int64_t position_ms, duration_ms;           // duration 0 = unknown
    int volume;
    bool mute;
    bool failed;                // stopped because the stream could not be fetched or decoded
    char error[160];
    int sample_rate;
    bool flac;                  // the music arrives as FLAC, else as MP3
    int bits;                   // of the FLAC file
    int dropouts;               // how often the buffer ran empty in the middle of the music, since power-on
    int buffered_bytes;
    int load;                   // how busy the decoder is, in % of what keeps up with the music
} player_snapshot;

typedef struct player player;

// ring_bytes of compressed audio are buffered ahead. on_change runs on any thread and must not block.
player *player_create(const app_config *cfg, const audio_ops *audio, int ring_bytes,
                      void (*on_change)(void *arg, int what), void *arg);
void player_config(player *p, const app_config *cfg);    // applies at once, also mid-track

// None of these wait for the network.
void player_set_uri(player *p, const char *uri, const char *meta);
void player_set_next(player *p, const char *uri, const char *meta);
player_result player_play(player *p);
player_result player_pause(player *p);
void player_stop(player *p);
player_result player_seek(player *p, int64_t ms);
void player_set_volume(player *p, int volume);
void player_set_mute(player *p, bool mute);
bool player_test_tone(player *p);   // two quiet seconds, only while stopped

void player_get(player *p, player_snapshot *s);
void player_snapshot_free(player_snapshot *s);
const char *player_state_name(player_state s);  // UPnP TransportState

float player_gain(int volume);      // 0..100 -> linear, 100 = 1.0, 50 = -25 dB, 0 = silence
