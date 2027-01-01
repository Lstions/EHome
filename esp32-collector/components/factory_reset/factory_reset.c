#include "factory_reset.h"
/* ⭐ 2026-10-08：白名单抽到 factory_reset_namespaces.[ch]（P4 单一来源 + 宿主可测）。
 * 原先它是本文件里的 static 数组 ⇒ 宿主引用不到 ⇒ 本文件长期零覆盖，
 * 而 tests/ 下那份"测试"只能**复制**一份名单（且与生产不同，见 §166.4）。 */
#include "factory_reset_namespaces.h"
#include "rgb_led.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define TAG "FACTORY_RESET"

/* 恢复出厂进行中：跨任务读（tick 在 periph_worker，BLE 触发路径在临时任务）。 */
static atomic_bool s_in_progress;

/* 白名单已移到 factory_reset_namespaces.c —— **唯一来源**（P4）。
 * 下面两个宏只是本文件内的短别名，避免改动大量调用点；
 * ⚠ 不要在这里再写一份名单：那正是本次修掉的形态（两份定义必然漂移）。 */
#define NVS_NAMESPACES       FACTORY_RESET_NAMESPACES
#define NVS_NAMESPACE_COUNT  FACTORY_RESET_NAMESPACE_COUNT

/* BOOT button GPIO differs by chip:
 *   S3: GPIO0 (standard BOOT pin, also used for ROM download mode)
 *   C6: GPIO9 (on most C6 dev boards, e.g. ESP32-C6-DevKitC-1) */
#ifdef CONFIG_IDF_TARGET_ESP32S3
  #define BOOT_BUTTON_GPIO  0
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
  #define BOOT_BUTTON_GPIO  9
#else
  #define BOOT_BUTTON_GPIO  0
#endif

/* 长按判定参数 */
#define HOLD_TIME_MS      5000
#define POLL_INTERVAL_MS  100
#define IDLE_POLL_INTERVAL_MS 500

/* 恢复出厂只在上电后的这个窗口内响应（毫秒）。
 *
 * 为什么需要窗口（2026-10-04 现场事故的第二道防线）：
 * 原来长按判定在上电后的**任何时刻**都生效，于是"GPIO0 被某个外设拉低"
 * 就等于"用户一直按着 BOOT 键"，设备会在运行中随时把自己恢复出厂。
 * 本次事故就是 PWM0 配到 GPIO0（duty 3%）造成的：每 8.8s 擦一次 NVS 并重启。
 *
 * 限定在启动窗口内，是沿用 ESP 系设备的通行做法（ROM 下载模式、多数
 * bootloader 的按键语义都只在启动瞬间采样）：真正的"我要恢复出厂"操作
 * 是"按住 BOOT 再上电"，本来就发生在启动时刻；而运行期间把引脚拉低的
 * 干扰（外设误配、总线串扰）不再能被解释成用户意图。
 *
 * 取 10s：足够覆盖启动到 WiFi/MQTT 连接完成的整个阶段，让运维有从容的操作
 * 时间；又短于"设备进入稳定运行"的时刻，之后引脚干扰不再触发擦除。
 * 窗口外仍然**持续监控并在日志里提示**（见 warned_low_pin），
 * 这样"按键没反应"与"按键根本没被检测到"在日志上可以区分。 */
#define BOOT_WINDOW_MS    10000

/* R4.1：按键监控不再拥有任务。factory_reset_tick() 由 periph_worker 以约
 * 20 ms 的绝对时间节拍调用，内部再按 100 ms（窗口内）/500 ms（窗口外）分频
 * 采样；累计长按期间不阻塞 worker，PWM 命令仍可被处理。 */
static bool     s_initialized;
static uint32_t s_start_ms;          /* 启动窗口起点（与 tick 的 now_ms 同一时钟） */
static uint32_t s_next_sample_ms;
static uint32_t s_held_ms;
static bool     s_button_low;
static bool     s_window_closed;
static bool     s_warned_low_pin;

static uint32_t factory_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void factory_erase_namespaces(void)
{
    /* Erase only whitelisted NVS namespaces */
    for (size_t i = 0; i < NVS_NAMESPACE_COUNT; i++) {
        nvs_handle_t handle;
        esp_err_t err = nvs_open(NVS_NAMESPACES[i], NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            err = nvs_erase_all(handle);
            nvs_commit(handle);
            nvs_close(handle);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Erased namespace: %s", NVS_NAMESPACES[i]);
            } else {
                ESP_LOGW(TAG, "Failed to erase %s: %s",
                         NVS_NAMESPACES[i], esp_err_to_name(err));
            }
        } else if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "Failed to open %s: %s",
                     NVS_NAMESPACES[i], esp_err_to_name(err));
        }
    }
}

static void factory_wait_and_restart(void)
{
    ESP_LOGW(TAG, "NVS namespaces erased. Rebooting in 2s...");
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

/* 阻塞式擦除 + 延时 + 重启。tick 触发路径在临时任务中调用，避免阻塞
 * periph_worker（PWM/LED 仍在跑）；BLE 路径仍由 factory_reset_trigger()
 * 在自己的临时任务里同步调用（先回包、再重启的语义不变）。 */
static void factory_reset_do_reset(void)
{
    factory_erase_namespaces();
    factory_wait_and_restart();
}

static void factory_reset_async_task(void *arg)
{
    (void)arg;
    factory_reset_do_reset();
    /* esp_restart() 正常不返回；保留兜底删除，便于宿主测试/异常路径。 */
    vTaskDelete(NULL);
}

void factory_reset_init(void)
{
    /* Configure BOOT button as input with pull-up */
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << BOOT_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&io_conf);

    /* 记录启动窗口起点；首次 tick 到达时立即做第一次采样（与原任务启动即
     * 检查按钮一致）。tick 的 now_ms 与这里共用 esp_timer_get_time()/1000。 */
    s_start_ms = factory_now_ms();
    s_next_sample_ms = s_start_ms;
    s_held_ms = 0;
    s_button_low = false;
    s_window_closed = false;
    s_warned_low_pin = false;
    atomic_store_explicit(&s_in_progress, false, memory_order_release);
    s_initialized = true;

    ESP_LOGI(TAG, "Monitoring BOOT button (GPIO%d); only a hold within the first "
             "%d ms after boot triggers factory reset",
             BOOT_BUTTON_GPIO, BOOT_WINDOW_MS);
}

