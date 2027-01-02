// The "upmpdcli" half: UPnP actions in, player commands out.
#include "app.h"
#include "port.h"
#include <stdlib.h>
#include <string.h>

typedef struct { app *a; const char *body; sbuf *out; int err; } call;
typedef struct { const char *name; void (*fn)(call *c); } action;

static void out_str(call *c, const char *name, const char *v) {
    sb_fmt(c->out, "<%s>", name);
    sb_xml(c->out, v);
    sb_fmt(c->out, "</%s>", name);
}
static void out_int(call *c, const char *name, int v) { sb_fmt(c->out, "<%s>%d</%s>", name, v, name); }
static void out_clock(call *c, const char *name, int64_t ms) {
    char t[16];
    format_clock(t, ms);
    out_str(c, name, t);
}

static void result(call *c, player_result r) {
    if (r == PLAYER_WRONG_STATE) c->err = 701;
    if (r == PLAYER_BAD_TARGET) c->err = 711;
}

static void set_uri(call *c, const char *uri_arg, const char *meta_arg, void (*set)(player *, const char *, const char *)) {
    char *uri = xml_text(c->body, uri_arg), *meta = xml_text(c->body, meta_arg);
    if (!uri) c->err = 402;
    else set(c->a->pl, uri + strspn(uri, " \r\n\t"), meta ? meta : "");
    free(uri);
    free(meta);
}

static void SetAVTransportURI(call *c) { set_uri(c, "CurrentURI", "CurrentURIMetaData", player_set_uri); }
static void SetNextAVTransportURI(call *c) { set_uri(c, "NextURI", "NextURIMetaData", player_set_next); }
static void Play(call *c) { result(c, player_play(c->a->pl)); }
static void Pause(call *c) { result(c, player_pause(c->a->pl)); }
static void Stop(call *c) { player_stop(c->a->pl); }
static void SkipRefused(call *c) { c->err = 701; }      // the queue lives in Tempus, not here

static void Seek(call *c) {
    char *unit = xml_text(c->body, "Unit"), *target = xml_text(c->body, "Target");
    if (!unit || !target) c->err = 402;
    else if (strcmp(unit, "REL_TIME") && strcmp(unit, "ABS_TIME")) c->err = 710;
    else {
        int64_t ms = parse_clock_ms(target);
        result(c, ms < 0 ? PLAYER_BAD_TARGET : player_seek(c->a->pl, ms));
    }
    free(unit);
    free(target);
}

static void GetTransportInfo(call *c) {
    player_snapshot s;
    player_get(c->a->pl, &s);
    out_str(c, "CurrentTransportState", player_state_name(s.state));
    out_str(c, "CurrentTransportStatus", s.failed ? "ERROR_OCCURRED" : "OK");
    out_str(c, "CurrentSpeed", "1");
    player_snapshot_free(&s);
}

static void GetPositionInfo(call *c) {
    player_snapshot s;
    player_get(c->a->pl, &s);
    // 716 is how Tempus learns that the stream could not be fetched. It then tries the server's IP
    // address, or shows an error that names the server.
    if (s.failed) c->err = 716;
    bool media = s.state != PL_NO_MEDIA;
    out_int(c, "Track", media);
    out_clock(c, "TrackDuration", s.duration_ms);
    out_str(c, "TrackMetaData", s.meta);
    out_str(c, "TrackURI", s.uri);          // exactly as Tempus sent it, never the rewritten one
    out_clock(c, "RelTime", s.position_ms);
    out_clock(c, "AbsTime", s.position_ms);
    out_str(c, "RelCount", "2147483647");
    out_str(c, "AbsCount", "2147483647");
    player_snapshot_free(&s);
}

static void GetMediaInfo(call *c) {
    player_snapshot s;
    player_get(c->a->pl, &s);
    out_int(c, "NrTracks", s.state != PL_NO_MEDIA);
    out_clock(c, "MediaDuration", s.duration_ms);
    out_str(c, "CurrentURI", s.uri);
    out_str(c, "CurrentURIMetaData", s.meta);
    out_str(c, "NextURI", s.next_uri);
    out_str(c, "NextURIMetaData", s.next_meta);
    out_str(c, "PlayMedium", s.state != PL_NO_MEDIA ? "NETWORK" : "NONE");
    out_str(c, "RecordMedium", "NOT_IMPLEMENTED");
    out_str(c, "WriteStatus", "NOT_IMPLEMENTED");
    player_snapshot_free(&s);
}

static void GetDeviceCapabilities(call *c) {
    out_str(c, "PlayMedia", "NETWORK");
    out_str(c, "RecMedia", "NOT_IMPLEMENTED");
    out_str(c, "RecQualityModes", "NOT_IMPLEMENTED");
}
static void GetTransportSettings(call *c) {
    out_str(c, "PlayMode", "NORMAL");
    out_str(c, "RecQualityMode", "NOT_IMPLEMENTED");
}
static void GetCurrentTransportActions(call *c) {
    player_snapshot s;
    player_get(c->a->pl, &s);
    static const char *const by_state[] = {"", "Play", "Stop,Pause,Seek", "Stop,Pause,Seek", "Play,Stop,Seek"};
    out_str(c, "Actions", by_state[s.state]);
    player_snapshot_free(&s);
}

