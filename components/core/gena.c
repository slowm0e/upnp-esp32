// UPnP events. Tempus shows a volume control for this speaker only after the first volume event,
// so this is not a nicety.
#include "app.h"
#include "http_client.h"
#include "port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SUB_SECONDS 1800
#define SPACING_MS 200          // at most five events a second per listener

static int granted(const char *timeout) {
    int s = !strncmp(timeout, "Second-", 7) ? atoi(timeout + 7) : 0;
    return s < 60 || s > SUB_SECONDS ? SUB_SECONDS : s;
}

static void grant(subscription *s, const request *rq, response *rs) {
    int sec = granted(rq->timeout);
    s->expires = port_ms() + (uint64_t)sec * 1000;
    rs->status = 200;
    copy_str(rs->sid, sizeof rs->sid, s->sid);
    snprintf(rs->timeout, sizeof rs->timeout, "Second-%d", sec);
}

static subscription *find(app *a, const char *sid) {
    for (int i = 0; i < MAX_SUBS; i++) if (a->subs[i].used && !strcmp(a->subs[i].sid, sid)) return &a->subs[i];
    return NULL;
}

void gena_subscribe(app *a, bool avt, const request *rq, response *rs) {
    rs->status = 412;
    pthread_mutex_lock(&a->m);
    if (*rq->sid) {             // renewal
        subscription *s = find(a, rq->sid);
        if (s) grant(s, rq, rs);
        pthread_mutex_unlock(&a->m);
        return;
    }
    pthread_mutex_unlock(&a->m);

    char url[256];
    const char *lt = strchr(rq->callback, '<');
    copy_str(url, sizeof url, lt ? lt + 1 : "");
    url[strcspn(url, ">")] = 0;
    url_parts u;
    // Events go back to whoever asked and nowhere else, so nobody can aim them at another machine.
    if (strcmp(rq->nt, "upnp:event") || !url_split(url, &u) || u.tls || strcmp(u.host, rq->peer)) return;

    pthread_mutex_lock(&a->m);
    subscription *s = &a->subs[0];
    for (int i = 0; i < MAX_SUBS; i++) {
        subscription *t = &a->subs[i];
        if (!t->used) { s = t; break; }
        if (t->expires < s->expires) s = t;
    }
    memset(s, 0, sizeof *s);
    s->used = s->pending = true;
    s->avt = avt;
    snprintf(s->sid, sizeof s->sid, "uuid:%08x-%04x-4%03x-8%03x-%08x%04x", (unsigned)port_random(), (unsigned)port_random() & 0xffff,
             (unsigned)port_random() & 0xfff, (unsigned)port_random() & 0xfff, (unsigned)port_random(), (unsigned)port_random() & 0xffff);
    copy_str(s->host, sizeof s->host, u.host);
    s->port = u.port;
    copy_str(s->path, sizeof s->path, *u.path ? u.path : "/");
    s->not_before = port_ms() + 100;    // the answer to SUBSCRIBE has to arrive first
    grant(s, rq, rs);
    pthread_cond_signal(&a->cv);
    pthread_mutex_unlock(&a->m);
}

void gena_unsubscribe(app *a, const request *rq, response *rs) {
    pthread_mutex_lock(&a->m);
    subscription *s = find(a, rq->sid);
    if (s) s->used = false;
    rs->status = s ? 200 : 412;
    pthread_mutex_unlock(&a->m);
}

void gena_changed(app *a, int what) {
    pthread_mutex_lock(&a->m);
    for (int i = 0; i < MAX_SUBS; i++)
        if (a->subs[i].used && (what & (a->subs[i].avt ? PLAYER_CHANGED_TRANSPORT : PLAYER_CHANGED_VOLUME))) a->subs[i].pending = true;
    pthread_cond_signal(&a->cv);
    pthread_mutex_unlock(&a->m);
}

