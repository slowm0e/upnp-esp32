// Turns the URL Tempus sends into the one this speaker should fetch.
#pragma once
#include "config.h"

bool url_is_subsonic(const char *url);  // …/rest/stream?…

// Returns a new string. Only Subsonic stream URLs are changed: the server is replaced by the LAN
// address, the format by MP3, and offset_s is added to any timeOffset. Everything else is copied.
// must_convert leaves out the highest bitrate: gonic sends a file that is under it as it is, whatever
// its format, so without it the server has no choice but to make an MP3.
char *url_for_fetch(const char *url, const ts_config *c, int offset_s, bool must_convert);

// The URL without its login, for logs and the status page.
char *url_redacted(const char *url);
