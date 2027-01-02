#include "board.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdio.h>
#include <string.h>

static const char TAG[] = "speaker";
static app A;

// ---- settings in flash, one key each, so that a later version can add some without losing any

static void load_config(app_config *c) {
    *c = (app_config){
        .name = CONFIG_SPEAKER_NAME, .server_url = CONFIG_SPEAKER_SERVER_URL,
#if CONFIG_SPEAKER_FORMAT_ORIGINAL
        .format = FMT_ORIGINAL,
#elif CONFIG_SPEAKER_FORMAT_KEEP
        .format = FMT_KEEP,
#endif
#if CONFIG_SPEAKER_MONO
        .mono = true,
#endif
#if CONFIG_SPEAKER_LOUDNESS
        .loudness = true,
#endif
        .max_bitrate = CONFIG_SPEAKER_MAX_BITRATE, .vol_start = CONFIG_SPEAKER_VOL_START, .vol_max = CONFIG_SPEAKER_VOL_MAX};
    nvs_handle_t h;
    if (nvs_open("speaker", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof c->name;
    nvs_get_str(h, "name", c->name, &n);
    n = sizeof c->server_url;
    nvs_get_str(h, "server", c->server_url, &n);
    int32_t v;
    if (nvs_get_i32(h, "channels", &v) == ESP_OK) c->mono = v == 1;
    if (nvs_get_i32(h, "loudness", &v) == ESP_OK) c->loudness = v == 1;
    if (nvs_get_i32(h, "keep", &v) == ESP_OK) c->format = (music_format)v;
    if (nvs_get_i32(h, "bitrate", &v) == ESP_OK) c->max_bitrate = v;
    if (nvs_get_i32(h, "vol_start", &v) == ESP_OK) c->vol_start = v;
    if (nvs_get_i32(h, "vol_max", &v) == ESP_OK) c->vol_max = v;
    n = sizeof c->address;
    nvs_get_blob(h, "address", &c->address, &n);
    nvs_close(h);
}

static void save_config(const app_config *c) {
    nvs_handle_t h;
    esp_err_t e = nvs_open("speaker", NVS_READWRITE, &h);
    if (e == ESP_OK) {
        nvs_set_str(h, "name", c->name);
        nvs_set_str(h, "server", c->server_url);
        nvs_set_i32(h, "channels", c->mono);
        nvs_set_i32(h, "loudness", c->loudness);
        nvs_set_i32(h, "keep", c->format);
        nvs_set_i32(h, "bitrate", c->max_bitrate);
        nvs_set_i32(h, "vol_start", c->vol_start);
        nvs_set_i32(h, "vol_max", c->vol_max);
        nvs_set_blob(h, "address", &c->address, sizeof c->address);
        e = nvs_commit(h);
        nvs_close(h);
    }
    if (e != ESP_OK) ESP_LOGE(TAG, "settings not saved: %s", esp_err_to_name(e));
    address_set(&c->address);
}

static unsigned free_ram(void) { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

void app_main(void) {
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);

    // The audio starts first: from here on the DAC gets a clock and silence.
    const audio_ops *audio = audio_init();
    load_config(&A.cfg);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(A.udn, sizeof A.udn, "uuid:7e3b5c1a-54d2-4b1e-9f00-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    copy_str(A.version, sizeof A.version, esp_app_get_description()->version);
    A.http_port = 80;
    A.ssdp_port = 1900;
    A.mdns_port = 5353;
    A.save_config = save_config;
    A.network = wifi_network;
    A.ip_taken = address_taken;
    A.free_ram = free_ram;

    size_t psram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    int ring = CONFIG_SPEAKER_BUFFER_KB * 1024;
    const size_t rest = 192 * 1024;                 // for the FLAC decoder, the network and replies
    if (psram < (size_t)ring + rest && psram >= 512 * 1024 + rest) ring = 512 * 1024;
    if (psram < (size_t)ring + rest) {
        // Not a board this was made for. It still plays, but a Wi-Fi hiccup is heard sooner.
        ESP_LOGW(TAG, "%u bytes of PSRAM found, using a small buffer", (unsigned)psram);
        ring = 64 * 1024;
    }
    config_sanitize(&A.cfg);
    char host[33];
    config_hostname(A.cfg.name, host, sizeof host);
    wifi_init(host, &A.cfg.address);
    if (!app_start(&A, audio, ring)) {
        ESP_LOGE(TAG, "not enough memory to start");
        port_sleep_ms(5000);
        esp_restart();
    }
    web_start(&A);
    setup_serial_start(&A);
    ESP_LOGI(TAG, "%s %s is running, %u bytes of internal RAM free", A.cfg.name, A.version, free_ram());

    // A new version is kept only after it has been online for a while. Otherwise the next restart
    // goes back to the one before.
    char ip[16];
    while (!port_local_ip(ip)) port_sleep_ms(1000);
    port_sleep_ms(20000);
    esp_ota_mark_app_valid_cancel_rollback();
}
