/**
 * @file ota.c
 * @brief OTA Upgrade Implementation
 */

#include "ota.h"
#include "ota_local.h"
#include "ota_internal.h"
#include "board_profile.h"
#include "fw_identity.h"
#include "ota_replay.h"
#include "ota_url.h"
#include "ota_cmd_mailbox.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_partition.h"
#include "nvs_flash.h"
#include "nvs.h"
#if CONFIG_COLLECTOR_OTA_USE_HTTPS && CONFIG_COLLECTOR_OTA_VERIFY_CERT && CONFIG_COLLECTOR_OTA_CRT_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include <ctype.h>

#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"

#define TAG "OTA"


/* Stack for the shared OTA worker task, in bytes (currently 4096 = 4 KB).
 *
 * ESP-IDF's xTaskCreateStatic() takes the depth in StackType_t words, unlike
 * xTaskCreate() which takes bytes; see OTA_TASK_STACK_WORDS below.
 *
 * Sizing rationale: the shared 4 KB staging buffer (s_ota_io_buf) is a
 * file-scope static in .bss, not on this stack; mbedTLS record buffers are
 * heap-allocated.  The stack therefore holds only the call chain.  History:
 * 16 KB -> 8 KB -> 4 KB (2026-10-05 measurement).  An 8 KB static .bss stack
 * took ~42% of S3's ~19 KB free heap and starved HTTP/lwIP during OTA, so the
 * worker was tightened to 4096 bytes.  The same worker now serves both HTTP
 * and BLE OTA (BLE no longer has its own 4 KB writer stack), and the runtime
 * high-water mark is logged from the worker paths to verify the 4 KB margin. */
#define OTA_TASK_STACK_BYTES 4096

/* OTA 任务的**静态**栈与 TCB（2026-10-05）。大小见 OTA_TASK_STACK_BYTES，
 * 改的是"从哪来"：从堆分配改为静态分配。
 *
 * 为什么必须静态：xTaskCreate() 需要一整块**连续**堆内存（栈 + TCB）。
 * 现场实测（S3，2.8.0）：
 *     I OTA: Creating ota_task with 8192 byte stack: free=18464 largest=7680
 *     E OTA: Failed to create ota_task: need 8192 bytes contiguous
 * 即**总空闲 18KB 够、但没有 8192 的连续块** —— 碎片问题，不是总量问题。
 * 在只有十几 KB 堆的设备上碎片是常态：配置事务、UART 驱动、WiFi、
 * MQTT 重连都在反复分配/释放不同尺寸的块。只要 OTA 依赖"堆里恰好有
 * 这么一整块"，OTA 就变成**看运气** —— 而 OTA 是设备远程不可达时唯一的
 * 救命通道，不能看运气。
 *
 * 静态分配把这块内存放进 .bss，不参与堆的分配与碎片，
 * 于是"OTA 能否启动"与堆状态彻底解耦。代价是固定大小的静态栈常驻 .bss，
 * 换来"OTA 永远可用" —— 这个交换是值得的。
 *
 * 与本仓对 log_tx_task（2026-10-04）和 scheduler（2026-10-05）的修复同一手法，
 * 理由相同：**关键任务的成功不该取决于堆碎片**。
 *
 * 注意：StackType_t 在 Xtensa 上是 4 字节，而 xTaskCreateStatic 的栈深度
 * 以**字**为单位（xTaskCreate 用字节），故显式做除法并加编译期断言。
 * 首次 HTTP ota_start() 或 BLE ble_ota_begin() 创建一次后任务常驻；失败/重试
 * 后由单槽命令邮箱复用同一任务，不再删除或重建静态 TCB。 */
#define OTA_TASK_STACK_WORDS (OTA_TASK_STACK_BYTES / sizeof(StackType_t))
_Static_assert(OTA_TASK_STACK_BYTES % sizeof(StackType_t) == 0,
               "OTA_TASK_STACK_BYTES must be a whole number of StackType_t words");
static StackType_t  s_ota_stack[OTA_TASK_STACK_WORDS];
static StaticTask_t s_ota_tcb;
static TaskHandle_t s_ota_task;
/* 单槽命令邮箱：写入由 s_upgrading 串行化，常驻任务取件时先清空槽位。 */
static ota_cmd_mailbox_t s_pending_cmd;

/* Shared OTA worker BLE hooks (registered by ble_ota_init) and polling state.
 * One static 4 KiB-stack worker executes HTTP OTA commands and, when BLE hooks
 * are registered, drains the BLE session ring and services its timeout/abort. */
#define OTA_BLE_POLL_DEFAULT_MS 250u
static ota_ble_worker_ops_t s_ble_worker_ops;
static bool s_ble_poll_active;
static uint32_t s_ble_poll_period_ms = OTA_BLE_POLL_DEFAULT_MS;

/* WS-C: ONE 4 KiB I/O buffer for both OTA phases (was rx[4096] + buf[4096]).
 *
 * Why merging is safe: ota_try_download() runs the phases strictly
 * serially -- ota_download_http() finishes (esp_http_client_close) and
 * esp_ota_end + fw_validate_image() run before the next phase -- and the whole OTA runs in the
 * single ota_task under the s_upgrading guard, so the download read buffer and
 * the SHA-256 partition read buffer can never be live at the same time.
 *
 * Why it MUST stay internal RAM: esp_ota_write() flashes a partition with the
 * cache disabled for parts of the operation; touching PSRAM from that window
 * would fault.  It is therefore a static .bss object, never allocated through
 * collector_mem_alloc_pref_psram().
 *
 * BLE OTA reuse: BLE holds the same buffer as its ring (OTA_STAGING_OWNER_BLE)
 * and drains it via ota_write_chunk() from the shared ota_task worker; it must
 * never copy/relocate the buffer to PSRAM. */
#define OTA_IO_CHUNK_BYTES OTA_WRITE_CHUNK_MAX
_Static_assert(OTA_IO_CHUNK_BYTES == 4096,
               "OTA chunk size is part of the single-buffer memory budget");
static uint8_t s_ota_io_buf[OTA_IO_CHUNK_BYTES];

/* Shared staging ownership (ota_internal.h).  At most one transport/phase
 * may use s_ota_io_buf at a time; the atomic owner enforces that without any
 * dynamic allocation.  HTTP download holds HTTP; BLE holds BLE for its whole
 * session ring; the post-download validation phase holds VERIFY. */
