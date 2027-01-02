// Turns the URL Tempus sends into the one this speaker should fetch.
#pragma once
#include "config.h"

bool url_is_subsonic(const char *url);  // …/rest/stream?…

// Returns a new string. Only Subsonic stream URLs are changed: the server is replaced by the LAN
// address, the format by what the settings say, and offset_s is added to any timeOffset. Everything
// else is copied. When the answer cannot be played, the next of these is tried:
//   ASK_AS_SET   the format in the settings
//   ASK_MP3      MP3 with the bitrate in the settings
//   ASK_ANY_MP3  MP3 without a highest bitrate: gonic sends a file that is under it as it is,
//                whatever its format, so without it the server has no choice but to make an MP3
typedef enum { ASK_AS_SET, ASK_MP3, ASK_ANY_MP3 } url_ask;
char *url_for_fetch(const char *url, const app_config *c, int offset_s, url_ask ask);

// The URL without its login, for logs and the status page.
char *url_redacted(const char *url);
