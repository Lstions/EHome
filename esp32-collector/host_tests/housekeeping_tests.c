/**
 * @file housekeeping_tests.c
 * @brief R4.1 管家 tick 宿主测试：rgb_led 绝对时间动画、factory_reset 非阻塞按键状态机。
 *
 * 覆盖：
 *  - LED 各模式相位/颜色、额外/不规则 tick（模拟 PWM 命令唤醒）不加速不漂移；
 *  - 呼吸亮度 20 ms 步进、闪烁 100 ms 步进、14 种状态颜色；
 *  - 按键 10 s 窗口内 100 ms 采样、窗口外 500 ms 采样、长按 5 s 触发；
 *  - 窗口关闭中途放弃累计、窗口外低电平仅首次告警；
 *  - tick 错误路径（未初始化/未启动/停止后/已触发/时间回绕）。
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "rgb_led.h"
#include "factory_reset.h"
#include "factory_reset_namespaces.h"

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); \
        s_failures++; \
        return; \
    } \
} while (0)

static int s_failures;

/* === 可控时钟（stubs/esp_timer.h 的 esp_timer_get_time 读取它） === */
int64_t g_test_time_us;

static void set_fake_ms(uint32_t ms)
{
    g_test_time_us = (int64_t)ms * 1000;
}

/* === 日志捕获 === */
static unsigned s_log_window_closed;
static unsigned s_log_late_low;
static unsigned s_log_triggered;
static unsigned s_log_feedback;
static unsigned s_feedback_held[16];
static unsigned s_feedback_count;

void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    char buf[256];
    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    if (strstr(buf, "BOOT window closed") != NULL) s_log_window_closed++;
    if (strstr(buf, "is LOW after the boot window") != NULL) s_log_late_low++;
    if (strstr(buf, "FACTORY RESET triggered") != NULL) s_log_triggered++;
    if (strstr(buf, "Factory reset in ") != NULL) {
        s_log_feedback++;
        unsigned held = 0, total = 0;
        if (sscanf(buf, "Factory reset in %u/%u ms", &held, &total) == 2 &&
            s_feedback_count < sizeof(s_feedback_held) / sizeof(s_feedback_held[0])) {
            s_feedback_held[s_feedback_count++] = held;
        }
    }
}

const char *esp_err_to_name(int err)
{
    (void)err;
    return "ESP_ERR";
}

/* === NVS 桩 === */
#define MAX_ERASED 16
static char s_erased_names[MAX_ERASED][32];
static unsigned s_erased_count;
static unsigned s_nvs_open_calls;
static const char *s_current_ns;

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle)
{
    (void)mode;
    s_nvs_open_calls++;
    s_current_ns = name;
    *handle = (nvs_handle_t)s_nvs_open_calls;
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t handle)
{
    (void)handle;
    if (s_erased_count < MAX_ERASED) {
        snprintf(s_erased_names[s_erased_count], sizeof(s_erased_names[0]),
                 "%s", s_current_ns ? s_current_ns : "");
        s_erased_count++;
    }
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) { (void)handle; return ESP_OK; }
void nvs_close(nvs_handle_t handle) { (void)handle; }

/* === GPIO / 系统桩 === */
static int s_gpio_level = 1;
static unsigned s_gpio_config_calls;
static uint64_t s_gpio_config_mask;
static unsigned s_gpio_read_calls;
static unsigned s_restart_calls;

esp_err_t gpio_config(const gpio_config_t *config)
{
    s_gpio_config_calls++;
    s_gpio_config_mask = config->pin_bit_mask;
    return ESP_OK;
}

int gpio_get_level(int pin)
{
    (void)pin;
    s_gpio_read_calls++;
    return s_gpio_level;
}

void esp_restart(void)
{
    s_restart_calls++;
}

/* === RMT TX 桩（捕获 WS2812 GRB 输出） === */
static int s_rmt_channel_token;
static int s_rmt_encoder_token;
static uint8_t s_rmt_last[3];
static unsigned s_rmt_tx_count;
static unsigned s_rmt_wait_count;