static int s_staging_owner = OTA_STAGING_OWNER_NONE;

esp_err_t ota_staging_acquire(ota_staging_owner_t owner, uint8_t **buf, size_t *cap)
{
    if (buf != NULL) {
        *buf = NULL;
    }
    if (cap != NULL) {
        *cap = 0;
    }
    if (buf == NULL || cap == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (owner != OTA_STAGING_OWNER_HTTP && owner != OTA_STAGING_OWNER_BLE &&
        owner != OTA_STAGING_OWNER_VERIFY) {
        return ESP_ERR_INVALID_ARG;
    }
    int expected = OTA_STAGING_OWNER_NONE;
    if (!__atomic_compare_exchange_n(&s_staging_owner, &expected, (int)owner,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return ESP_ERR_INVALID_STATE;
    }
    *buf = s_ota_io_buf;
    *cap = OTA_IO_CHUNK_BYTES;
    return ESP_OK;
}

void ota_staging_release(ota_staging_owner_t owner)
{
    if (owner != OTA_STAGING_OWNER_HTTP && owner != OTA_STAGING_OWNER_BLE &&
        owner != OTA_STAGING_OWNER_VERIFY) {
        return;
    }
    int expected = (int)owner;
    if (!__atomic_compare_exchange_n(&s_staging_owner, &expected,
                                     OTA_STAGING_OWNER_NONE, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        ESP_LOGW(TAG, "staging release ignored: owner=%d current=%d",
                 (int)owner, expected);
    }
}

/**
 * Write one OTA payload chunk (declared in ota_internal.h).  Single choke
 * point for the HTTP download phase and the future BLE GATT transfer: same
 * bounds check, same error reporting.  Not static so the future BLE transport
 * can reuse it without a second buffer; see ota_internal.h for the internal-
 * RAM policy this function's buffer must keep.
 */
esp_err_t ota_write_chunk(esp_ota_handle_t handle,
                          const uint8_t *data, size_t len)
{
    if (handle == 0 || (data == NULL && len != 0) || len > OTA_WRITE_CHUNK_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ota_write(handle, data, len);
}

typedef enum {
    OTA_STATE_NONE       = 0,
    OTA_STATE_DOWNLOADING = 1,
    OTA_STATE_VERIFYING  = 2,
} ota_nvs_state_t;

static bool s_upgrading = false;   /* HTTP OTA 占用（原子访问，见 ota_http_is_upgrading） */
/* HTTP 中止标志（方案 §3.6：校验后、设置启动分区前检查原子 abort 标志）。 */
static volatile bool s_abort_requested = false;
static char s_download_ota_id[64] = {0};  /* set before download for progress reporting */

/* --- Progress callback injection (decouples from msg_handler) --- */
static ota_progress_cb_t s_progress_cb = NULL;

void ota_set_progress_callback(ota_progress_cb_t cb)
{
    s_progress_cb = cb;
}

static void ota_report_progress(const char *ota_id, uint8_t status,
                                 uint8_t progress_pct, const char *error_msg)
{
    /* 进度缓存/落盘只作用于「当前 replay 身份」；其它 ota_id 的进度只转发。
     * 具体落盘时机由 ota_replay_report_progress() 决定：只在状态变化时写，
     * 10% 进度只发 OtaProg（方案 v0.2 §4.2）。 */
    if (ota_replay_identity_is(ota_id)) {
        ota_replay_report_progress(status, progress_pct, error_msg);
    }
    if (s_progress_cb) {
        s_progress_cb(ota_id, status, progress_pct, error_msg);
    }
}

void ota_replay_last_progress(const char *ota_id)
{
    uint8_t status = 0, pct = 0;
    char error[OTA_NVS_META_ERROR_MAX] = {0};
    if (!ota_replay_get_progress(ota_id, &status, &pct, error, sizeof(error))) return;
    if (s_progress_cb) s_progress_cb(ota_id, status, pct, error[0] ? error : NULL);
}

/* --- replay 元数据（`ota` 命名空间单 blob；落盘策略见 ota_replay.c） --- */

static void ota_nvs_set_state(ota_nvs_state_t state)
{
    /* 状态与 replay 身份同处一个原子 blob：一次 nvs_set_blob + commit。
     * 写失败只记录并关闭本次持久化，绝不阻塞升级（方案 v0.2 §4.2）。 */
    ota_replay_set_state((uint8_t)state);
}

static void sha256_update_le(mbedtls_sha256_context *ctx, uint64_t value, size_t bytes)
{
    uint8_t buf[8];
    for (size_t i = 0; i < bytes; i++) buf[i] = (uint8_t)((value >> (8 * i)) & 0xFFU);
    mbedtls_sha256_update(ctx, buf, bytes);
}

static void sha256_update_len_prefixed(mbedtls_sha256_context *ctx, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    sha256_update_le(ctx, (uint64_t)n, 4);
    if (n > 0) mbedtls_sha256_update(ctx, (const unsigned char *)s, n);
}

/**
 * @brief 命令身份摘要（16 字节）：判断「是不是同一条 OtaCmd 的重试」。
 *
 * 只覆盖定义性字段：ota_id / version / checksum / size / sequence。
 * **不覆盖 firmware_url** —— 签名 URL 每次重试都会重签（131~164 字节），
 * 把它算进身份会让「同一份下载、新 URL」的重试被判成 collision；
 * 而 URL 本身也不必再存进 NVS（这正是省下 164 字节的原因，方案 §4.2）。
 *
 * 每个字段带长度前缀，避免「字段拼接歧义」（"ab"+"c" 与 "a"+"bc"）。
 */
static void ota_identity_digest(const ota_cmd_t *cmd,
                                uint8_t out[OTA_NVS_META_DIGEST_LEN])
{
    static const char identity_tag[] = "EHOME-OTA-IDENTITY-V1";
    mbedtls_sha256_context ctx;
    uint8_t hash[32];

    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char *)identity_tag,
                          sizeof(identity_tag) - 1);
    sha256_update_len_prefixed(&ctx, cmd->ota_id);
    sha256_update_len_prefixed(&ctx, cmd->version);
    sha256_update_len_prefixed(&ctx, cmd->checksum);
    sha256_update_le(&ctx, cmd->size_bytes, 8);
    sha256_update_le(&ctx, cmd->sequence, 4);
    mbedtls_sha256_finish(&ctx, hash);
    mbedtls_sha256_free(&ctx);

    memcpy(out, hash, OTA_NVS_META_DIGEST_LEN);
}

/* --- Public API --- */

void ota_init(void)
{
    s_upgrading = false;
    ota_replay_init();
    ESP_LOGI(TAG, "OTA initialized (replay state=%u, replay persist %s)",
             (unsigned)ota_get_nvs_state(),
             ota_replay_persist_disabled() ? "disabled after write failure" : "enabled");
}

ota_cmd_class_t ota_classify_cmd(const ota_cmd_t *cmd,
                                 ota_reject_reason_t *reason_out)
{
    uint8_t digest[OTA_NVS_META_DIGEST_LEN] = {0};
    if (cmd) ota_identity_digest(cmd, digest);
    return ota_replay_classify(cmd, digest, ota_is_upgrading(), reason_out);
}

void ota_forget_duplicate(const char *ota_id)
{
    /* ota_start() 失败后撤销「已接受」：否则同一条命令的重试会被判成
     * EXACT_REPLAY 而永不真正重试。 */
    ota_replay_forget(ota_id);
}

uint8_t ota_get_nvs_state(void)
{
    return ota_replay_state();
}

esp_err_t ota_confirm_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    esp_err_t state_err = running ? esp_ota_get_state_partition(running, &state) : ESP_ERR_INVALID_STATE;
    if (state_err == ESP_OK && state == ESP_OTA_IMG_VALID) {
        /* The bootloader transition already succeeded on an earlier attempt;
         * only durable recovery-state cleanup still needs retrying.
         * ⇒ 重复调用是**安全**的（方案 §6.6 实施要点 4）：IDF 的
         *   esp_ota_mark_app_valid_cancel_rollback() 在 state==VALID 时也不会
         *   重写 otadata，所以这条早退纯粹是为了省一次 NVS 读改写。 */
        ESP_LOGD(TAG, "Image already VALID; nothing to cancel");
        ota_nvs_set_state(OTA_STATE_NONE);
        return ESP_OK;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "App marked valid, rollback cancelled");
        ota_nvs_set_state(OTA_STATE_NONE);
        /* 状态落盘失败不阻塞确认（方案 v0.2 §4.2）：ota_replay 已记录精确错误并
         * 关闭本次持久化；这里只在真的失败时补一条可追踪日志。 */
        if (ota_replay_persist_disabled()) {
            ESP_LOGW(TAG, "OTA recovery state not persisted: %s",
                     esp_err_to_name(ota_replay_last_error()));
        }
    } else {
        ESP_LOGW(TAG, "mark_app_valid failed: %s", esp_err_to_name(err));
    }
    return err;
}

