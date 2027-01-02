// Wi-Fi setup from the flasher page. The board has two USB sockets, one behind a serial chip and one
// straight into the ESP32, and this listens on both, so it does not matter which one is used.
#include "board.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "improv.h"
#include <stdio.h>
#include <string.h>

static app *A;

static void uart_out(void *arg, const uint8_t *d, int n) { (void)arg; uart_write_bytes(UART_NUM_0, d, (size_t)n); }
static void usb_out(void *arg, const uint8_t *d, int n) { (void)arg; usb_serial_jtag_write_bytes(d, (size_t)n, pdMS_TO_TICKS(200)); }

static bool do_connect(void *arg, const char *ssid, const char *password) { (void)arg; return wifi_try(ssid, password); }
static bool my_url(void *arg, char *out, int cap) {
    (void)arg;
    char ip[16];
    if (!port_local_ip(ip)) return false;
    snprintf(out, (size_t)cap, "http://%s/", ip);
    return true;
}
static void do_scan(void *arg, void (*found)(void *, const char *, int, bool), void *ctx) { (void)arg; wifi_scan(found, ctx); }
static void my_name(void *arg, char *out, int cap) {
    (void)arg;
    app_config c;
    app_get_config(A, &c);
    copy_str(out, (size_t)cap, c.name);
}

static improv_io io(void (*write)(void *, const uint8_t *, int)) {
    return (improv_io){write, do_connect, my_url, do_scan, A->version, "ESP32-S3", my_name, NULL};
}

static void *uart_main(void *arg) {
    (void)arg;
    improv_parser p = {0};
    improv_io i = io(uart_out);
    uint8_t c;
    for (;;) if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) == 1) improv_input(&p, &i, c);
    return NULL;
}

static void *usb_main(void *arg) {
    (void)arg;
    improv_parser p = {0};
    improv_io i = io(usb_out);
    uint8_t c;
    for (;;) if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) == 1) improv_input(&p, &i, c);
    return NULL;
}

void setup_serial_start(app *a) {
    A = a;
    if (uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0) == ESP_OK) {
        uart_vfs_dev_use_driver(UART_NUM_0);        // log lines and packets then take turns
        port_thread("setup uart", uart_main, NULL, 6 * 1024, 4, 0);
    }
    usb_serial_jtag_driver_config_t c = {.tx_buffer_size = 1024, .rx_buffer_size = 1024};
    if (usb_serial_jtag_driver_install(&c) == ESP_OK) port_thread("setup usb", usb_main, NULL, 6 * 1024, 4, 0);
}
