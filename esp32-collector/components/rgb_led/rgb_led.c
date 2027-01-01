/**
 * @file rgb_led.c
 * @brief RGB LED 状态指示驱动实现 (WS2812 on GPIO8)
 *
 * R4.1：不再拥有独立任务。rgb_led_tick(now_ms) 由 periph_worker 的管家
 * 节拍调用，按绝对时间计算呼吸/闪烁步进（不按唤醒次数计数），因此 PWM 命令
 * 打断或队列提前唤醒不会使动画节拍漂移/加速。状态由原子变量跨任务访问。
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "rgb_led.h"

static const char *TAG = "rgb_led";

// WS2812 timing (in nanoseconds, converted to RMT ticks at 10MHz)
#define WS2812_T0H_NS   350   // 0 code high time
#define WS2812_T0L_NS   800   // 0 code low time
#define WS2812_T1H_NS   700   // 1 code high time
#define WS2812_T1L_NS   600   // 1 code low time
#define WS2812_RESET_NS 280000 // reset time

// RMT resolution (100ns per tick)
#define RMT_RESOLUTION_HZ  10000000  // 10MHz = 100ns per tick

// Static variables
static rmt_channel_handle_t s_rmt_chan = NULL;
static rmt_encoder_handle_t s_encoder = NULL;
static atomic_int s_current_state = ATOMIC_VAR_INIT(LED_STATE_BOOTING);
static atomic_bool s_anim_enabled = ATOMIC_VAR_INIT(false);
static bool s_initialized = false;
static int s_gpio_pin = 8;  // Default: ESP32-S3 built-in RGB LED

// 动画状态（仅由管家 tick 在 worker 上下文推进）
static bool s_mode_valid = false;
static led_state_t s_mode_state = LED_STATE_BOOTING;
static uint32_t s_mode_start_ms = 0;
static uint32_t s_last_step = 0;
static bool s_step_rendered = false;

// LED state colors (GRB format for WS2812)
static const led_color_t s_state_colors[LED_STATE_MAX] = {
    [LED_STATE_BOOTING]         = {255, 255, 255},  // White
    [LED_STATE_WIFI_NO_CREDS]   = {255, 255, 0},    // Yellow
    [LED_STATE_WIFI_CONNECTING]  = {0, 0, 255},      // Blue
    [LED_STATE_WIFI_FAILED]      = {0, 255, 0},      // Red
    [LED_STATE_MQTT_CONNECTING]  = {255, 0, 255},    // Cyan
    [LED_STATE_MQTT_FAILED]      = {0, 255, 0},      // Red
    [LED_STATE_SERVER_OFFLINE]   = {165, 255, 0},    // Orange
    [LED_STATE_RUNNING]          = {255, 0, 0},      // Green
    [LED_STATE_OTA]              = {0, 255, 255},    // Purple
    [LED_STATE_COLLECT_ERROR]    = {255, 255, 0},    // Yellow
    [LED_STATE_FACTORY_RESET]    = {0, 255, 0},      // Red
    [LED_STATE_WAITING_CONFIG]   = {0, 255, 255},    // Cyan
    [LED_STATE_SYNCING]          = {255, 255, 0},    // Yellow
    [LED_STATE_CONFIG_LAG]       = {165, 255, 0},    // Orange
};

// LED state modes
typedef enum {
    MODE_OFF = 0,
    MODE_SOLID,         // 常亮
    MODE_SLOW_BLINK,    // 慢闪 (1s on, 1s off)
    MODE_FAST_BLINK,    // 快闪 (200ms on, 200ms off)
    MODE_DOUBLE_BLINK,  // 双闪 (200ms on, 100ms off, 200ms on, 500ms off)
    MODE_TRIPLE_BLINK,  // 三闪 (200ms on, 100ms off, 200ms on, 100ms off, 200ms on, 500ms off)
    MODE_BREATHING,     // 呼吸
} led_mode_t;

// 状态分组:
//   系统状态: BOOTING, FACTORY_RESET, OTA — 始终接受
//   连接状态: WIFI_*, MQTT_* — 始终接受 (流程推进)
//   运行状态: RUNNING, COLLECT_ERROR, SERVER_OFFLINE — 始终接受
// 不做优先级阻断 — 全部由调用方控制流程顺序

static const led_mode_t s_state_modes[LED_STATE_MAX] = {
    [LED_STATE_BOOTING]         = MODE_BREATHING,
    [LED_STATE_WIFI_NO_CREDS]   = MODE_FAST_BLINK,
    [LED_STATE_WIFI_CONNECTING]  = MODE_SLOW_BLINK,
    [LED_STATE_WIFI_FAILED]      = MODE_DOUBLE_BLINK,
    [LED_STATE_MQTT_CONNECTING]  = MODE_SLOW_BLINK,
    [LED_STATE_MQTT_FAILED]      = MODE_TRIPLE_BLINK,
    [LED_STATE_SERVER_OFFLINE]   = MODE_SLOW_BLINK,
    [LED_STATE_RUNNING]          = MODE_BREATHING,
    [LED_STATE_OTA]              = MODE_BREATHING,
    [LED_STATE_COLLECT_ERROR]    = MODE_FAST_BLINK,
    [LED_STATE_FACTORY_RESET]    = MODE_FAST_BLINK,
    [LED_STATE_WAITING_CONFIG]   = MODE_SLOW_BLINK,
    [LED_STATE_SYNCING]          = MODE_FAST_BLINK,
    [LED_STATE_CONFIG_LAG]       = MODE_SLOW_BLINK,
};

/**
 * @brief Set LED color using RMT
 */
