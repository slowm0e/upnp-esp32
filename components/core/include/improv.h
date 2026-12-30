// Improv Wi-Fi over serial (https://www.improv-wifi.com/serial/): lets the flasher page hand over
// the Wi-Fi name and password through the USB cable. This part only knows the packets.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { IMPROV_READY = 2, IMPROV_PROVISIONING = 3, IMPROV_PROVISIONED = 4 };
enum { IMPROV_ERR_NONE = 0, IMPROV_ERR_INVALID = 1, IMPROV_ERR_UNKNOWN = 2, IMPROV_ERR_CONNECT = 3 };
enum { IMPROV_CMD_WIFI = 1, IMPROV_CMD_STATE = 2, IMPROV_CMD_INFO = 3, IMPROV_CMD_SCAN = 4 };

typedef struct { uint8_t buf[272]; int n; } improv_parser;
typedef struct { int cmd; char ssid[33], password[65]; } improv_command;

// Feed every byte that arrives. 1 = a command is ready in *out, -1 = a damaged packet, else 0.
int improv_feed(improv_parser *p, uint8_t c, improv_command *out);

// Packets to send, including the line breaks around them. Return the length. out: 280 bytes.
int improv_state(uint8_t *out, int state);
int improv_error(uint8_t *out, int error);
int improv_result(uint8_t *out, int cmd, const char *const *strings, int count);

// The conversation itself. One call per byte received; answers go out through write().
typedef struct {
    void (*write)(void *arg, const uint8_t *data, int len);     // must send the packet in one piece
    bool (*connect)(void *arg, const char *ssid, const char *password);     // blocks, stores on success
    bool (*url)(void *arg, char *out, int cap);                 // "http://…/", false while offline
    // Calls found() for every network, strongest first.
    void (*scan)(void *arg, void (*found)(void *ctx, const char *ssid, int rssi, bool secured), void *ctx);
    const char *version, *chip;
    void (*name)(void *arg, char *out, int cap);
    void *arg;
} improv_io;
void improv_input(improv_parser *p, const improv_io *io, uint8_t byte);