static void attr(sbuf *b, const char *name, const char *v) {
    sb_fmt(b, "<%s val=\"", name);
    sb_xml(b, v);
    sb_add(b, "\"/>");
}

static void last_change(app *a, bool avt, sbuf *b) {
    player_snapshot s;
    player_get(a->pl, &s);
    if (avt) {
        char t[16];
        format_clock(t, s.duration_ms);
        sb_add(b, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">");
        attr(b, "TransportState", player_state_name(s.state));
        attr(b, "TransportStatus", s.failed ? "ERROR_OCCURRED" : "OK");
        attr(b, "AVTransportURI", s.uri);
        attr(b, "CurrentTrackURI", s.uri);
        attr(b, "CurrentTrackDuration", t);
        attr(b, "CurrentTrackMetaData", s.meta);
        attr(b, "NextAVTransportURI", s.next_uri);
    } else {
        sb_fmt(b, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\">"
                  "<Volume channel=\"Master\" val=\"%d\"/><Mute channel=\"Master\" val=\"%d\"/>", s.volume, s.mute);
    }
    sb_add(b, "</InstanceID></Event>");
    player_snapshot_free(&s);
}

static void send_event(app *a, const subscription *s, int *status) {
    sbuf change = {0}, body = {0}, msg = {0};
    last_change(a, s->avt, &change);
    sb_add(&body, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\"><e:property><LastChange>");
    sb_xml(&body, sb_str(&change));
    sb_add(&body, "</LastChange></e:property></e:propertyset>");
    sb_fmt(&msg, "NOTIFY %s HTTP/1.1\r\nHOST: %s:%d\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\nCONTENT-LENGTH: %u\r\n"
                 "NT: upnp:event\r\nNTS: upnp:propchange\r\nSID: %s\r\nSEQ: %u\r\nCONNECTION: close\r\n\r\n",
           s->path, s->host, s->port, (unsigned)body.len, s->sid, s->seq);
    sb_add(&msg, sb_str(&body));
    *status = change.oom || body.oom || msg.oom ? 0 : http_send(s->host, s->port, msg.s, (int)msg.len, 2000);
    sb_free(&change);
    sb_free(&body);
    sb_free(&msg);
}

void *gena_main(void *arg) {
    app *a = arg;
    for (;;) {
        pthread_mutex_lock(&a->m);
        subscription job;
        int slot = -1;
        while (slot < 0) {
            uint64_t now = port_ms(), wake = now + 5000;
            for (int i = 0; i < MAX_SUBS; i++) {
                subscription *s = &a->subs[i];
                if (s->used && s->expires < now) s->used = false;
                if (!s->used || !s->pending) continue;
                if (s->not_before <= now) { slot = i; break; }
                if (s->not_before < wake) wake = s->not_before;
            }
            if (slot >= 0) break;
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            uint64_t ns = (uint64_t)t.tv_nsec + (wake - now + 1) * 1000000ull;
            t.tv_sec += (time_t)(ns / 1000000000ull);
            t.tv_nsec = (long)(ns % 1000000000ull);
            pthread_cond_timedwait(&a->cv, &a->m, &t);
        }
        a->subs[slot].pending = false;
        job = a->subs[slot];
        pthread_mutex_unlock(&a->m);

        int status = 0;
        send_event(a, &job, &status);

        pthread_mutex_lock(&a->m);
        subscription *s = &a->subs[slot];
        if (s->used && !strcmp(s->sid, job.sid)) {
            s->not_before = port_ms() + SPACING_MS;
            if (status / 100 == 2) {
                s->fails = 0;
                s->seq = s->seq == UINT32_MAX ? 1 : s->seq + 1;     // 0 is only ever the first event
            } else if (status == 412 || ++s->fails >= 3) s->used = false;
            else { s->pending = true; s->not_before = port_ms() + 1000; }
        }
        pthread_mutex_unlock(&a->m);
    }
    return NULL;
}