static void set_led_color_rmt(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_rmt_chan || !s_encoder) return;

    // WS2812 expects GRB order
    uint8_t grb[3] = {g, r, b};

    // Transmit using bytes encoder
    rmt_transmit_config_t tx_config = {
        .loop_count = 0,
    };
    esp_err_t err = rmt_transmit(s_rmt_chan, s_encoder, grb, sizeof(grb), &tx_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT transmit failed: %s", esp_err_to_name(err));
    }

    // Wait for transmission to complete
    rmt_tx_wait_all_done(s_rmt_chan, 100);
}

/**
 * @brief Set LED color using simple GPIO (fallback)
 */
static void set_led_color_gpio(uint8_t r, uint8_t g, uint8_t b)
{
    // For WS2812, we need precise timing
    // Use RMT if available, otherwise skip
    if (s_rmt_chan) {
        set_led_color_rmt(r, g, b);
    }
}

esp_err_t rgb_led_init(int gpio_pin)
{
    if (gpio_pin >= 0) {
        s_gpio_pin = gpio_pin;
    }

    ESP_LOGI(TAG, "Initializing RGB LED on GPIO%d", s_gpio_pin);

    // Create RMT TX channel
    rmt_tx_channel_config_t tx_chan_config = {
        .gpio_num = s_gpio_pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 4,
    };
    esp_err_t err = rmt_new_tx_channel(&tx_chan_config, &s_rmt_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create RMT TX channel: %s", esp_err_to_name(err));
        return err;
    }

    // Create bytes encoder
    rmt_bytes_encoder_config_t enc_config = {
        .bit0 = {
            .level0 = 1,
            .duration0 = 4,   // 350ns / 100ns
            .level1 = 0,
            .duration1 = 8,   // 800ns / 100ns
        },
        .bit1 = {
            .level0 = 1,
            .duration0 = 8,   // 700ns / 100ns
            .level1 = 0,
            .duration1 = 4,   // 600ns / 100ns
        },
        .flags.msb_first = 1,
    };
    err = rmt_new_bytes_encoder(&enc_config, &s_encoder);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create bytes encoder: %s", esp_err_to_name(err));
        return err;
    }

    // Enable the channel
    err = rmt_enable(s_rmt_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable RMT channel: %s", esp_err_to_name(err));
        return err;
    }

    s_mode_valid = false;
    s_step_rendered = false;
    s_initialized = true;
    ESP_LOGI(TAG, "RGB LED initialized on GPIO%d", s_gpio_pin);
    return ESP_OK;
}

void rgb_led_set_state(led_state_t state)
{
    if ((int)state < 0 || state >= LED_STATE_MAX) {
        ESP_LOGE(TAG, "Invalid LED state: %d", state);
        return;
    }

    led_state_t prev = (led_state_t)atomic_exchange_explicit(
        &s_current_state, (int)state, memory_order_acq_rel);
    if (prev == state) {
        return;  // 相同状态，不重复日志
    }

    ESP_LOGI(TAG, "LED state: %d -> %d", (int)prev, (int)state);
}

void rgb_led_set_state_force(led_state_t state)
{
    // 与 set_state 相同 (优先级已移除)
    rgb_led_set_state(state);
}

led_state_t rgb_led_get_state(void)
{
    return (led_state_t)atomic_load_explicit(&s_current_state, memory_order_acquire);
}

void rgb_led_set_color(uint8_t r, uint8_t g, uint8_t b)
{
    set_led_color_gpio(r, g, b);
}