void factory_reset_tick(uint32_t now_ms)
{
    if (!s_initialized) return;
    if (atomic_load_explicit(&s_in_progress, memory_order_acquire)) return;

    const uint32_t elapsed_ms = now_ms - s_start_ms;
    const bool in_window = elapsed_ms < BOOT_WINDOW_MS;

    /* 窗口关闭只记录一次；关闭瞬间放弃尚未完成的长按累计（窗口内未满 5 s 的
     * 按键不算数，避免窗口外继续累计触发擦除）。 */
    if (!in_window && !s_window_closed) {
        s_window_closed = true;
        s_held_ms = 0;
        s_button_low = false;
        ESP_LOGI(TAG, "BOOT window closed at %u ms uptime; the button is no "
                 "longer armed for factory reset", (unsigned)elapsed_ms);
    }

    if ((int32_t)(now_ms - s_next_sample_ms) < 0) return;

    const bool low = (gpio_get_level(BOOT_BUTTON_GPIO) == 0);

    if (in_window) {
        if (low) {
            if (!s_button_low) {
                /* 第一次采到低电平：从本次采样开始累计长按。 */
                s_button_low = true;
                s_held_ms = 0;
            } else {
                /* 采样固定 100 ms 网格：按采样次数累计（与旧任务逐次 +100 ms
                 * 一致），保证反馈/触发落在 1500/2000/.../5000 ms 节点。 */
                s_held_ms += POLL_INTERVAL_MS;
            }

            /* Visual feedback: blink faster as hold progresses */
            if (s_held_ms > 1000u && (s_held_ms % 500u) == 0u) {
                ESP_LOGW(TAG, "Factory reset in %u/%u ms",
                         (unsigned)s_held_ms, (unsigned)HOLD_TIME_MS);
                rgb_led_set_state(LED_STATE_FACTORY_RESET);
            }

            if (s_held_ms >= HOLD_TIME_MS) {
                /* 原子单飞：与 factory_reset_trigger()/其它路径竞争时只允许一个
                 * 赢家执行擦除/重启；输家直接返回。 */
                if (atomic_exchange_explicit(&s_in_progress, true,
                                             memory_order_acq_rel)) {
                    return;
                }
                ESP_LOGW(TAG, "FACTORY RESET triggered! Erasing NVS namespaces...");
                rgb_led_set_state(LED_STATE_FACTORY_RESET);
                /* 本轮 worker 的 rgb_led_tick() 在 factory_reset_tick() 之前
                 * 已执行；这里立即再推进一次，渲染新状态首帧（不等到下一拍）。 */
                rgb_led_tick(now_ms);
                /* 异步派发擦除 + 2 s 延时 + 重启：worker 立即返回继续处理
                 * PWM/LED。临时任务 3,072 B、与 periph_worker 同级优先级，
                 * 避免创建时抢占当前 worker；创建失败才内联兜底（此时即将重启）。 */
                if (xTaskCreate(factory_reset_async_task, "factory_rst", 3072,
                                NULL, 4, NULL) != pdPASS) {
                    ESP_LOGW(TAG, "factory reset task create failed; erasing inline");
                    factory_reset_do_reset();
                }
                return;
            }
        } else {
            s_button_low = false;
            s_held_ms = 0;
        }
        s_next_sample_ms = now_ms + POLL_INTERVAL_MS;
    } else {
        /* 窗口外：不再触发擦除，但低电平必须留一次痕迹（引脚被拉低是硬件/配置
         * 异常的早期信号，静默忽略会让我们在下次事故里再次误判成用户按键）。 */
        s_held_ms = 0;
        s_button_low = false;
        if (low && !s_warned_low_pin) {
            s_warned_low_pin = true;
            ESP_LOGW(TAG, "GPIO%d is LOW after the boot window; ignoring it "
                     "as a factory-reset request. Something is driving this "
                     "pin — check the GPIO/PWM configuration for this node.",
                     BOOT_BUTTON_GPIO);
        }
        s_next_sample_ms = now_ms + IDLE_POLL_INTERVAL_MS;
    }
}

bool factory_reset_in_progress(void)
{
    return atomic_load_explicit(&s_in_progress, memory_order_acquire);
}

void factory_reset_trigger(void)
{
    /* 与 tick 路径共用单飞：若恢复出厂已在进行（tick 已派发异步任务，或
     * 另一路 BLE 触发已开始），直接返回，不重复擦除/派发。 */
    if (atomic_exchange_explicit(&s_in_progress, true, memory_order_acq_rel)) {
        ESP_LOGW(TAG, "Factory reset already in progress; ignoring duplicate trigger");
        return;
    }
    ESP_LOGW(TAG, "FACTORY RESET via command! Erasing NVS namespaces...");
    rgb_led_set_state(LED_STATE_FACTORY_RESET);
    /* BLE 路径保持阻塞：发完响应后由本临时任务擦除、延时 2 s、重启。 */
    factory_reset_do_reset();
}
