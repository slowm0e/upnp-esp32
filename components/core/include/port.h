// The few things the core needs from the machine it runs on. The ESP32 implements them in
// main/port_esp.c, the tests in test/host/harness.c. Sockets and threads are plain POSIX on both.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

uint64_t port_ms(void);                 // monotonic
uint64_t port_us(void);
void port_sleep_ms(int ms);
uint32_t port_random(void);
void *port_big_alloc(size_t n);         // PSRAM on the board
void *port_fast_alloc(size_t n);        // internal RAM on the board, zeroed
bool port_thread(const char *name, void *(*fn)(void *), void *arg, int stack, int prio, int core);
bool port_local_ip(char out[16]);       // false while offline
void port_log(char level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define LOGI(...) port_log('I', __VA_ARGS__)
#define LOGW(...) port_log('W', __VA_ARGS__)

typedef struct {
    // Both are called from the audio thread only. write() blocks until there is room, which is what
    // sets the pace. Samples are interleaved left/right, 32-bit.
    bool (*set_rate)(int hz);
    void (*write)(const int32_t *lr, int frames);
    int buffered_frames;                // how much audio sits between write() and the output
} audio_ops;