esp_err_t rmt_new_tx_channel(const rmt_tx_channel_config_t *config,
                             rmt_channel_handle_t *ret_chan)
{
    (void)config;
    *ret_chan = (rmt_channel_handle_t)&s_rmt_channel_token;
    return ESP_OK;
}

esp_err_t rmt_new_bytes_encoder(const rmt_bytes_encoder_config_t *config,
                                rmt_encoder_handle_t *ret_encoder)
{
    (void)config;
    *ret_encoder = (rmt_encoder_handle_t)&s_rmt_encoder_token;
    return ESP_OK;
}

esp_err_t rmt_enable(rmt_channel_handle_t chan) { (void)chan; return ESP_OK; }

esp_err_t rmt_transmit(rmt_channel_handle_t chan, rmt_encoder_handle_t encoder,
                       const void *payload, size_t payload_bytes,
                       const rmt_transmit_config_t *config)
{
    (void)chan;
    (void)encoder;
    (void)config;
    if (payload != NULL && payload_bytes == sizeof(s_rmt_last)) {
        memcpy(s_rmt_last, payload, sizeof(s_rmt_last));
    }
    s_rmt_tx_count++;
    return ESP_OK;
}

esp_err_t rmt_tx_wait_all_done(rmt_channel_handle_t chan, int timeout_ms)
{
    (void)chan;
    (void)timeout_ms;
    s_rmt_wait_count++;
    return ESP_OK;
}

/* === 通用重置/断言辅助 === */
static void reset_rmt_trace(void)
{
    s_rmt_tx_count = 0;
    s_rmt_wait_count = 0;
}

static void reset_factory_trace(void)
{
    s_gpio_level = 1;
    s_gpio_config_calls = 0;
    s_gpio_config_mask = 0;
    s_gpio_read_calls = 0;
    s_restart_calls = 0;
    s_erased_count = 0;
    s_nvs_open_calls = 0;
    memset(s_erased_names, 0, sizeof(s_erased_names));
    s_log_window_closed = 0;
    s_log_late_low = 0;
    s_log_triggered = 0;
    s_log_feedback = 0;
    s_feedback_count = 0;
    memset(s_feedback_held, 0, sizeof(s_feedback_held));
}

static void expect_grb(uint8_t g, uint8_t r, uint8_t b, const char *what)
{
    if (!(s_rmt_last[0] == g && s_rmt_last[1] == r && s_rmt_last[2] == b)) {
        fprintf(stderr, "FAIL %s: got GRB=(%u,%u,%u) want (%u,%u,%u)\n",
                what, (unsigned)s_rmt_last[0], (unsigned)s_rmt_last[1],
                (unsigned)s_rmt_last[2], (unsigned)g, (unsigned)r, (unsigned)b);
        s_failures++;
    }
}

static void expect_off(const char *what)
{
    expect_grb(0, 0, 0, what);
}

/* 状态颜色（GRB 顺序，与 rgb_led.c 的 s_state_colors 对应） */
typedef struct { led_state_t state; uint8_t g, r, b; bool breathing; } state_expect_t;
static const state_expect_t s_colors[LED_STATE_MAX] = {
    [LED_STATE_BOOTING]        = {LED_STATE_BOOTING,        255, 255, 255, true},
    [LED_STATE_WIFI_NO_CREDS]  = {LED_STATE_WIFI_NO_CREDS,  255, 255, 0,   false},
    [LED_STATE_WIFI_CONNECTING] = {LED_STATE_WIFI_CONNECTING, 0, 0, 255,  false},
    [LED_STATE_WIFI_FAILED]    = {LED_STATE_WIFI_FAILED,    0, 255, 0,     false},
    [LED_STATE_MQTT_CONNECTING] = {LED_STATE_MQTT_CONNECTING, 255, 0, 255, false},
    [LED_STATE_MQTT_FAILED]    = {LED_STATE_MQTT_FAILED,    0, 255, 0,     false},
    [LED_STATE_SERVER_OFFLINE] = {LED_STATE_SERVER_OFFLINE, 165, 255, 0,   false},
    [LED_STATE_RUNNING]        = {LED_STATE_RUNNING,        255, 0, 0,     true},
    [LED_STATE_OTA]            = {LED_STATE_OTA,            0, 255, 255,   true},
    [LED_STATE_COLLECT_ERROR]  = {LED_STATE_COLLECT_ERROR,  255, 255, 0,   false},
    [LED_STATE_FACTORY_RESET]  = {LED_STATE_FACTORY_RESET,  0, 255, 0,     false},
    [LED_STATE_WAITING_CONFIG] = {LED_STATE_WAITING_CONFIG, 0, 255, 255,   false},
    [LED_STATE_SYNCING]        = {LED_STATE_SYNCING,        255, 255, 0,   false},
    [LED_STATE_CONFIG_LAG]     = {LED_STATE_CONFIG_LAG,     165, 255, 0,   false},
};

