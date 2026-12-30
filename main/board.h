#pragma once
#include "app.h"
#include "port.h"

const audio_ops *audio_init(void);

// Wi-Fi. The network and its password are kept by the Wi-Fi driver itself, in flash.
void wifi_init(const char *hostname);
bool wifi_try(const char *ssid, const char *password);  // up to 25 s; keeps the old network when it fails
int wifi_rssi(void);
void wifi_scan(void (*found)(void *ctx, const char *ssid, int rssi, bool secured), void *ctx);

void web_start(app *a);
void setup_serial_start(app *a);        // Improv on both USB sockets
void restart_soon(app *a);
