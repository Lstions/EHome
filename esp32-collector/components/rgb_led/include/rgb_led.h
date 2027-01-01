/**
 * @file rgb_led.h
 * @brief RGB LED 状态指示驱动 (WS2812 on GPIO8)
 *
 * 功能：
 * 1. WS2812 驱动 (RMT)
 * 11 种状态模式 (常亮/快闪/慢闪/呼吸等)
 * R4.1：动画由管家节拍（rgb_led_tick）推进，不再拥有独立任务。
 */

#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief LED 状态定义
 */
typedef enum {
    LED_STATE_BOOTING = 0,      // 白色呼吸 - 启动中
    LED_STATE_WIFI_NO_CREDS,    // 黄色快闪 - WiFi未配置
    LED_STATE_WIFI_CONNECTING,  // 蓝色慢闪 - WiFi连接中
    LED_STATE_WIFI_FAILED,      // 红色双闪 - WiFi连接失败
    LED_STATE_MQTT_CONNECTING,  // 青色慢闪 - MQTT连接中
    LED_STATE_MQTT_FAILED,      // 红色三闪 - MQTT连接失败
    LED_STATE_SERVER_OFFLINE,   // 橙色慢闪 - Server未响应
    LED_STATE_RUNNING,          // 绿色常亮 - 正常运行
    LED_STATE_OTA,              // 紫色呼吸 - OTA升级中
    LED_STATE_COLLECT_ERROR,    // 黄色单闪 - 采集错误
    LED_STATE_FACTORY_RESET,    // 红色快闪 - 恢复出厂中
    LED_STATE_SYNCING,          // 黄色快闪 - v2.1 同步中
    LED_STATE_CONFIG_LAG,       // 橙色慢闪 - v2.1 配置落后
    LED_STATE_WAITING_CONFIG,   // 青色慢闪 - HelloAck已收到，等待服务端下发ConfigManifest
    LED_STATE_MAX
} led_state_t;

/**
 * @brief LED 颜色定义 (GRB for WS2812)
 */
typedef struct {
    uint8_t g;
    uint8_t r;
    uint8_t b;
} led_color_t;

/**
 * @brief 初始化 RGB LED
 * @param gpio_pin GPIO 引脚号 (默认 8 = ESP32-S3 板载 LED)
 * @return ESP_OK on success
 */
esp_err_t rgb_led_init(int gpio_pin);

/**
 * @brief 设置 LED 状态（跨任务原子写）
 * @param state LED 状态
 */
void rgb_led_set_state(led_state_t state);

/**
 * @brief 获取当前 LED 状态
 */
led_state_t rgb_led_get_state(void);

/**
 * @brief 强制设置 LED 状态 (等同于 set_state，保留兼容)
 */
void rgb_led_set_state_force(led_state_t state);

/**
 * @brief 设置 LED 颜色 (直接控制, 不使用状态机)
 */
void rgb_led_set_color(uint8_t r, uint8_t g, uint8_t b);

/**
 * @brief 关闭 LED
 */
void rgb_led_off(void);

/**
 * @brief 启动 LED 动画（仅使能动画，不创建任务；需先 rgb_led_init）
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE if not initialized/already running
 */
esp_err_t rgb_led_start(void);

/**
 * @brief 停止 LED 动画并熄灯（不删除共享 worker）
 */
void rgb_led_stop(void);

/**
 * @brief 按绝对时间推进 LED 动画（由管家 tick 在 periph_worker 上下文调用）
 * @param now_ms 单调毫秒时间，与启动时基准一致
 */
void rgb_led_tick(uint32_t now_ms);

#ifdef __cplusplus
}
#endif
