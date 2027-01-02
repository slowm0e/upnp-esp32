#pragma once
#include "app.h"
#include "esp_netif.h"
#include "port.h"

const audio_ops *audio_init(void);

// Wi-Fi. The network and its password are kept by the Wi-Fi driver itself, in flash.
void wifi_init(const char *hostname, const net_address *a);
bool wifi_try(const char *ssid, const char *password);  // up to 25 s; keeps the old network when it fails
void wifi_network(net_info *out);
void wifi_scan(void (*found)(void *ctx, const char *ssid, int rssi, bool secured), void *ctx);

void address_init(esp_netif_t *n, int got_ip_event, const net_address *a);
void address_set(const net_address *a);  // in a second, and only when it is a different one
void address_offline(void);
bool address_get(net_address *now);
bool address_taken(const char *ip);

void web_start(app *a);
void setup_serial_start(app *a);        // Improv on both USB sockets
void restart_soon(app *a);