void ota_mark_invalid_rollback(ota_rollback_trigger_t trigger)
{
    const char *reason = (trigger == OTA_ROLLBACK_ON_BOOT_FAIL) 
        ? "boot validation failed" 
        : "manual rollback";
    
    ESP_LOGW(TAG, "marking running image INVALID and rebooting (reason: %s)", reason);
    
    /* Clear NVS state before rollback */
    ota_nvs_set_state(OTA_STATE_NONE);
    
    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();

    /* 走到这里说明**没有复位**：IDF 只在 esp_ota_mark_app_invalid_rollback()
     * 成功时才 esp_restart()（app_update/esp_ota_ops.c）。
     *
     * 因此下面必须是“不退化成静默继续跑”：调用点的语义是“这块固件不能继续
     * 用”，所以记日志后主动复位，把决定权交回引导器（方案 §6.6 实施要点 5）。 */
    if (err == ESP_ERR_OTA_ROLLBACK_FAILED) {
        /* 另一分区没有可用镜像（esp_ota_check_rollback_is_possible()==false）
         * ⇒ 主动 invalid 没有可退回的目标，也没有任何东西被改坏。
         * 退化为「不确认 + 复位」：镜像仍未确认（若本次是 PENDING_VERIFY，
         * 引导器下次启动会把它置 ABORTED）；若镜像早已是 VALID，则本路径
         * 等价于一次普通复位 —— 已确认的镜像本来就没有“回滚”可言。 */
        ESP_LOGE(TAG, "rollback impossible (no valid passive app partition): %s; "
                      "falling back to \"do not confirm + reboot\" and letting the bootloader decide",
                 esp_err_to_name(err));
    } else {
        ESP_LOGE(TAG, "mark_app_invalid_rollback_and_reboot failed: %s; "
                      "falling back to \"do not confirm + reboot\"", esp_err_to_name(err));
    }
    esp_restart();
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/** @brief 严格解析 64 位 hex SHA-256；空串/长度不符/非 hex 一律拒绝（不再空 checksum 放行）。 */
static bool parse_sha256_hex64(const char *text, uint8_t out[32])
{
    if (text == NULL || strlen(text) != 64u) {
        return false;
    }
    for (size_t i = 0; i < 32u; i++) {
        int hi = hex_nibble(text[i * 2u]);
        int lo = hex_nibble(text[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/* 校验结果 -> OtaProg 具体 error_msg（确定性失败不重试，方案 §3.6） */
static const char *validate_result_error_msg(fw_validate_result_t vr)
{
    switch (vr) {
    case FW_VALIDATE_OK:                return NULL;
    case FW_VALIDATE_NO_IDENTITY:       return "image identity missing";
    case FW_VALIDATE_IDENTITY_INVALID:  return "image identity invalid";
    case FW_VALIDATE_IDENTITY_CONFLICT: return "image identity conflict";
    case FW_VALIDATE_PROFILE_MISMATCH:  return "profile mismatch";
    case FW_VALIDATE_HARDWARE_MISMATCH: return "hardware mismatch";
    case FW_VALIDATE_VERSION_MISMATCH:  return "version mismatch";
    case FW_VALIDATE_SIZE_MISMATCH:     return "size mismatch";
    case FW_VALIDATE_SHA_MISMATCH:      return "sha mismatch";
    case FW_VALIDATE_SLOT_EXCEEDED:     return "image too large";
    case FW_VALIDATE_IMAGE_INVALID:     return "image invalid";
    case FW_VALIDATE_IO_ERROR:          return "image read failed";
    default:                            return "image invalid";
    }
}

/* 升级分区流式读取回调（fw_validate_image 一次遍历复用 s_ota_io_buf） */
static esp_err_t ota_partition_read_cb(void *ctx, uint32_t offset, uint8_t *buf,
                                       size_t len, size_t *out_read)
{
    const esp_partition_t *part = (const esp_partition_t *)ctx;
    if (out_read != NULL) *out_read = 0;
    if (part == NULL || buf == NULL || out_read == NULL) return ESP_ERR_INVALID_ARG;
    esp_err_t err = esp_partition_read(part, (size_t)offset, buf, len);
    if (err == ESP_OK) *out_read = len;
    return err;
}

/* Forward declarations for refactored OTA functions */
static esp_err_t ota_download_http(const char *url, uint32_t *out_total_bytes,
                                   esp_ota_handle_t *out_handle);

/**
 * @brief Build the esp_http_client_config_t based on URL scheme and Kconfig settings.
 *
 * Unified for both HTTP and HTTPS:
 * - HTTPS + crt_bundle: uses Mozilla CA bundle (public Internet)
 * - HTTPS + custom cert: embeds a CA PEM for private/self-signed servers
 * - HTTPS + no verify: WARN log (not for production)
 * - HTTP: allowed only when CONFIG_COLLECTOR_OTA_ALLOW_HTTP is set
 *
 * @param cfg      Output client config (caller owns the struct)
 * @param url      Firmware download URL
 * @param is_https true if URL scheme is https://, false for http://
 */
static esp_err_t build_ota_http_config(esp_http_client_config_t *cfg,
                                       const char *url, bool is_https)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->url = url;
    cfg->timeout_ms = 10000;

    if (!is_https) {
        /* Plain HTTP path */
#if CONFIG_COLLECTOR_OTA_ALLOW_HTTP
        ESP_LOGW(TAG, "using plain HTTP (development mode - INSECURE)");
        return ESP_OK;
#else
        ESP_LOGE(TAG, "HTTP not allowed (CONFIG_COLLECTOR_OTA_ALLOW_HTTP=n)");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }

    /* HTTPS path: configure certificate verification */
#if CONFIG_COLLECTOR_OTA_USE_HTTPS
    #if CONFIG_COLLECTOR_OTA_VERIFY_CERT
        #if CONFIG_COLLECTOR_OTA_CRT_BUNDLE
            cfg->crt_bundle_attach = esp_crt_bundle_attach;
            ESP_LOGI(TAG, "OTA HTTPS: verify with Mozilla CA bundle");
        #elif CONFIG_COLLECTOR_OTA_CUSTOM_CERT
            extern const uint8_t server_cert_pem_start[] asm("_binary_ca_pem_start");
            extern const uint8_t server_cert_pem_end[]   asm("_binary_ca_pem_end");
            cfg->cert_pem = (const char *)server_cert_pem_start;
            ESP_LOGI(TAG, "OTA HTTPS: verify with custom CA cert (%d bytes)",
                     (int)(server_cert_pem_end - server_cert_pem_start));
        #endif
        /*
         * Set expected CN if configured (non-empty string).
         * Kconfig default is "", so we check at runtime.
         */
        if (CONFIG_COLLECTOR_OTA_EXPECTED_CN[0] != '\0') {
            cfg->common_name = CONFIG_COLLECTOR_OTA_EXPECTED_CN;
            ESP_LOGI(TAG, "OTA HTTPS: expecting CN=%s", CONFIG_COLLECTOR_OTA_EXPECTED_CN);
        }
    #else
        ESP_LOGW(TAG, "OTA HTTPS: certificate verification DISABLED - not for production");
    #endif
#else
    ESP_LOGW(TAG, "HTTPS URL but CONFIG_COLLECTOR_OTA_USE_HTTPS not set");
#endif
    return ESP_OK;
}

/**
 * @brief Download firmware image via HTTP or HTTPS (writes upgrade partition; no esp_ota_end).
 *
 * 成功时返回仍打开的 esp_ota 句柄（调用方统一按 esp_ota_end → 流式校验 → 中止检查 →
 * 设置启动分区 的顺序执行）；失败路径负责 esp_ota_abort 释放句柄。
 */
static esp_err_t ota_download(const char *url, uint64_t expected_size,
                              uint32_t *out_total_bytes, esp_ota_handle_t *out_handle)
{
    (void)expected_size;
    esp_err_t err = ESP_FAIL;
    if (out_handle != NULL) *out_handle = 0;

    /* Partition safety check: ensure update partition is not the running partition. */
    const esp_partition_t *running_part = esp_ota_get_running_partition();
    const esp_partition_t *update_part_check = esp_ota_get_next_update_partition(NULL);
    if (update_part_check == NULL) {
        ESP_LOGE(TAG, "No OTA update partition found");
        return ESP_FAIL;
    }
    if (update_part_check->address == running_part->address) {
        ESP_LOGE(TAG, "OTA target partition '%s' (0x%" PRIx32 ") is the running partition! Aborting.",
                 update_part_check->label, update_part_check->address);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA partition check OK: running=0x%" PRIx32 " update=0x%" PRIx32,
             running_part->address, update_part_check->address);

    ota_url_scheme_t scheme = ota_url_scheme(url);
    if (scheme == OTA_URL_SCHEME_INVALID) {
        ESP_LOGE(TAG, "Invalid URL scheme (must be http:// or https://)");
        return ESP_ERR_INVALID_ARG;
    }

    if (scheme == OTA_URL_SCHEME_HTTP) {
#if !CONFIG_COLLECTOR_OTA_ALLOW_HTTP
        ESP_LOGE(TAG, "HTTP not allowed (CONFIG_COLLECTOR_OTA_ALLOW_HTTP=n)");
        return ESP_ERR_NOT_SUPPORTED;
#else
        ESP_LOGW(TAG, "Using plain HTTP (development mode)");
        err = ota_download_http(url, out_total_bytes, out_handle);
#endif
    } else {
        /* HTTPS path: use esp_http_client with certificate verification */
        ESP_LOGI(TAG, "Using HTTPS with certificate verification");
        esp_http_client_config_t cli_cfg;
        build_ota_http_config(&cli_cfg, url, true);
        cli_cfg.timeout_ms = 30000;

        esp_http_client_handle_t client = esp_http_client_init(&cli_cfg);
        if (client == NULL) {
            ESP_LOGE(TAG, "HTTPS client init FAILED");
            return ESP_FAIL;
        }

        err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HTTPS open FAILED: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            return err;
        }

        int cl = esp_http_client_fetch_headers(client);
        int sc = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "HTTPS %d, content-length=%d", sc, cl);

        if (sc != 200) {
            ESP_LOGE(TAG, "HTTPS server returned error %d", sc);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }

        const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
        if (update_partition == NULL) {
            ESP_LOGE(TAG, "No OTA partition found");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }

        esp_ota_handle_t ota_handle = 0;
        err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &ota_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return err;
        }

        int total = 0, last_pct = -1;
        uint8_t *rx_buf = NULL;
        size_t rx_cap = 0;
        err = ota_staging_acquire(OTA_STAGING_OWNER_HTTP, &rx_buf, &rx_cap);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HTTPS OTA staging acquire failed: %s", esp_err_to_name(err));
            (void)esp_ota_abort(ota_handle);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return err;
        }

        int n;
        while ((n = esp_http_client_read(client, (char *)rx_buf, (int)rx_cap)) > 0) {
            err = ota_write_chunk(ota_handle, rx_buf, (size_t)n);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_write failed at %d bytes: %s", total, esp_err_to_name(err));
                ota_staging_release(OTA_STAGING_OWNER_HTTP);
                (void)esp_ota_abort(ota_handle);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return err;
            }
            total += n;
            int pct = cl > 0 ? (total * 100 / cl) : 0;
            if (pct != last_pct && pct % 10 == 0) {
                ESP_LOGI(TAG, "Downloaded %d%%", pct);
                ota_report_progress(s_download_ota_id, 0, (uint8_t)pct, NULL);
                last_pct = pct;
            }
        }
        /* Download loop finished: no more reads from the shared staging buffer. */
        ota_staging_release(OTA_STAGING_OWNER_HTTP);

        if (n < 0) {
            ESP_LOGE(TAG, "HTTPS read failed at %d bytes: %d", total, n);
            (void)esp_ota_abort(ota_handle);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
        if (cl > 0 && total < cl) {
            ESP_LOGE(TAG, "HTTPS download incomplete: %d/%d bytes", total, cl);
            (void)esp_ota_abort(ota_handle);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }

        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (total == 0) {
            ESP_LOGE(TAG, "Zero bytes downloaded (HTTPS)");
            (void)esp_ota_abort(ota_handle);
            return ESP_FAIL;
        }
        /* 不在这里 esp_ota_end：统一在下载成功后按校验顺序执行 */
        *out_total_bytes = (uint32_t)total;
        if (out_handle != NULL) *out_handle = ota_handle;
        ESP_LOGI(TAG, "HTTPS OTA written %d bytes", total);
        return ESP_OK;
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA download failed: %s", esp_err_to_name(err));
    }
    return err;
}