/* 重新起一段动画并从 now_ms 渲染 phase0 */
static void led_begin(led_state_t state, uint32_t now_ms)
{
    (void)rgb_led_stop();
    rgb_led_set_state(state);
    (void)rgb_led_start();
    reset_rmt_trace();
    rgb_led_tick(now_ms);
}

/* === LED tick 错误路径 === */
static void test_rgb_tick_error_paths(void)
{
    reset_rmt_trace();
    rgb_led_tick(0);
    CHECK(s_rmt_tx_count == 0, "tick before init must not transmit");

    CHECK(rgb_led_start() == ESP_ERR_INVALID_STATE, "start before init must fail");
    rgb_led_stop();
    CHECK(s_rmt_tx_count == 0, "stop before init must not transmit");

    CHECK(rgb_led_init(48) == ESP_OK, "init failed");
    CHECK(rgb_led_get_state() == LED_STATE_BOOTING, "default state must be BOOTING");
    CHECK(rgb_led_start() == ESP_OK, "first start must succeed");
    CHECK(rgb_led_start() == ESP_ERR_INVALID_STATE, "second start must be rejected");

    rgb_led_set_state(LED_STATE_RUNNING);
    rgb_led_set_state((led_state_t)LED_STATE_MAX);
    CHECK(rgb_led_get_state() == LED_STATE_RUNNING, "invalid state must be ignored");

    reset_rmt_trace();
    rgb_led_stop();
    CHECK(s_rmt_tx_count == 1, "stop must turn LED off once");
    expect_off("stop off");
    reset_rmt_trace();
    rgb_led_tick(1234);
    CHECK(s_rmt_tx_count == 0, "tick after stop must be no-op");
}

