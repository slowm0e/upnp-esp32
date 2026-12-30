// Hands every HTTP request to app_handle(). Only the firmware update lives here.
#include "board.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define MAX_BODY (48 * 1024)
static const char TAG[] = "web";
static app *A;

static const char *status_line(int s) {
    switch (s) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 409: return "409 Conflict";
    case 412: return "412 Precondition Failed";
    case 503: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
    }
}

static void head(httpd_req_t *r, const char *name, char *out, size_t cap) {
    if (httpd_req_get_hdr_value_str(r, name, out, cap) != ESP_OK) *out = 0;
}

static int receive(httpd_req_t *r, char *buf, int cap) {
    for (int waits = 0; waits < 3; waits++) {
        int n = httpd_req_recv(r, buf, (size_t)cap);
        if (n != HTTPD_SOCK_ERR_TIMEOUT) return n;
    }
    return -1;
}

static void do_restart(void *arg) {
    app_bye(arg);
    esp_restart();
}

void restart_soon(app *a) {
    esp_timer_handle_t t;
    esp_timer_create_args_t c = {.callback = do_restart, .arg = a, .name = "restart"};
    if (esp_timer_create(&c, &t) != ESP_OK || esp_timer_start_once(t, 1500 * 1000) != ESP_OK) esp_restart();
}

static esp_err_t say(httpd_req_t *r, const char *status, const char *json) {
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, json);
}

static esp_err_t update(httpd_req_t *r) {
    static bool running;
    char x[8];
    head(r, "X-Speaker", x, sizeof x);
    if (!*x) return say(r, "403 Forbidden", "{\"error\":\"missing X-Speaker header\"}");
    if (running) return say(r, "409 Conflict", "{\"error\":\"An update is already running.\"}");
    const esp_partition_t *to = esp_ota_get_next_update_partition(NULL);
    int left = (int)r->content_len;
    char *buf = malloc(4096);
    // The file has to be this program for this chip. A flasher image would also start with E9.
    const int need = (int)(sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t));
    const char *err = !buf || !to ? "Not enough memory." : left < 100000 || left > (int)to->size ? "This is not an update file for the speaker." : NULL;
    esp_ota_handle_t h = 0;
    int have = 0;
    running = true;
    while (!err && have < need) {
        int n = receive(r, buf + have, 4096 - have);
        if (n <= 0) err = "The upload was interrupted.";
        else have += n;
    }
    if (!err) {
        const esp_app_desc_t *d = (const void *)(buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
        const esp_app_desc_t *me = esp_app_get_description();
        if ((uint8_t)buf[0] != ESP_IMAGE_HEADER_MAGIC || d->magic_word != ESP_APP_DESC_MAGIC_WORD ||
            strncmp(d->project_name, me->project_name, sizeof d->project_name))
            err = "This is not an update file for the speaker. Use tempus-speaker-update.bin.";
        else if (esp_ota_begin(to, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) err = "The update could not be started.";
    }
    if (!err) {
        player_stop(A->pl);         // writing flash stalls everything else for moments at a time
        left -= have;
        for (;;) {
            if (esp_ota_write(h, buf, (size_t)have) != ESP_OK) { err = "The flash could not be written."; break; }
            if (!left) break;
            have = receive(r, buf, left < 4096 ? left : 4096);
            if (have <= 0) { err = "The upload was interrupted."; break; }
            left -= have;
        }
        if (err) esp_ota_abort(h);
        else if (esp_ota_end(h) != ESP_OK) err = "The file is damaged.";
        else if (esp_ota_set_boot_partition(to) != ESP_OK) err = "The update could not be activated.";
    }
    free(buf);
    running = false;
    if (err) {
        ESP_LOGW(TAG, "update refused: %s", err);
        char json[160];
        snprintf(json, sizeof json, "{\"error\":\"%s\"}", err);
        say(r, "400 Bad Request", json);
        return ESP_FAIL;            // closes the connection, there may be unread data on it
    }
    ESP_LOGI(TAG, "update installed, restarting");
    say(r, "200 OK", "{\"ok\":true}");
    restart_soon(A);
    return ESP_OK;
}

static esp_err_t handle(httpd_req_t *r) {
    if (r->method == HTTP_POST && !strncmp(r->uri, "/api/update", 11)) return update(r);

    // Too big for the stack together with the reply. Only the server's one task comes here.
    static request rq;
    static char path[128];
    memset(&rq, 0, sizeof rq);
    char *body = NULL;
    int len = (int)r->content_len;
    if (len > MAX_BODY) { httpd_resp_send_err(r, HTTPD_413_CONTENT_TOO_LARGE, NULL); return ESP_FAIL; }
    if (len > 0) {
        body = malloc((size_t)len + 1);
        if (!body) { httpd_resp_send_500(r); return ESP_FAIL; }
        for (int n = 0; n < len;) {
            int k = receive(r, body + n, len - n);
            if (k <= 0) { free(body); return ESP_FAIL; }
            n += k;
        }
        body[len] = 0;
    }
    copy_str(path, sizeof path, r->uri);
    path[strcspn(path, "?")] = 0;
    rq.path = path;
    rq.body = body ? body : "";
    rq.method = r->method == HTTP_GET ? M_GET : r->method == HTTP_POST ? M_POST : r->method == HTTP_SUBSCRIBE ? M_SUBSCRIBE
              : r->method == HTTP_UNSUBSCRIBE ? M_UNSUBSCRIBE : M_OTHER;
    struct sockaddr_in peer = {0};
    socklen_t pl = sizeof peer;
    if (!getpeername(httpd_req_to_sockfd(r), (struct sockaddr *)&peer, &pl)) inet_ntop(AF_INET, &peer.sin_addr, rq.peer, sizeof rq.peer);
    head(r, "SOAPAction", rq.soap_action, sizeof rq.soap_action);
    head(r, "CALLBACK", rq.callback, sizeof rq.callback);
    head(r, "SID", rq.sid, sizeof rq.sid);
    head(r, "NT", rq.nt, sizeof rq.nt);
    head(r, "TIMEOUT", rq.timeout, sizeof rq.timeout);
    head(r, "X-Speaker", rq.x_speaker, sizeof rq.x_speaker);

    response rs;
    app_handle(A, &rq, &rs);
    free(body);
    httpd_resp_set_status(r, status_line(rs.status));
    httpd_resp_set_type(r, rs.type);
    if (*rs.sid) {
        httpd_resp_set_hdr(r, "SID", rs.sid);
        httpd_resp_set_hdr(r, "TIMEOUT", rs.timeout);
    }
    if (rq.method == M_POST && !strncmp(path, "/ctl/", 5)) httpd_resp_set_hdr(r, "EXT", "");
    esp_err_t e = httpd_resp_sendstr(r, rs.fixed ? rs.fixed : sb_str(&rs.body));
    sb_free(&rs.body);
    return e;
}

void web_start(app *a) {
    A = a;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.server_port = (uint16_t)a->http_port;
    c.stack_size = 8 * 1024;
    c.max_open_sockets = 8;
    c.lru_purge_enable = true;          // phones leave idle connections open; the oldest makes room
    c.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t s;
    ESP_ERROR_CHECK(httpd_start(&s, &c));
    static const httpd_method_t methods[] = {HTTP_GET, HTTP_POST, HTTP_SUBSCRIBE, HTTP_UNSUBSCRIBE};
    for (int i = 0; i < 4; i++) {
        httpd_uri_t u = {.uri = "/*", .method = methods[i], .handler = handle};
        ESP_ERROR_CHECK(httpd_register_uri_handler(s, &u));
    }
}