void rgb_led_off(void)
{
    set_led_color_gpio(0, 0, 0);
}

/**
 * @brief 呼吸亮度序列（绝对 step 索引；每 20 ms 一步，与旧任务逐次迭代一致）。
 * step 0..49: 5..250；step>=49: 250->245..5->10..245, 98 步周期。
 */
static uint8_t breath_brightness(uint32_t step)
{
    if (step < 50u) {
        return (uint8_t)(5u * (step + 1u));
    }
    const uint32_t phase = (step - 49u) % 98u;
    if (phase == 0u) return 250u;
    if (phase <= 49u) return (uint8_t)(250u - 5u * phase);
    return (uint8_t)(5u * (phase - 48u));
}

void rgb_led_tick(uint32_t now_ms)
{
    if (!s_initialized) return;
    if (!atomic_load_explicit(&s_anim_enabled, memory_order_acquire)) return;

    led_state_t state = (led_state_t)atomic_load_explicit(&s_current_state,
                                                          memory_order_acquire);
    if ((int)state < 0 || state >= LED_STATE_MAX) state = LED_STATE_BOOTING;

    if (!s_mode_valid || state != s_mode_state) {
        /* 进入新状态：动画相位从当前绝对时间重新起算（模式切换立即生效）。 */
        s_mode_valid = true;
        s_mode_state = state;
        s_mode_start_ms = now_ms;
        s_step_rendered = false;
    }

    const uint32_t elapsed_ms = now_ms - s_mode_start_ms;
    const led_mode_t mode = s_state_modes[state];
    const led_color_t color = s_state_colors[state];
    uint32_t step;

    switch (mode) {
    case MODE_BREATHING: {
        step = elapsed_ms / 20u;
        if (s_step_rendered && step == s_last_step) return;
        const uint8_t brightness = breath_brightness(step);
        rgb_led_set_color((uint8_t)(((uint32_t)color.r * brightness) / 255u),
                          (uint8_t)(((uint32_t)color.g * brightness) / 255u),
                          (uint8_t)(((uint32_t)color.b * brightness) / 255u));
        break;
    }
    case MODE_OFF:
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        rgb_led_off();
        break;
    case MODE_SOLID:
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        rgb_led_set_color(color.r, color.g, color.b);
        break;
    case MODE_SLOW_BLINK:
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        if (step % 20u < 10u) {
            rgb_led_set_color(color.r, color.g, color.b);
        } else {
            rgb_led_off();
        }
        break;
    case MODE_FAST_BLINK:
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        if (step % 4u < 2u) {
            rgb_led_set_color(color.r, color.g, color.b);
        } else {
            rgb_led_off();
        }
        break;
    case MODE_DOUBLE_BLINK: {
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        const uint32_t phase = step % 12u;
        if (phase < 2u || (phase >= 3u && phase < 5u)) {
            rgb_led_set_color(color.r, color.g, color.b);
        } else {
            rgb_led_off();
        }
        break;
    }
    case MODE_TRIPLE_BLINK: {
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        const uint32_t phase = step % 16u;
        if (phase < 2u || (phase >= 3u && phase < 5u) ||
            (phase >= 6u && phase < 8u)) {
            rgb_led_set_color(color.r, color.g, color.b);
        } else {
            rgb_led_off();
        }
        break;
    }
    default:
        step = elapsed_ms / 100u;
        if (s_step_rendered && step == s_last_step) return;
        rgb_led_off();
        break;
    }

    s_last_step = step;
    s_step_rendered = true;
}

esp_err_t rgb_led_start(void)
{
    if (!s_initialized) {
        ESP_LOGE(TAG, "RGB LED not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_load_explicit(&s_anim_enabled, memory_order_acquire)) {
        ESP_LOGW(TAG, "LED animation already running");
        return ESP_ERR_INVALID_STATE;
    }
    /* 下一次 tick 重新开始当前状态的动画相位；不创建任务。 */
    s_mode_valid = false;
    s_step_rendered = false;
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&s_anim_enabled, &expected, true,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire)) {
        ESP_LOGW(TAG, "LED animation already running");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "LED state machine started");
    return ESP_OK;
}

void rgb_led_stop(void)
{
    const bool was_running = atomic_exchange_explicit(&s_anim_enabled, false,
                                                      memory_order_acq_rel);
    if (was_running) {
        s_mode_valid = false;
        s_step_rendered = false;
        rgb_led_off();
        ESP_LOGI(TAG, "LED animation stopped");
    }
}
