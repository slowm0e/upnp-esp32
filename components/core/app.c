#include "app.h"
#include "port.h"
#include "stream_url.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void app_get_config(app *a, app_config *out) {
    pthread_mutex_lock(&a->m);
    *out = a->cfg;
    pthread_mutex_unlock(&a->m);
}

static void on_change(void *arg, int what) { gena_changed(arg, what); }

bool app_start(app *a, const audio_ops *audio, int ring_bytes) {
    pthread_mutex_init(&a->m, NULL);
    pthread_cond_init(&a->cv, NULL);
    config_sanitize(&a->cfg);
    config_hostname(a->cfg.name, a->hostname, sizeof a->hostname);
    a->pl = player_create(&a->cfg, audio, ring_bytes, on_change, a);
    return a->pl && port_thread("events", gena_main, a, 6 * 1024, 5, 0) && port_thread("discovery", discovery_main, a, 6 * 1024, 5, 0);
}

static void json_str(sbuf *b, const char *key, const char *v) {
    sb_fmt(b, "\"%s\":\"", key);
    sb_json(b, v);
    sb_add(b, "\",");
}

static void status_json(app *a, sbuf *b) {
    player_snapshot s;
    player_get(a->pl, &s);
    app_config c;
    app_get_config(a, &c);
    char host[33];
    pthread_mutex_lock(&a->m);
    memcpy(host, a->hostname, sizeof host);
    pthread_mutex_unlock(&a->m);
    char *title = xml_text(s.meta, "title"), *artist = xml_text(s.meta, "artist"), *url = url_redacted(s.uri);
    sb_add(b, "{");
    json_str(b, "name", c.name);
    json_str(b, "hostname", host);
    json_str(b, "version", a->version);
    json_str(b, "state", player_state_name(s.state));
    json_str(b, "title", title ? title : "");
    json_str(b, "artist", artist ? artist : "");
    json_str(b, "url", url);
    json_str(b, "error", s.error);
    json_str(b, "channels", c.mono ? "mono" : "stereo");
    json_str(b, "loudness", c.loudness ? "on" : "off");
    json_str(b, "server_url", c.server_url);
    json_str(b, "format", format_name(c.format));
    net_info n = {0};
    if (a->network) a->network(&n);
    const net_address *ad = c.address.fixed ? &c.address : &n.now;
    json_str(b, "address", c.address.fixed ? "fixed" : "auto");
    json_str(b, "ip", ad->ip);
    json_str(b, "mask", ad->mask);
    json_str(b, "router", ad->router);
    json_str(b, "dns", ad->dns);
    json_str(b, "now_ip", n.now.ip);
    json_str(b, "ssid", n.ssid);
    json_str(b, "mac", n.mac);
    json_str(b, "codec", !s.sample_rate ? "" : s.flac ? "FLAC" : "MP3");
    // The page only asks for the server's local address when there is a use for it.
    bool https = url_is_subsonic(s.uri) && !strncasecmp(s.uri, "https://", 8);
    sb_fmt(b, "\"ask_server\":%s,\"borrowed\":%s,", https || *c.server_url ? "true" : "false", c.address.fixed && !n.now.fixed ? "true" : "false");
    sb_fmt(b, "\"max_bitrate\":%d,\"vol_start\":%d,\"vol_max\":%d,\"volume\":%d,\"mute\":%s,", c.max_bitrate, c.vol_start, c.vol_max,
           s.volume, s.mute ? "true" : "false");
    sb_fmt(b, "\"position\":%lld,\"duration\":%lld,\"sample_rate\":%d,\"bits\":%d,\"dropouts\":%d,\"buffered\":%d,\"load\":%d,\"rssi\":%d,\"free_ram\":%u,\"uptime\":%llu}",
           (long long)s.position_ms, (long long)s.duration_ms, s.sample_rate, s.bits, s.dropouts, s.buffered_bytes, s.load,
           n.rssi, a->free_ram ? a->free_ram() : 0, (unsigned long long)(port_ms() / 1000));
    free(title);
    free(artist);
    free(url);
    player_snapshot_free(&s);
}

static void form_int(const char *body, const char *key, int *out) {
    char *v = form_value(body, key), *end;
    if (v) {
        long n = strtol(v, &end, 10);
        if (end != v) *out = (int)(n < -1 ? -1 : n > 100000 ? 100000 : n);
    }
    free(v);
}

// Only the IP address has to be given. The rest is usually the same as now.
static const char *form_address(app *a, const char *body, net_address *out) {
    char *v = form_value(body, "address");
    if (!v) return NULL;
    bool fixed = !strcmp(v, "fixed");
    free(v);
    memset(out, 0, sizeof *out);
    if (!(out->fixed = fixed)) return NULL;
    net_info n = {0};
    if (a->network) a->network(&n);
    *out = n.now;
    out->fixed = true;
    struct { const char *key; char *to; } f[] = {{"ip", out->ip}, {"mask", out->mask}, {"router", out->router}, {"dns", out->dns}};
    for (int i = 0; i < 4; i++) {
        if ((v = form_value(body, f[i].key)) && *v) copy_str(f[i].to, sizeof out->ip, v);
        free(v);
    }
    const char *wrong = address_problem(out);
    if (!wrong && strcmp(out->ip, n.now.ip) && a->ip_taken && a->ip_taken(out->ip)) wrong = "Another device already has this address.";
    return wrong;
}

