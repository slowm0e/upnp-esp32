#include "board.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ONLINE BIT0
#define FAILED BIT1

static const char TAG[] = "wifi_setup";
static EventGroupHandle_t bits;
static SemaphoreHandle_t busy;          // one scan or one attempt at a time
static esp_netif_t *netif;
static esp_timer_handle_t retry;
static volatile bool trying, hold;      // trying: from the flasher page. hold: no reconnecting during a scan
static volatile int attempts;

static bool configured(void) {
    wifi_config_t c;
    return esp_wifi_get_config(WIFI_IF_STA, &c) == ESP_OK && c.sta.ssid[0];
}

static void retry_now(void *arg) {
    (void)arg;
    if (!hold && !trying && configured()) esp_wifi_connect();
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (configured()) esp_wifi_connect();
        else ESP_LOGW(TAG, "no network yet: use the flasher page over USB");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        xEventGroupClearBits(bits, ONLINE);
        address_offline();
        if (trying) {
            if (d->reason == WIFI_REASON_ASSOC_LEAVE) return;       // our own disconnect from the old network
            if (++attempts < 3) esp_wifi_connect();
            else xEventGroupSetBits(bits, FAILED);
        } else if (!hold) {
            ESP_LOGW(TAG, "offline (reason %d), trying again", d->reason);
            esp_timer_stop(retry);
            esp_timer_start_once(retry, 2000 * 1000);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *g = data;
        ESP_LOGI(TAG, "online: http://" IPSTR "/", IP2STR(&g->ip_info.ip));
        xEventGroupSetBits(bits, ONLINE);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(bits, ONLINE);
    }
}

void wifi_init(const char *hostname, const net_address *a) {
    bits = xEventGroupCreate();
    busy = xSemaphoreCreateMutex();
    esp_timer_create_args_t t = {.callback = retry_now, .name = "wifi retry"};
    ESP_ERROR_CHECK(esp_timer_create(&t, &retry));
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(netif, hostname);
    address_init(netif, IP_EVENT_STA_GOT_IP, a);
    wifi_init_config_t c = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&c));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    esp_log_level_set("wifi", ESP_LOG_WARN);        // its chatter shares the wire with the setup page
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    // Power saving makes a station miss multicast, and then Tempus does not find the speaker.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

bool port_local_ip(char out[16]) {
    net_address now;
    if (!bits || !(xEventGroupGetBits(bits) & ONLINE) || !address_get(&now)) return false;
    memcpy(out, now.ip, 16);
    return true;
}

void wifi_network(net_info *out) {
    wifi_ap_record_t ap;
    uint8_t m[6];
    memset(out, 0, sizeof *out);
    address_get(&out->now);
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        copy_str(out->ssid, sizeof out->ssid, (const char *)ap.ssid);
        out->rssi = ap.rssi;
    }
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(out->mac, sizeof out->mac, MACSTR, MAC2STR(m));
}

bool wifi_try(const char *ssid, const char *password) {
    xSemaphoreTake(busy, portMAX_DELAY);
    wifi_config_t old = {0}, c = {0};
    bool had = esp_wifi_get_config(WIFI_IF_STA, &old) == ESP_OK && old.sta.ssid[0];
    memcpy(c.sta.ssid, ssid, strnlen(ssid, sizeof c.sta.ssid));
    memcpy(c.sta.password, password, strnlen(password, sizeof c.sta.password));
    c.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;      // the strongest access point, not the first one
    c.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    c.sta.pmf_cfg.capable = true;
    c.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    attempts = 0;
    trying = true;
    esp_timer_stop(retry);
    esp_wifi_disconnect();
    port_sleep_ms(300);
    xEventGroupClearBits(bits, ONLINE | FAILED);
    bool ok = esp_wifi_set_config(WIFI_IF_STA, &c) == ESP_OK && esp_wifi_connect() == ESP_OK &&
              (xEventGroupWaitBits(bits, ONLINE | FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(25000)) & ONLINE);
    if (!ok) {
        esp_wifi_disconnect();
        port_sleep_ms(300);
        if (!had) memset(&old, 0, sizeof old);
        esp_wifi_set_config(WIFI_IF_STA, &old);
    }
    trying = false;
    if (!ok && had) esp_wifi_connect();
    xSemaphoreGive(busy);
    return ok;
}

void wifi_scan(void (*found)(void *, const char *, int, bool), void *ctx) {
    xSemaphoreTake(busy, portMAX_DELAY);
    bool online = xEventGroupGetBits(bits) & ONLINE;
    hold = true;
    if (!online) {                                  // a scan is refused while a connection attempt runs
        esp_timer_stop(retry);
        esp_wifi_disconnect();
        port_sleep_ms(100);
    }
    uint16_t n = 24;
    wifi_ap_record_t *ap = calloc(n, sizeof *ap);
    if (ap && esp_wifi_scan_start(NULL, true) == ESP_OK && esp_wifi_scan_get_ap_records(&n, ap) == ESP_OK) {
        for (int i = 0; i < n; i++) {               // strongest first
            const char *s = (const char *)ap[i].ssid;
            bool seen = !*s;
            for (int j = 0; j < i && !seen; j++) seen = !strcmp(s, (const char *)ap[j].ssid);
            if (!seen) found(ctx, s, ap[i].rssi, ap[i].authmode != WIFI_AUTH_OPEN);
        }
    }
    free(ap);
    esp_wifi_clear_ap_list();
    hold = false;
    if (!online && configured()) esp_wifi_connect();
    xSemaphoreGive(busy);
}
