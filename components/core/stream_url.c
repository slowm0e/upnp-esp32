#include "stream_url.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Points at "/rest/stream" in the path, or NULL.
static const char *stream_path(const char *url) {
    const char *scheme = url ? strstr(url, "://") : NULL;
    if (!scheme) return NULL;
    const char *q = scheme + strcspn(scheme, "?#");
    for (const char *p = scheme; (p = strstr(p, "/rest/stream")) && p < q; p++) {
        const char *e = p + 12;
        if (e == q || (!strncmp(e, ".view", 5) && e + 5 == q)) return p;
    }
    return NULL;
}

bool url_is_subsonic(const char *url) { return stream_path(url) != NULL; }

static bool key_is(const char *p, size_t klen, const char *key) { return strlen(key) == klen && !strncmp(p, key, klen); }

char *url_for_fetch(const char *url, const app_config *c, int offset_s, url_ask ask) {
    const char *path = stream_path(url);
    if (!path) return xstrdup(url);

    sbuf b = {0};
    if (c->server_url[0]) sb_add(&b, c->server_url);
    else sb_addn(&b, url, (size_t)(path - url));

    const char *q = path + strcspn(path, "?#");
    sb_addn(&b, path, (size_t)(q - path));
    char sep = '?';
    int offset = offset_s;
    bool keep = ask == ASK_AS_SET && c->format == FMT_KEEP, raw = ask == ASK_AS_SET && c->format == FMT_ORIGINAL;
    if (*q == '?') {
        for (const char *p = q + 1; *p && *p != '#';) {
            size_t w = strcspn(p, "&#"), k = strcspn(p, "=&#");
            // An estimated length is a guess, and the end of the track would be cut to match it.
            bool drop = !w || key_is(p, k, "estimateContentLength") ||
                        (!keep && (key_is(p, k, "format") || key_is(p, k, "maxBitRate")));
            if (key_is(p, k, "timeOffset")) { if (p[k] == '=') offset += atoi(p + k + 1); drop = true; }
            if (!drop) { sb_addn(&b, &sep, 1); sb_addn(&b, p, w); sep = '&'; }
            p += w;
            if (*p == '&') p++;
        }
    }
    if (!keep) {
        sb_fmt(&b, "%cformat=%s", sep, raw ? "raw" : "mp3");
        if (!raw && ask != ASK_ANY_MP3) sb_fmt(&b, "&maxBitRate=%d", c->max_bitrate);
        sep = '&';
    }
    if (offset > 0) sb_fmt(&b, "%ctimeOffset=%d", sep, offset);
    if (b.oom) { sb_free(&b); return NULL; }
    return b.s;
}

char *url_redacted(const char *url) {
    size_t n = strcspn(url, "?#");
    const char *scheme = strstr(url, "://");
    const char *host = scheme && scheme < url + n ? scheme + 3 : url;
    size_t authority = strcspn(host, "/?#");
    const char *at = NULL;
    for (const char *p = host; p < host + authority; p++) if (*p == '@') at = p;
    sbuf b = {0};
    sb_addn(&b, url, (size_t)(host - url));
    sb_addn(&b, at ? at + 1 : host, (size_t)(url + n - (at ? at + 1 : host)));
    return b.s ? b.s : xstrdup("");
}