static void apply_settings(app *a, const char *body, response *rs) {
    app_config c;
    app_get_config(a, &c);
    char *v;
    if ((v = form_value(body, "name"))) copy_str(c.name, sizeof c.name, v);
    free(v);
    bool bad_url = false;
    if ((v = form_value(body, "server_url"))) {
        bool given = v[strspn(v, " ")] != 0;
        copy_str(c.server_url, sizeof c.server_url, v + strspn(v, " "));
        config_sanitize(&c);
        bad_url = given && !c.server_url[0];
    }
    free(v);
    if ((v = form_value(body, "channels"))) c.mono = !strcmp(v, "mono");
    free(v);
    if ((v = form_value(body, "loudness"))) c.loudness = !strcmp(v, "on");
    free(v);
    if ((v = form_value(body, "format"))) format_parse(v, &c.format);
    free(v);
    form_int(body, "max_bitrate", &c.max_bitrate);
    form_int(body, "vol_start", &c.vol_start);
    form_int(body, "vol_max", &c.vol_max);
    const char *wrong = form_address(a, body, &c.address);
    if (bad_url) wrong = "The server address must look like http://192.168.1.10:4747";
    if (wrong) {
        rs->status = 400;
        sb_fmt(&rs->body, "{\"error\":\"%s\"}", wrong);
        return;
    }
    config_sanitize(&c);
    pthread_mutex_lock(&a->m);
    a->announce = strcmp(a->cfg.name, c.name) != 0;
    a->cfg = c;
    config_hostname(c.name, a->hostname, sizeof a->hostname);
    pthread_mutex_unlock(&a->m);
    player_config(a->pl, &c);
    if (a->save_config) a->save_config(&c);
    rs->status = 200;
    status_json(a, &rs->body);
}

static void api(app *a, const char *what, const request *rq, response *rs) {
    rs->type = "application/json";
    if (!strcmp(what, "status") && rq->method == M_GET) {
        rs->status = 200;
        status_json(a, &rs->body);
        return;
    }
    if (rq->method != M_POST) { rs->status = 405; return; }
    // Only our own page can send this header: a browser asks first when another site tries.
    if (!*rq->x_speaker) { rs->status = 403; sb_add(&rs->body, "{\"error\":\"missing X-Speaker header\"}"); return; }
    rs->status = 200;
    if (!strcmp(what, "settings")) { apply_settings(a, rq->body, rs); return; }
    if (!strcmp(what, "volume")) {
        int v = -1;
        form_int(rq->body, "volume", &v);
        if (v < 0 || v > 100) rs->status = 400;
        else player_set_volume(a->pl, v);
    } else if (!strcmp(what, "stop")) player_stop(a->pl);
    else if (!strcmp(what, "tone")) { if (!player_test_tone(a->pl)) rs->status = 409; }
    else rs->status = 404;
    sb_add(&rs->body, rs->status == 200 ? "{\"ok\":true}" : "{\"error\":\"not possible now\"}");
}

void app_handle(app *a, const request *rq, response *rs) {
    memset(rs, 0, sizeof *rs);
    rs->status = 404;
    rs->type = "text/plain";
    const char *p = rq->path;
    if (!strcmp(p, "/") && rq->method == M_GET) {
        rs->status = 200;
        rs->type = "text/html; charset=utf-8";
        rs->fixed = settings_page;
    } else if (!strcmp(p, "/desc.xml") && rq->method == M_GET) {
        rs->status = 200;
        rs->type = "text/xml; charset=\"utf-8\"";
        desc_device(a, &rs->body);
    } else if (!strncmp(p, "/scpd/", 6) && rq->method == M_GET) {
        char key[8];
        copy_str(key, sizeof key, p + 6);
        key[strcspn(key, ".")] = 0;
        if (desc_scpd(key, &rs->body)) { rs->status = 200; rs->type = "text/xml; charset=\"utf-8\""; }
    } else if (!strncmp(p, "/ctl/", 5) && rq->method == M_POST) {
        soap_handle(a, p + 5, rq, rs);
    } else if (!strncmp(p, "/evt/", 5) && (rq->method == M_SUBSCRIBE || rq->method == M_UNSUBSCRIBE)) {
        if (rq->method == M_UNSUBSCRIBE) gena_unsubscribe(a, rq, rs);
        else gena_subscribe(a, !strcmp(p + 5, "avt"), rq, rs);
    } else if (!strncmp(p, "/api/", 5)) api(a, p + 5, rq, rs);
    if (rs->body.oom) { sb_free(&rs->body); rs->status = 503; }
}
