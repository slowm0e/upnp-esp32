#pragma once
#include <stdbool.h>

typedef enum { CH_STEREO, CH_MONO, CH_LEFT, CH_RIGHT } channel_mode;

typedef struct {
    char name[48];
    channel_mode channels;
    char server_url[128];    // "" = fetch the URL as Tempus sent it
    bool keep_format;           // leave the phone's format and bitrate alone
    int max_bitrate;            // kbps
    int vol_start, vol_max;     // 0..100
} ts_config;

const char *channel_mode_name(channel_mode m);
bool channel_mode_parse(const char *s, channel_mode *out);
// Clamps numbers and drops an unusable server address, so a bad value can never brick the speaker.
void config_sanitize(ts_config *c);
// "Køkken & Bad" -> "koekken-bad", for http://<host>.local/
void config_hostname(const char *name, char *out, int cap);
