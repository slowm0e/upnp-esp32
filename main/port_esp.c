#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pthread.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>

uint64_t port_us(void) { return (uint64_t)esp_timer_get_time(); }
uint64_t port_ms(void) { return (uint64_t)esp_timer_get_time() / 1000; }
void port_sleep_ms(int ms) { vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1); }
uint32_t port_random(void) { return esp_random(); }
void *port_big_alloc(size_t n) {
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
void *port_fast_alloc(size_t n) { return heap_caps_calloc(1, n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

bool port_thread(const char *name, void *(*fn)(void *), void *arg, int stack, int prio, int core) {
    esp_pthread_cfg_t c = esp_pthread_get_default_config();
    c.thread_name = name;
    c.stack_size = (size_t)stack;
    c.prio = (size_t)prio;
    c.pin_to_core = core;
    esp_pthread_set_cfg(&c);
    pthread_t t;
    bool ok = !pthread_create(&t, NULL, fn, arg);
    if (ok) pthread_detach(t);
    else ESP_LOGE("speaker", "no memory for the %s thread", name);
    return ok;
}

void port_log(char level, const char *fmt, ...) {
    char line[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    if (level == 'W') ESP_LOGW("speaker", "%s", line);
    else ESP_LOGI("speaker", "%s", line);
}