/* === 14 种状态颜色与各闪烁模式时序 === */
static void test_rgb_state_colors_and_modes(void)
{
    for (int s = 0; s < LED_STATE_MAX; s++) {
        const state_expect_t *e = &s_colors[s];
        led_begin(e->state, 0);
        if (e->breathing) {
            /* phase0 = 第 0 步，亮度 5/255 缩放 */
            expect_grb((uint8_t)((uint32_t)e->g * 5u / 255u),
                       (uint8_t)((uint32_t)e->r * 5u / 255u),
                       (uint8_t)((uint32_t)e->b * 5u / 255u),
                       "state phase0 breathing");
            /* 步进 20 ms：step1 亮度 10 */
            reset_rmt_trace();
            rgb_led_tick(20);
            expect_grb((uint8_t)((uint32_t)e->g * 10u / 255u),
                       (uint8_t)((uint32_t)e->r * 10u / 255u),
                       (uint8_t)((uint32_t)e->b * 10u / 255u),
                       "state breathing step1");
            CHECK(s_rmt_tx_count == 1, "breathing step should transmit once");
        } else {
            expect_grb(e->g, e->r, e->b, "state phase0 blink");
        }
    }

    /* SLOW_BLINK：1s on / 1s off（100 ms 步进） */
    {
        const state_expect_t *e = &s_colors[LED_STATE_WIFI_CONNECTING];
        led_begin(e->state, 0);
        reset_rmt_trace();
        rgb_led_tick(999);
        expect_grb(e->g, e->r, e->b, "slow blink t999 on");
        rgb_led_tick(1000);
        expect_off("slow blink t1000 off");
        rgb_led_tick(1999);
        expect_off("slow blink t1999 off");
        rgb_led_tick(2000);
        expect_grb(e->g, e->r, e->b, "slow blink t2000 on");
    }
    /* FAST_BLINK：200 ms on / 200 ms off */
    {
        const state_expect_t *e = &s_colors[LED_STATE_WIFI_NO_CREDS];
        led_begin(e->state, 0);
        reset_rmt_trace();
        rgb_led_tick(199);
        expect_grb(e->g, e->r, e->b, "fast blink t199 on");
        rgb_led_tick(200);
        expect_off("fast blink t200 off");
        rgb_led_tick(399);
        expect_off("fast blink t399 off");
        rgb_led_tick(400);
        expect_grb(e->g, e->r, e->b, "fast blink t400 on");
    }
    /* DOUBLE_BLINK：phase = tick%12: on 0-1, off2, on3-4, off5-11 */
    {
        const state_expect_t *e = &s_colors[LED_STATE_WIFI_FAILED];
        led_begin(e->state, 0);
        reset_rmt_trace();
        rgb_led_tick(200);
        expect_off("double blink t200 off");
        rgb_led_tick(300);
        expect_grb(e->g, e->r, e->b, "double blink t300 on");
        rgb_led_tick(500);
        expect_off("double blink t500 off");
        rgb_led_tick(1199);
        expect_off("double blink t1199 off");
        rgb_led_tick(1200);
        expect_grb(e->g, e->r, e->b, "double blink t1200 on");
    }
    /* TRIPLE_BLINK：phase = tick%16: on 0-1,off2,on3-4,off5,on6-7,off8-15 */
    {
        const state_expect_t *e = &s_colors[LED_STATE_MQTT_FAILED];
        led_begin(e->state, 0);
        reset_rmt_trace();
        rgb_led_tick(200);
        expect_off("triple blink t200 off");
        rgb_led_tick(300);
        expect_grb(e->g, e->r, e->b, "triple blink t300 on");
        rgb_led_tick(500);
        expect_off("triple blink t500 off");
        rgb_led_tick(600);
        expect_grb(e->g, e->r, e->b, "triple blink t600 on");
        rgb_led_tick(800);
        expect_off("triple blink t800 off");
        rgb_led_tick(1599);
        expect_off("triple blink t1599 off");
        rgb_led_tick(1600);
        expect_grb(e->g, e->r, e->b, "triple blink t1600 on");
    }
    /* 呼吸模式亮度序列（RUNNING 绿色）：20 ms/步，250 峰值，98 步周期 */
    {
        const state_expect_t *e = &s_colors[LED_STATE_RUNNING];
        led_begin(e->state, 0);
        reset_rmt_trace();
        rgb_led_tick(20);
        expect_grb(10, 0, 0, "breathing step1=10");
        CHECK(s_rmt_tx_count == 1, "breathing step1 tx");
        rgb_led_tick(40);
        expect_grb(15, 0, 0, "breathing step2=15");
        reset_rmt_trace();
        rgb_led_tick(40);   /* 同一时刻重复调用：不得额外发送/加速 */
        CHECK(s_rmt_tx_count == 0, "duplicate now_ms must not render");
        rgb_led_tick(980);
        expect_grb(250, 0, 0, "breathing peak=250");
        rgb_led_tick(1000);
        expect_grb(245, 0, 0, "breathing falling=245");
        rgb_led_tick(1960);
        expect_grb(5, 0, 0, "breathing trough=5");
        rgb_led_tick(1980);
        expect_grb(10, 0, 0, "breathing rising=10");
    }
}

