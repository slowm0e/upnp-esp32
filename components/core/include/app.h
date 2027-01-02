// One speaker: configuration, player and everything UPnP. The web server hands every request to
// app_handle(), so the whole behaviour can be tested on a computer.
#pragma once
#include "config.h"
#include "player.h"
#include "util.h"
#include <pthread.h>

#define SPEAKER_VERSION_MAX 32

typedef enum { M_GET, M_POST, M_SUBSCRIBE, M_UNSUBSCRIBE, M_OTHER } http_method;

typedef struct {
    http_method method;
    const char *path;                       // without the query
    const char *body;                       // zero-terminated, "" when empty
    char peer[16];                          // IPv4 address of the caller
    // The headers that matter, "" when absent.
    char soap_action[160], callback[256], sid[64], nt[32], timeout[32], x_speaker[8], host[64];
} request;

typedef struct {
    int status;
    const char *type;
    sbuf body;
    const char *fixed;                      // used instead of body when set
    char sid[64], timeout[32];              // SUBSCRIBE answers
} response;

#define MAX_SUBS 8
typedef struct {
    bool used, avt;                         // avt: AVTransport, else RenderingControl
    char sid[48], host[16], path[128];
    int port, fails;
    unsigned seq;
    bool pending;
    uint64_t expires, not_before;
} subscription;

// What the board knows about its network.
typedef struct {
    net_address now;                         // in use at the moment. Not fixed when the fixed one did not work
    char ssid[33], mac[18];
    int rssi;
} net_info;

typedef struct app {
    app_config cfg;
    player *pl;
    char udn[48];                           // "uuid:…", stable, made from the MAC
    char hostname[33];
    char version[SPEAKER_VERSION_MAX];
    int http_port, ssdp_port, mdns_port;

    // Stores the settings for good. Runs without the lock held.
    void (*save_config)(const app_config *c);
    void (*network)(net_info *out);
    bool (*ip_taken)(const char *ip);       // does another device have it? Takes up to a second
    unsigned (*free_ram)(void);

    pthread_mutex_t m;                      // guards cfg, hostname and subs
    pthread_cond_t cv;
    subscription subs[MAX_SUBS];
    bool announce;                          // the name changed: tell the network again
} app;

// cfg, udn, version, ports and the hooks must be filled in. Starts all threads.
bool app_start(app *a, const audio_ops *audio, int ring_bytes);
void app_handle(app *a, const request *rq, response *rs);
void app_get_config(app *a, app_config *out);
void app_bye(app *a);                       // ssdp:byebye before a restart

// --- parts, exposed for app.c and the tests ---
void desc_device(app *a, sbuf *b);
bool desc_scpd(const char *which, sbuf *b);                 // "avt", "rc", "cm"
void soap_handle(app *a, const char *service, const request *rq, response *rs);
void gena_subscribe(app *a, bool avt, const request *rq, response *rs);
void gena_unsubscribe(app *a, const request *rq, response *rs);
void gena_changed(app *a, int what);        // PLAYER_CHANGED_*
void *gena_main(void *a);
void *discovery_main(void *a);
// The answer to one M-SEARCH packet, or an empty buffer. One packet per matching target.
int ssdp_answer(app *a, const char *packet, const char *ip, sbuf out[], int max, int *mx);
// Builds the answer to an mDNS question for <hostname>.local. 0 when it is not for us.
int mdns_answer(const uint8_t *q, int qlen, const char *hostname, const uint8_t ip[4], bool legacy, uint8_t *out, int cap);
extern const char settings_page[];
