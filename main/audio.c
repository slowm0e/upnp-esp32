// I2S to the PCM5102A: 32-bit slots, no master clock (the DAC makes its own from BCK).
#include "board.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "esp_log.h"

#define DESCRIPTORS 8
#define FRAMES 480          // 8 bytes each, a DMA buffer may be 4092 bytes at most
#define MUTE_AFTER 48000    // about a second of silence

static i2s_chan_handle_t tx;
static bool running;
#if CONFIG_SPEAKER_PIN_MUTE >= 0
static int quiet = MUTE_AFTER;
#endif

static void mute_pin(bool mute) {
#if CONFIG_SPEAKER_PIN_MUTE >= 0
    gpio_set_level(CONFIG_SPEAKER_PIN_MUTE, !mute);
#else
    (void)mute;
#endif
}

static bool set_rate(int hz) {
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG((uint32_t)hz);
    esp_err_t e;
    if (running) i2s_channel_disable(tx);
    e = i2s_channel_reconfig_std_clock(tx, &clk);
    esp_err_t e2 = i2s_channel_enable(tx);
    running = e2 == ESP_OK;
    return e == ESP_OK && running;
}

static void write_frames(const int32_t *lr, int frames) {
#if CONFIG_SPEAKER_PIN_MUTE >= 0
    bool sound = false;
    for (int i = 0; i < 2 * frames && !sound; i++) sound = lr[i] != 0;
    if (sound) {
        if (quiet >= MUTE_AFTER) mute_pin(false);   // the sound itself is still ~80 ms away
        quiet = 0;
    } else if (quiet < MUTE_AFTER && (quiet += frames) >= MUTE_AFTER) mute_pin(true);
#endif
    size_t done;
    if (!running || i2s_channel_write(tx, lr, (size_t)frames * 8, &done, portMAX_DELAY) != ESP_OK)
        port_sleep_ms(frames / 48 + 1);             // never spin, whatever is wrong
}

const audio_ops *audio_init(void) {
#if CONFIG_SPEAKER_PIN_MUTE >= 0
    gpio_config_t g = {.pin_bit_mask = 1ULL << CONFIG_SPEAKER_PIN_MUTE, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&g);
#endif
    mute_pin(true);
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = DESCRIPTORS;
    chan.dma_frame_num = FRAMES;
    chan.auto_clear = true;                         // silence, not the last sound over and over
    ESP_ERROR_CHECK(i2s_new_channel(&chan, &tx, NULL));
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = CONFIG_SPEAKER_PIN_BCK, .ws = CONFIG_SPEAKER_PIN_LRCK,
                     .dout = CONFIG_SPEAKER_PIN_DATA, .din = I2S_GPIO_UNUSED},
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std));
    static const audio_ops ops = {set_rate, write_frames, DESCRIPTORS * FRAMES};
    return &ops;
}