/* === 命令打断/不规则唤醒不加速，且时间回绕安全 === */
static void test_rgb_interrupt_and_wrap(void)
{
    const state_expect_t *e = &s_colors[LED_STATE_FACTORY_RESET];
    /* 以接近回绕的绝对时间起步 */
    const uint32_t base = 0xFFFFFFF0u;
    led_begin(e->state, base);
    expect_grb(e->g, e->r, e->b, "wrap phase0 on");
    reset_rmt_trace();

    /* 模拟 PWM 命令唤醒：在 20 ms 管家拍之间插入大量非 100 ms 网格 tick */
    const uint32_t extra[] = {10, 25, 50, 75, 99};
    for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
        rgb_led_tick(base + extra[i]);
    }
    expect_grb(e->g, e->r, e->b, "interrupts before 200ms stay on");
    CHECK(s_rmt_tx_count == 0, "extra wakes within same 100ms step must not transmit");

    rgb_led_tick(base + 100);   /* 步进边界：step1 仍为 on，节拍按绝对时间推进 */
    expect_grb(e->g, e->r, e->b, "t100 step1 on");
    CHECK(s_rmt_tx_count == 1, "t100 renders one step");
    const uint32_t extra2[] = {120, 150, 175, 199};
    for (size_t i = 0; i < sizeof(extra2) / sizeof(extra2[0]); i++) {
        rgb_led_tick(base + extra2[i]);
    }
    CHECK(s_rmt_tx_count == 1, "interrupts within step1 must not transmit");
    expect_grb(e->g, e->r, e->b, "t199 still on");
    rgb_led_tick(base + 200);   /* uint32 回绕 */
    expect_off("t200 off across wrap");
    rgb_led_tick(base + 300);
    expect_off("t300 off");
    rgb_led_tick(base + 400);
    expect_grb(e->g, e->r, e->b, "t400 on across wrap");

    /* 状态切换：立即按新状态 phase0 重新起算 */
    rgb_led_set_state(LED_STATE_WIFI_CONNECTING);
    rgb_led_tick(base + 405);
    const state_expect_t *slow = &s_colors[LED_STATE_WIFI_CONNECTING];
    expect_grb(slow->g, slow->r, slow->b, "state switch phase0");
}

/* === factory_reset：tick 错误路径（未初始化） === */
static void test_factory_tick_before_init(void)
{
    reset_factory_trace();
    factory_reset_tick(0);
    factory_reset_tick(0xFFFFFFFFu);
    CHECK(s_gpio_read_calls == 0, "tick before init must not sample GPIO");
    CHECK(s_erased_count == 0 && s_restart_calls == 0, "tick before init must not reset");
    CHECK(!factory_reset_in_progress(), "must not be in progress before init");
}

