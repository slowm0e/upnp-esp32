#pragma once
#include <stdbool.h>

// What the server is asked for: always MP3, whatever the phone asks for, or the file as it is. The
// numbers are stored in flash.
typedef enum { FMT_MP3, FMT_KEEP, FMT_ORIGINAL } music_format;

typedef struct {
    bool fixed;                 // else the router gives one, and the rest does not matter
    char ip[16], mask[16], router[16], dns[16];
} net_address;

typedef struct {
    char name[48];
    bool loudness;              // more bass and treble, see loudness.h
    bool mono;                  // both channels mixed, for a single speaker
    char server_url[128];    // "" = fetch the URL as Tempus sent it
    music_format format;
    int max_bitrate;            // 128, 192 or 320 kbps
    int vol_start, vol_max;     // 0..100
    net_address address;
} app_config;

const char *format_name(music_format f);
bool format_parse(const char *s, music_format *out);
// What is wrong with a fixed address, in words for the web page, or NULL.
const char *address_problem(const net_address *a);
// Clamps numbers and drops unusable addresses, so a bad value can never brick the speaker.
void config_sanitize(app_config *c);
// "Køkken & Bad" -> "koekken-bad", for http://<host>.local/
void config_hostname(const char *name, char *out, int cap);