/**
 * @brief HTTP download path (development mode).
 */
static esp_err_t ota_download_http(const char *url, uint32_t *out_total_bytes,
                                   esp_ota_handle_t *out_handle)
{
    if (out_handle != NULL) *out_handle = 0;
    esp_http_client_config_t cli_cfg = {0};
    cli_cfg.url = url;
    cli_cfg.timeout_ms = 30000;
    cli_cfg.buffer_size = 1024;
    cli_cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cli_cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "HTTP client init FAILED (rx=%u tx=%u, free=%u, "
                      "largest free block=%u (internal))",
                 (unsigned)cli_cfg.buffer_size, (unsigned)cli_cfg.buffer_size_tx,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return ESP_FAIL;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open FAILED: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    int cl = esp_http_client_fetch_headers(client);
    int sc = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "HTTP %d, content-length=%d", sc, cl);

    if (sc != 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL) {
        ESP_LOGE(TAG, "No OTA partition found");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    esp_ota_handle_t handle = 0;
    err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin FAILED: %s", esp_err_to_name(err));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return err;
    }

    int total = 0, last_pct = -1;
    /* Shared 4 KiB staging buffer replaces the old per-download malloc(4096). */
    uint8_t *rx_buf = NULL;
    size_t rx_cap = 0;
    err = ota_staging_acquire(OTA_STAGING_OWNER_HTTP, &rx_buf, &rx_cap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP OTA staging acquire failed: %s", esp_err_to_name(err));
        (void)esp_ota_abort(handle);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return err;
    }

    int n;
    while ((n = esp_http_client_read(client, (char *)rx_buf, (int)rx_cap)) > 0) {
        err = ota_write_chunk(handle, rx_buf, (size_t)n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ota_write FAILED at %d bytes", total);
            ota_staging_release(OTA_STAGING_OWNER_HTTP);
            (void)esp_ota_abort(handle);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return err;
        }
        total += n;
        int pct = cl > 0 ? (total * 100 / cl) : 0;
        if (pct != last_pct && pct % 10 == 0) {
            ESP_LOGI(TAG, "Downloaded %d%%", pct);
            ota_report_progress(s_download_ota_id, 0, (uint8_t)pct, NULL);
            last_pct = pct;
        }
    }
    /* Download loop finished: release before handling terminal/error paths. */
    ota_staging_release(OTA_STAGING_OWNER_HTTP);

    if (n < 0) {
        ESP_LOGE(TAG, "HTTP read failed at %d bytes: %d", total, n);
        (void)esp_ota_abort(handle);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    if (cl > 0 && total < cl) {
        ESP_LOGE(TAG, "HTTP download incomplete: %d/%d bytes", total, cl);
        (void)esp_ota_abort(handle);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total == 0) {
        ESP_LOGE(TAG, "Zero bytes downloaded");
        (void)esp_ota_abort(handle);
        return ESP_FAIL;
    }

    /* 不在这里 esp_ota_end：统一在下载成功后按校验顺序执行 */
    ESP_LOGI(TAG, "HTTP OTA written %d bytes", total);
    *out_total_bytes = (uint32_t)total;
    if (out_handle != NULL) *out_handle = handle;
    return ESP_OK;
}