static void GetVolume(call *c) {
    player_snapshot s;
    player_get(c->a->pl, &s);
    out_int(c, "CurrentVolume", s.volume);
    player_snapshot_free(&s);
}
static void GetMute(call *c) {
    player_snapshot s;
    player_get(c->a->pl, &s);
    out_int(c, "CurrentMute", s.mute);
    player_snapshot_free(&s);
}
static void SetVolume(call *c) {
    char *v = xml_text(c->body, "DesiredVolume"), *end;
    // A missing or odd number must never turn into a loud one.
    long n = v ? strtol(v, &end, 10) : 0;
    if (!v || end == v || n < 0 || n > 100) c->err = 402;
    else player_set_volume(c->a->pl, (int)n);
    free(v);
}
static void SetMute(call *c) {
    char *v = xml_text(c->body, "DesiredMute");
    if (!v) c->err = 402;
    else player_set_mute(c->a->pl, !strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "yes"));
    free(v);
}
static void ListPresets(call *c) { out_str(c, "CurrentPresetNameList", "FactoryDefaults"); }
static void SelectPreset(call *c) { (void)c; }

static void GetProtocolInfo(call *c) {
    out_str(c, "Source", "");
    out_str(c, "Sink", "http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*,http-get:*:audio/mpeg:DLNA.ORG_PN=MP3,"
                       "http-get:*:audio/flac:*,http-get:*:audio/x-flac:*");
}
static void GetCurrentConnectionIDs(call *c) { out_str(c, "ConnectionIDs", "0"); }
static void GetCurrentConnectionInfo(call *c) {
    out_int(c, "RcsID", 0);
    out_int(c, "AVTransportID", 0);
    out_str(c, "ProtocolInfo", "");
    out_str(c, "PeerConnectionManager", "");
    out_int(c, "PeerConnectionID", -1);
    out_str(c, "Direction", "Input");
    out_str(c, "Status", "OK");
}

#define A(n) {#n, n}
static const action avt[] = {A(SetAVTransportURI), A(SetNextAVTransportURI), A(Play), A(Pause), A(Stop), A(Seek),
    A(GetTransportInfo), A(GetPositionInfo), A(GetMediaInfo), A(GetDeviceCapabilities), A(GetTransportSettings),
    A(GetCurrentTransportActions), {"Next", SkipRefused}, {"Previous", SkipRefused}, {0}};
static const action rc[] = {A(GetVolume), A(SetVolume), A(GetMute), A(SetMute), A(ListPresets), A(SelectPreset), {0}};
static const action cm[] = {A(GetProtocolInfo), A(GetCurrentConnectionIDs), A(GetCurrentConnectionInfo), {0}};
static const struct { const char *key, *type; const action *list; } services[] = {
    {"avt", "AVTransport", avt}, {"rc", "RenderingControl", rc}, {"cm", "ConnectionManager", cm}};

static const char *error_text(int e) {
    switch (e) {
    case 401: return "Invalid Action";
    case 402: return "Invalid Args";
    case 701: return "Transition not available";
    case 710: return "Seek mode not supported";
    case 711: return "Illegal seek target";
    case 716: return "Resource not found";
    default: return "Action Failed";
    }
}

#define ENV "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" " \
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"

void soap_handle(app *a, const char *service, const request *rq, response *rs) {
    int s = 0;
    while (s < 3 && strcmp(service, services[s].key)) s++;
    if (s == 3) { rs->status = 404; return; }

    // SOAPAction: "urn:schemas-upnp-org:service:AVTransport:1#Play"
    char name[48] = "";
    const char *h = strchr(rq->soap_action, '#');
    if (h) copy_str(name, sizeof name, h + 1);
    name[strcspn(name, "\" ")] = 0;

    const action *ac = services[s].list;
    while (ac->name && strcmp(ac->name, name)) ac++;
    sbuf args = {0};
    call c = {a, rq->body, &args, 0};
    if (ac->name) ac->fn(&c);
    else { c.err = 401; LOGW("unknown action %s", name); }

    rs->type = "text/xml; charset=\"utf-8\"";
    if (args.oom) c.err = 501;
    if (c.err) {
        rs->status = 500;
        sb_fmt(&rs->body, ENV "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
               "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>%d</errorCode><errorDescription>%s</errorDescription>"
               "</UPnPError></detail></s:Fault></s:Body></s:Envelope>", c.err, error_text(c.err));
    } else {
        rs->status = 200;
        sb_fmt(&rs->body, ENV "<u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">", name, services[s].type);
        sb_add(&rs->body, sb_str(&args));
        sb_fmt(&rs->body, "</u:%sResponse></s:Body></s:Envelope>", name);
    }
    sb_free(&args);
}