/* === factory_reset：窗口内 100 ms 采样、长按 5 s 触发 === */
static void test_factory_hold_triggers(void)
{
    reset_factory_trace();
    set_fake_ms(5000u);
    factory_reset_init();
    CHECK(s_gpio_config_calls == 1, "init must configure GPIO once");
    CHECK(s_gpio_config_mask == (1ULL << 0), "S3 BOOT button must be GPIO0");

    /* 准备 LED 动画运行且当前状态不是 FACTORY_RESET，验证触发首帧渲染。 */
    (void)rgb_led_stop();
    rgb_led_set_state(LED_STATE_RUNNING);
    CHECK(rgb_led_start() == ESP_OK, "rgb start for LED first-frame test");
    rgb_led_tick(4999u);
    reset_rmt_trace();

    s_gpio_level = 0;
    uint32_t t = 5000u;
    factory_reset_tick(t);          /* 第一次采样：开始累计，held=0 */
    for (int i = 1; i < 50; i++) {
        t += 100u;
        factory_reset_tick(t);
        if (i == 11) {
            CHECK(s_log_feedback == 0, "must not log feedback at 1100 ms");
        }
        if (i == 15) {
            CHECK(s_log_feedback == 1, "feedback starts at 1500 ms");
            CHECK(s_feedback_count == 1 && s_feedback_held[0] == 1500u,
                  "first feedback held_ms must be 1500");
        }
    }
    CHECK(s_erased_count == 0 && s_restart_calls == 0, "must not trigger before 5 s");
    CHECK(!factory_reset_in_progress(), "in_progress before 5 s");

    t += 100u;                      /* 第 50 个间隔：held=5000 -> 触发 */
    factory_reset_tick(t);
    /* 异步派发：tick 立即返回，不在此上下文擦除/延时/重启。 */
    CHECK(s_erased_count == 0 && s_restart_calls == 0,
          "tick trigger must return before async erase/reboot");
    CHECK(factory_reset_in_progress(), "in_progress must be set");
    CHECK(s_log_triggered == 1, "trigger log once");
    CHECK(s_log_feedback == 8, "feedback count 1500..5000");
    CHECK(s_feedback_count == 8 && s_feedback_held[0] == 1500u &&
          s_feedback_held[7] == 5000u, "feedback cadence aligned to 500 ms grid");
    CHECK(rgb_led_get_state() == LED_STATE_FACTORY_RESET, "LED must show FACTORY_RESET");
    /* 本轮 rgb_led_tick 已执行过：触发时必须立即渲染新状态首帧（红色）。 */
    CHECK(s_rmt_tx_count == 1, "trigger must render LED first frame immediately");
    expect_grb(0, 255, 0, "FACTORY_RESET first frame");

    /* 单飞：已触发后再次 trigger/tick 不得重复擦除、派发或重渲染。 */
    const unsigned tx_before = s_rmt_tx_count;
    const unsigned reads_before = s_gpio_read_calls;
    factory_reset_trigger();
    CHECK(s_erased_count == 0 && s_restart_calls == 0,
          "duplicate trigger while tick dispatch in progress must be ignored");
    factory_reset_tick(t + 100u);
    CHECK(s_erased_count == 0 && s_restart_calls == 0,
          "repeat tick after trigger must not erase/reboot");
    CHECK(s_gpio_read_calls == reads_before, "repeat tick after trigger must be no-op");
    CHECK(s_rmt_tx_count == tx_before, "repeat tick after trigger must not re-render LED");
}

/* === factory_reset：窗口内 100 ms / 窗口外 500 ms 采样 === */
static void test_factory_sampling_cadence(void)
{
    reset_factory_trace();
    set_fake_ms(0);
    factory_reset_init();
    s_gpio_level = 1;

    reset_factory_trace(); /* 保留 init 后的状态，仅统计采样 */
    factory_reset_tick(0);       /* 立即采样 */
    CHECK(s_gpio_read_calls == 1, "first sample must be immediate");
    factory_reset_tick(99);
    CHECK(s_gpio_read_calls == 1, "no sample before 100 ms");
    factory_reset_tick(100);
    CHECK(s_gpio_read_calls == 2, "sample at 100 ms");
    factory_reset_tick(150);
    CHECK(s_gpio_read_calls == 2, "no sample at 150 ms");
    factory_reset_tick(200);
    CHECK(s_gpio_read_calls == 3, "sample at 200 ms");

    /* 跳过窗口边界后，窗口外每 500 ms 采样 */
    reset_factory_trace();
    set_fake_ms(0);
    factory_reset_init();
    s_gpio_level = 1;
    factory_reset_tick(0);
    reset_factory_trace(); /* 清空采样计数，保留窗口/状态 */
    factory_reset_tick(10001);   /* 窗口关闭 + 首次窗口外采样 */
    CHECK(s_gpio_read_calls == 1, "window-close sample");
    CHECK(s_log_window_closed == 1, "window closed log once");
    factory_reset_tick(10500);
    CHECK(s_gpio_read_calls == 1, "no outside sample before 500 ms");
    factory_reset_tick(10501);
    CHECK(s_gpio_read_calls == 2, "outside sample after 500 ms");
}