/** 单次下载+校验结果：确定性校验失败不重试；只有下载/网络错误可重试。 */
typedef struct {
    esp_err_t err;
    bool retryable;
    const char *error_msg;
} ota_attempt_result_t;

/**
 * @brief Single OTA download+verify attempt.
 *
 * 顺序（方案 §3.6）：所有字节写完 → esp_ota_end() → 从升级分区流式 fw_validate_image()
 * （一次遍历完成 SHA-256/身份块/镜像头/档位/版本/大小校验）→ 返回结果（不切启动分区）。
 * 校验失败（含 IO/读取失败）为确定性失败，标记 retryable=false。
 */
static ota_attempt_result_t ota_try_download(const ota_cmd_t *cmd,
                                             const uint8_t expected_sha[32])
{
    ota_attempt_result_t res = { .err = ESP_FAIL, .retryable = true, .error_msg = "download failed" };
    ESP_LOGI(TAG, "=== ota_try_download START ===");
    ESP_LOGI(TAG, "  URL: '%s'", cmd->firmware_url);
    ESP_LOGI(TAG, "  Expected size: %llu bytes", (unsigned long long)cmd->size_bytes);
    ESP_LOGI(TAG, "  Version: '%s'", cmd->version);

    /* Write NVS: downloading */
    ota_nvs_set_state(OTA_STATE_DOWNLOADING);
    snprintf(s_download_ota_id, sizeof(s_download_ota_id), "%s", cmd->ota_id);
    ota_report_progress(cmd->ota_id, 0, 0, NULL);

    uint32_t total_bytes = 0;
    esp_ota_handle_t handle = 0;
    esp_err_t err = ota_download(cmd->firmware_url, cmd->size_bytes, &total_bytes, &handle);
    if (err != ESP_OK) {
        /* 下载/网络错误：保留可重试标记（由 ota_task_func 最多重试 3 次） */
        res.err = err;
        res.retryable = true;
        res.error_msg = "download failed";
        return res;
    }

    /* Write NVS: verifying */
    ota_nvs_set_state(OTA_STATE_VERIFYING);

    /* 1) esp_ota_end：校验镜像结构/校验和并释放句柄 */
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        res.err = ESP_ERR_INVALID_RESPONSE;
        res.retryable = false;   /* 确定性失败：不重试 */
        res.error_msg = "image invalid";
        return res;
    }

    /* 2) 从升级分区流式统一校验（复用静态 s_ota_io_buf，不新增缓冲） */
    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    if (upd == NULL) {
        res.err = ESP_FAIL;
        res.retryable = false;
        res.error_msg = "image read failed";
        return res;
    }
    fw_device_profile_t dev;
    board_profile_device(&dev);
    fw_expected_t exp;
    memset(&exp, 0, sizeof exp);
    exp.device = &dev;
    exp.runtime_flash_mb = board_profile_runtime_flash_mb();
    exp.runtime_psram = board_profile_runtime_psram();
    exp.expected_version = cmd->version;   /* HTTP 必填且必须等于镜像版本 */
    exp.expected_artifact_sha256 = expected_sha;
    exp.expected_size = cmd->size_bytes;
    exp.allow_legacy_no_identity = true;   /* HTTP 兼容无身份块的旧镜像 */

    /* 校验阶段通过 staging API 复用同一块共享缓冲（下载已先释放 HTTP）。 */
    uint8_t *verify_buf = NULL;
    size_t verify_cap = 0;
    err = ota_staging_acquire(OTA_STAGING_OWNER_VERIFY, &verify_buf, &verify_cap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "verify staging acquire failed: %s", esp_err_to_name(err));
        res.err = err;
        res.retryable = false;
        res.error_msg = "image read failed";
        return res;
    }
    fw_validate_workspace_t ws = { .buf = verify_buf, .buf_len = verify_cap };
    fw_image_identity_t ident;
    fw_validate_result_t vr = fw_validate_image(ota_partition_read_cb, (void *)(uintptr_t)upd,
                                                 (uint64_t)total_bytes, &exp, &ws, &ident);
    ota_staging_release(OTA_STAGING_OWNER_VERIFY);
    if (vr != FW_VALIDATE_OK) {
        ESP_LOGE(TAG, "image validation failed: %s", fw_validate_result_name(vr));
        res.err = ESP_ERR_INVALID_RESPONSE;
        res.retryable = false;   /* 确定性失败（含 IO/读取失败）：不重试 */
        res.error_msg = validate_result_error_msg(vr);
        return res;
    }

    res.err = ESP_OK;
    res.retryable = false;
    res.error_msg = NULL;
    ESP_LOGI(TAG, "image validation OK: version=%s profile=%s",
             ident.version[0] ? ident.version : cmd->version,
             ident.profile[0] ? ident.profile : "(legacy)");
    return res;
}

/* Forward declarations */
static void ota_task_func(void *pvParameters);

/* 常驻 OTA 任务：首次 HTTP/BLE OTA 创建一次，之后失败/重试/BLE 会话都复用同一任务。 */
static bool ota_task_ensure_started(void)
{
    if (__atomic_load_n(&s_ota_task, __ATOMIC_ACQUIRE) != NULL) return true;

    /* 必须同时打最大连续块，只打 free heap 会误导；静态创建后此处不再依赖
     * 堆碎片，保留诊断用于识别回归。 */
    ESP_LOGI(TAG, "Creating resident ota_task with %u byte stack: free=%u largest=%u min_ever=%u "
                  "(internal) | free=%u largest=%u min_ever=%u (total)",
             (unsigned)OTA_TASK_STACK_BYTES,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
    /* 静态创建：栈与 TCB 都在 .bss，不从堆分配也不受碎片影响。返回即句柄，
     * 失败为 NULL（与 xTaskCreate 的 pdPASS 语义不同）。 */
    TaskHandle_t task = xTaskCreateStatic(ota_task_func, "ota_task",
                                          OTA_TASK_STACK_WORDS, NULL, 5,
                                          s_ota_stack, &s_ota_tcb);
    if (task == NULL) {
        /* 静态分配后理论上不可达；保留失败上报，避免服务器等 30s 超时才重试。 */
        ESP_LOGE(TAG, "Failed to create ota_task (static): need %u bytes .bss "
                      "(this should be unreachable); free=%u largest=%u min_ever=%u (internal)",
                 (unsigned)OTA_TASK_STACK_BYTES,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return false;
    }
    __atomic_store_n(&s_ota_task, task, __ATOMIC_RELEASE);
    return true;
}

esp_err_t ota_worker_ensure_started(void)
{
    /* Callers are serialized by the existing OTA guards: ota_start() sets
     * s_upgrading before calling this, and BLE begin() calls it after
     * ota_local_begin()'s reserved/HTTP-busy check.  Keep the task handle
     * publish atomic for wake()/poll paths; a future third caller must add a
     * lock/CAS instead of calling this concurrently. */
    return ota_task_ensure_started() ? ESP_OK : ESP_ERR_NO_MEM;
}

void ota_worker_wake(void)
{
    TaskHandle_t task = __atomic_load_n(&s_ota_task, __ATOMIC_ACQUIRE);
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
}

void ota_worker_set_ble_ops(const ota_ble_worker_ops_t *ops, uint32_t poll_period_ms)
{
    if (ops != NULL && (ops->poll != NULL || ops->abort != NULL)) {
        s_ble_worker_ops = *ops;
        s_ble_poll_period_ms = poll_period_ms != 0 ? poll_period_ms
                                                   : OTA_BLE_POLL_DEFAULT_MS;
    } else {
        s_ble_worker_ops.poll = NULL;
        s_ble_worker_ops.abort = NULL;
    }
    s_ble_poll_active = false;
}

/* Log the shared worker's stack high-water mark.  When called from ota_task
 * this measures the current task via uxTaskGetStackHighWaterMark(NULL); when
 * called from a transport task it queries the saved ota_task handle.  Keep the
 * helper scalar-only (no stack buffers) so it does not perturb the margin. */
static void ota_log_worker_stack(const char *phase)
{
    TaskHandle_t task = __atomic_load_n(&s_ota_task, __ATOMIC_ACQUIRE);
    UBaseType_t hw_words;
    if (task == NULL || task == xTaskGetCurrentTaskHandle()) {
        hw_words = uxTaskGetStackHighWaterMark(NULL);
    } else {
        hw_words = uxTaskGetStackHighWaterMark(task);
    }
    const size_t high_water_free = (size_t)hw_words * sizeof(StackType_t);
    const size_t used = high_water_free < (size_t)OTA_TASK_STACK_BYTES
                            ? (size_t)OTA_TASK_STACK_BYTES - high_water_free
                            : 0;
    ESP_LOGI(TAG,
             "[otamem] ota_task stack high_water=%u bytes remaining (used≈%u, total=%u) phase=%s",
             (unsigned)high_water_free, (unsigned)used,
             (unsigned)OTA_TASK_STACK_BYTES, phase != NULL ? phase : "unknown");
}

/* OTA start function */
esp_err_t ota_start(const ota_cmd_t *cmd)
{
    if (!cmd) {
        ESP_LOGE(TAG, "ota_start: NULL command");
        return ESP_ERR_INVALID_ARG;
    }

    /* 与本地 OTA 互斥（方案 §6.6；BLE 开启时即 BLE 本地 OTA）：先原子置 HTTP
     * 占用位，再读本地 active；ota_local_begin() 反向先置 reserved 再读
     * ota_http_is_upgrading()，双向检查避免两边同时开始。 */
    if (__atomic_exchange_n(&s_upgrading, true, __ATOMIC_SEQ_CST)) {
        ESP_LOGW(TAG, "OTA already in progress");
        free((void *)cmd);
        return ESP_ERR_INVALID_STATE;
    }
    if (ota_local_active()) {
        __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)
        ESP_LOGW(TAG, "OTA busy: BLE local OTA in progress");
#else
        ESP_LOGW(TAG, "OTA busy: local OTA in progress");
#endif
        free((void *)cmd);
        return ESP_ERR_INVALID_STATE;
    }
    __atomic_store_n(&s_abort_requested, false, __ATOMIC_SEQ_CST);
    ESP_LOGI(TAG, "Starting OTA: %s from %s (expect %llu bytes)",
             cmd->ota_id, cmd->firmware_url, (unsigned long long)cmd->size_bytes);

    /* cmd 通过单槽邮箱交给常驻 ota_task，所有权在写入后归任务所有。 */
    if (ota_worker_ensure_started() != ESP_OK) {
        /* Report the failure instead of returning silently: SendOtaCommand()
         * treats no OtaProg as retryable and only fails after 3 attempts.
         * ota_id must still match the persisted replay identity for
         * ota_report_progress() to forward the callback, which
         * ota_classify_cmd() already set. */
        ota_report_progress(cmd->ota_id, 3, 0, "Insufficient heap to start OTA task");
        free((void *)cmd);
        __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
        return ESP_ERR_NO_MEM;
    }
    ota_cmd_mailbox_put(&s_pending_cmd, (ota_cmd_t *)cmd);
    ota_worker_wake();
    return ESP_OK;
}

/* Process one HTTP OTA command from the single-slot mailbox (shared worker). */
static void ota_process_http_cmd(ota_cmd_t *cmd)
{
    #define OTA_MAX_RETRIES 3
    static const int retry_delay_s[OTA_MAX_RETRIES] = {0, 2, 4};

        ESP_LOGI(TAG, "=== ota_task_func START ===");
        ESP_LOGI(TAG, "  cmd->ota_id:      '%s'", cmd->ota_id);
        ESP_LOGI(TAG, "  cmd->firmware_url:'%s'", cmd->firmware_url);
        ESP_LOGI(TAG, "  cmd->checksum:    '%s'", cmd->checksum);
        ESP_LOGI(TAG, "  cmd->version:     '%s'", cmd->version);
        ESP_LOGI(TAG, "  cmd->size_bytes:  %llu bytes", (unsigned long long)cmd->size_bytes);
        /* 口径：internal（2026-10-06，task-7）。esp_get_free_heap_size() 是
         * heap_caps_get_free_size(MALLOC_CAP_DEFAULT) 的封装，s3p 上把 PSRAM 计入
         * （8.3 MB），与 OTA 真正需要的内部 RAM 无关。 */
        ESP_LOGI(TAG, "  Free heap: %u bytes (internal)",
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

        /* 参数/确定性前置校验（不重试）：checksum 必须存在且为 64 位 hex、size>0、version 非空。 */
        uint8_t expected_sha[32];
        const char *pre_error = NULL;
        if (!parse_sha256_hex64(cmd->checksum, expected_sha)) {
            pre_error = "invalid checksum";
        } else if (cmd->size_bytes == 0) {
            pre_error = "invalid size";
        } else if (cmd->version[0] == '\0') {
            pre_error = "version missing";
        }
        if (pre_error != NULL) {
            ESP_LOGE(TAG, "OTA rejected before download: %s", pre_error);
            ota_nvs_set_state(OTA_STATE_NONE);
            ota_report_progress(cmd->ota_id, 3, 0, pre_error);
            free(cmd);
            __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
            return;
        }

        esp_err_t err = ESP_FAIL;
        ota_attempt_result_t attempt_res;
        memset(&attempt_res, 0, sizeof attempt_res);
        for (int attempt = 0; attempt < OTA_MAX_RETRIES; attempt++) {
            if (attempt > 0) {
                ESP_LOGI(TAG, "OTA retry %d/%d after %ds", attempt + 1, OTA_MAX_RETRIES, retry_delay_s[attempt]);
                vTaskDelay(pdMS_TO_TICKS(retry_delay_s[attempt] * 1000));
                /* Reset NVS state before retry */
                ota_nvs_set_state(OTA_STATE_NONE);
            }

            attempt_res = ota_try_download(cmd, expected_sha);
            err = attempt_res.err;
            if (err == ESP_OK) {
                break;  /* success */
            }

            ESP_LOGW(TAG, "OTA attempt %d/%d failed", attempt + 1, OTA_MAX_RETRIES);
            if (!attempt_res.retryable) {
                /* 确定性校验失败（含 esp_ota_end/读取失败）：不重试 */
                break;
            }
        }

        if (err != ESP_OK) {
            /* 重试耗尽或确定性失败：状态 3 + 具体原因 */
            ota_nvs_set_state(OTA_STATE_NONE);
            const char *msg = attempt_res.error_msg != NULL
                                  ? attempt_res.error_msg
                                  : "Download failed after retries";
            ota_report_progress(cmd->ota_id, 3, 0, msg);
            free(cmd);
            /* 最后释放占用：新 ota_start 看到空闲时邮箱已空、旧命令已释放。 */
            __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
            return;
        }

        /* 校验通过：设置启动分区前检查原子中止标志（中止不切换启动分区） */
        if (__atomic_load_n(&s_abort_requested, __ATOMIC_SEQ_CST)) {
            ESP_LOGW(TAG, "OTA aborted before boot partition switch");
            ota_nvs_set_state(OTA_STATE_NONE);
            ota_report_progress(cmd->ota_id, 3, 0, "aborted");
            free(cmd);
            __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
            return;
        }

        /* Validation OK — set boot partition and reboot */
        const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
        if (update_partition == NULL) {
            ESP_LOGE(TAG, "Cannot get update partition after OTA write");
            ota_nvs_set_state(OTA_STATE_NONE);
            ota_report_progress(cmd->ota_id, 3, 0, "Boot partition switch failed");
            free(cmd);
            __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
            return;
        }

        err = esp_ota_set_boot_partition(update_partition);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set boot partition: %s", esp_err_to_name(err));
            ota_nvs_set_state(OTA_STATE_NONE);
            ota_report_progress(cmd->ota_id, 3, 0, "Boot partition switch failed");
            free(cmd);
            __atomic_store_n(&s_upgrading, false, __ATOMIC_SEQ_CST);
            return;
        }

        ESP_LOGI(TAG, "Boot partition set to next partition");
        /* 栈水位测量：常驻任务跨多次 OTA 复用同一条栈，
         * uxTaskGetStackHighWaterMark 返回的是**累计历史最小剩余**（保守最坏值），
         * 即"离栈溢出最近的时刻还差多少"——这正是选栈大小需要的数。
         *
         * 当前 OTA_TASK_STACK_BYTES=4096（16KB→8KB→4KB，2026-10-05 实测收紧）；
         * 继续用这里打印的实测值决定能否进一步收紧。 */
        ota_log_worker_stack("http_commit");
        {
            ESP_LOGI(TAG, "[otamem] heap now: free=%u largest=%u min_ever=%u (internal)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        ota_nvs_set_state(OTA_STATE_VERIFYING);
        ota_report_progress(cmd->ota_id, 1, 100, NULL);

        free(cmd);
        ESP_LOGI(TAG, "Rebooting in 1 second...");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
        /* esp_restart() 正常不返回；若返回则留在常驻循环等待下一次命令。 */
}

/* One shared-worker iteration: prefer HTTP mailbox work, otherwise poll BLE. */
static void ota_worker_step(void)
{
    ota_cmd_t *cmd = ota_cmd_mailbox_take(&s_pending_cmd);
    if (cmd != NULL) {
        ota_process_http_cmd(cmd);
        ota_log_worker_stack("http_done");
        return;
    }
    const bool ble_was_active = s_ble_poll_active;
    ota_ble_worker_ops_t ops = s_ble_worker_ops;
    if (ops.poll != NULL) {
        s_ble_poll_active = ops.poll();
    } else {
        s_ble_poll_active = false;
    }
    if (ble_was_active && !s_ble_poll_active) {
        ota_log_worker_stack("ble_done");
    }
}

/* Resident OTA worker: single static 4 KiB-stack task for HTTP and BLE OTA. */
static void ota_task_func(void *pvParameters)
{
    (void)pvParameters;
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (s_ble_worker_ops.poll != NULL && s_ble_poll_active) {
            wait = pdMS_TO_TICKS(s_ble_poll_period_ms);
        }
        (void)ulTaskNotifyTake(pdTRUE, wait);
        ota_worker_step();
    }
}

bool ota_is_upgrading(void)
{
    return __atomic_load_n(&s_upgrading, __ATOMIC_SEQ_CST) || ota_local_active();
}

bool ota_http_is_upgrading(void)
{
    return __atomic_load_n(&s_upgrading, __ATOMIC_SEQ_CST);
}

void ota_abort_source(ota_source_t source)
{
    if (source == OTA_SOURCE_HTTP) {
        /* Only an active HTTP OTA owns the HTTP abort flag; a BLE session
         * must never observe or trigger it. */
        if (__atomic_load_n(&s_upgrading, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&s_abort_requested, true, __ATOMIC_SEQ_CST);
        }
        return;
    }
    if (source == OTA_SOURCE_BLE) {
        ota_ble_worker_ops_t ops = s_ble_worker_ops;
        if (ops.abort != NULL) {
            ops.abort();
        }
    }
}