/* === factory_reset：窗口外低电平仅首次告警 === */
static void test_factory_late_low_warns_once(void)
{
    reset_factory_trace();
    set_fake_ms(0);
    factory_reset_init();
    s_gpio_level = 1;
    factory_reset_tick(0);

    s_gpio_level = 0;
    uint32_t t = 10001u;
    factory_reset_tick(t);
    CHECK(s_log_window_closed == 1, "window close log");
    CHECK(s_log_late_low == 1, "first late-low warning");
    for (int i = 0; i < 20; i++) {
        t += 500u;
        factory_reset_tick(t);
    }
    CHECK(s_log_late_low == 1, "late-low must warn only once");
    CHECK(s_erased_count == 0 && s_restart_calls == 0, "late low must never trigger reset");
    CHECK(!factory_reset_in_progress(), "late low must not set in_progress");
}

/* === factory_reset：窗口关闭时放弃未满 5 s 的累计 === */
static void test_factory_window_close_mid_hold(void)
{
    reset_factory_trace();
    set_fake_ms(0);
    factory_reset_init();
    s_gpio_level = 1;
    factory_reset_tick(0);

    s_gpio_level = 0;
    factory_reset_tick(9500);
    for (uint32_t t = 9600; t <= 9900; t += 100) {
        factory_reset_tick(t);
    }
    CHECK(s_erased_count == 0 && s_restart_calls == 0, "held<5s before window close");

    factory_reset_tick(10000);   /* 窗口关闭：清零累计；窗口外低电平告警 */
    CHECK(s_log_window_closed == 1, "window close logged");
    CHECK(s_log_late_low == 1, "late low warned");
    for (uint32_t t = 10500; t <= 20000; t += 500) {
        factory_reset_tick(t);
    }
    CHECK(s_erased_count == 0 && s_restart_calls == 0,
          "hold spanning window boundary must not trigger");
    CHECK(!factory_reset_in_progress(), "not in progress after boundary hold");
}

/* === factory_reset_trigger：保持阻塞语义（直接擦除+重启） === */
static void test_factory_trigger_path(void)
{
    reset_factory_trace();
    set_fake_ms(0);
    factory_reset_init();
    s_gpio_level = 1;
    factory_reset_trigger();
    CHECK(s_erased_count == FACTORY_RESET_NAMESPACE_COUNT, "trigger must erase whitelist");
    CHECK(s_restart_calls == 1, "trigger must restart");
    CHECK(factory_reset_in_progress(), "trigger must set in_progress");
    CHECK(rgb_led_get_state() == LED_STATE_FACTORY_RESET, "trigger LED state");
    /* 单飞：重复 trigger 不得重复擦除/重启。 */
    factory_reset_trigger();
    CHECK(s_erased_count == FACTORY_RESET_NAMESPACE_COUNT && s_restart_calls == 1,
          "duplicate trigger must not erase/restart twice");
}

/* === factory_reset：now_ms 跨 uint32 回绕仍能触发 === */
static void test_factory_time_wrap(void)
{
    reset_factory_trace();
    const uint32_t start = 0xFFFFFF00u;
    set_fake_ms(start);
    factory_reset_init();
    s_gpio_level = 0;
    uint32_t t = start;
    factory_reset_tick(t);
    for (int i = 1; i <= 50; i++) {
        t += 100u;   /* 跨 0 回绕 */
        factory_reset_tick(t);
    }
    /* 触发路径异步派发：tick 侧只置单飞/渲染并立即返回，擦除在临时任务中。 */
    CHECK(factory_reset_in_progress(), "reset must arm across uint32 wrap");
    CHECK(s_log_triggered == 1, "trigger log across wrap");
    CHECK(s_erased_count == 0 && s_restart_calls == 0,
          "tick must not erase inline across wrap");
}

int main(void)
{
    test_factory_tick_before_init();
    test_rgb_tick_error_paths();
    test_rgb_state_colors_and_modes();
    test_rgb_interrupt_and_wrap();
    test_factory_sampling_cadence();
    test_factory_hold_triggers();
    test_factory_late_low_warns_once();
    test_factory_window_close_mid_hold();
    test_factory_trigger_path();
    test_factory_time_wrap();

    if (s_failures != 0) {
        fprintf(stderr, "housekeeping_tests: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("housekeeping_tests OK\n");
    return 0;
}
