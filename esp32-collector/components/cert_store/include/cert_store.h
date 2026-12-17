/**
 * @file cert_store.h
 * @brief 设备身份材料（CA / 设备证书 / 设备私钥 / BLE 鉴权密钥）的 A/B 双槽存储
 *
 * ## 为什么需要独立分区（方案 §5.2）
 * 现在三件材料存在 NVS `eh_tls` 里，而 NVS 会被 `main.c` 的
 * `nvs_flash_erase()`（NO_FREE_PAGES / NEW_VERSION_FOUND）**整片擦掉**，
 * 一旦发生设备就永远连不上（现场只能插 USB）。本组件把身份材料搬到独立的
 * `certs` 数据分区（64 KB / 两个 32 KB 槽），NVS 擦除/格式变更都不再影响它。
 *
 * ## 布局（唯一来源；给集成/BLE/后端代理的偏移也以本文件为准）
 *
 *     certs 分区（label="certs"，data 类型，subtype 0x40，64 KB = 0x10000）
 *     ├─ 槽 A  偏移 0x0000  大小 0x8000（32 KB）
 *     └─ 槽 B  偏移 0x8000  大小 0x8000（32 KB）
 *
 *     槽内：
 *       [0x00, 0x40)  槽头 64 B（见 cert_slot_header_t）
 *       [0x40, ...)   证书包（见 CERT_BUNDLE_HEADER_BYTES + 三段 PEM）
 *
 * 槽头字段（little-endian）：magic u32 / format_version u16 / slot_state u16 /
 * epoch u32 / bundle_len u32 / sha256[32] / crc32 u32（覆盖前 48 B）。
 * `sha256` 覆盖证书包**原始字节**（含包头的长度字段），`crc32` 覆盖槽头前 48 B。
 * ⇒ 半写/掉电只会让该槽 CRC 或 SHA 不符，**永远不会**破坏另一个槽。
 *
 * ## 状态机（方案 §5.3）
 *
 *     EMPTY --stage--> PROVISIONAL --verify+trial+activate--> ACTIVE
 *                          |                                     |
 *                          +--discard--> EMPTY            旧 ACTIVE --> STANDBY
 *                                                                |
 *                        rollback(STANDBY) <---------------------+
 *
 * 启动选槽（`cert_store_load`）：
 *   1. 有 ACTIVE 槽 ⇒ 用它；
 *   2. 无 ACTIVE     ⇒ 选「格式/CRC/SHA 合法且 epoch 最大」的槽；
 *   3. 两槽都非法    ⇒ 回退旧 NVS `eh_tls`（迁移期兼容，由 main 注入 loader）。
 *
 * ## 生命周期/所有权（重要）
 * `cert_store_load` / `cert_store_load_slot` 会 **malloc** 一块 arena 装 PEM，
 * 并把指针写进 `cert_bundle_t`。调用方用完**必须** `cert_store_bundle_free()`。
 * 刻意不做全局 arena：`tls_esp` 浅拷贝持有这些指针（连接生命周期内有效），
 * 若 arena 是全局单例，下一次 load（证书轮换）就会让**在役连接**的指针悬空。
 *
* ## 并发
 * 本组件**不是**可重入的：`stage/verify/activate/load` 内部共用一块临时缓冲，
 * 且一次证书轮换是跨多次调用的读-改-写事务（stage → verify → trial → activate）。
 * 调用方必须在**事务边界**串行化：
 *   - mTLS CERT_PUSH（handler_cert）与 BLE 本地换证（main 的 cert_commit 任务）
 *     共用本组件提供的 `cert_store_lock()` / `cert_store_unlock()`；
 *   - IDF 固件在启动时用 `cert_store_set_lock_ops()` 注入 FreeRTOS 互斥量；
 *   - 宿主测试 / 未注入时锁是 **no-op**（单线程语义不变）。
 *
 * 锁的语义（重要）：
 *   - 锁**不可重入**：`cert_store_lock()` 之后不得再次调用 `cert_store_lock()`
 *     （同一任务会自锁死）。调用方持有锁期间可以调用任意 `cert_store_*`
 *     普通接口 —— 它们自身**不会**再加锁；
 *   - 加锁/解锁必须成对；持有锁的临界区里调用试连等耗时操作是有意的
 *     （期间别的证书写入被挡住，不会出现两个交换证并发）。
 *
 * 本头文件【不依赖 IDF】（只 include esp_err.h，宿主有桩），可被宿主测试包含。
 */
#ifndef EHOME_CERT_STORE_H
#define EHOME_CERT_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 槽与分区（布局常量：唯一来源） ── */

typedef enum {
    CERT_SLOT_A = 0,
    CERT_SLOT_B = 1,
} cert_slot_t;

#define CERT_SLOT_COUNT            2
#define CERT_STORE_PARTITION_LABEL "certs"
/** certs 分区总大小（两个槽）。 */
#define CERT_STORE_PARTITION_SIZE  0x10000u
/** 单槽大小。 */
#define CERT_STORE_SLOT_BYTES      0x8000u
/** 槽头大小（64 B，保证 4 字节对齐，esp_partition_write 可直接写）。 */
#define CERT_SLOT_HEADER_BYTES     64u
/** 槽头 magic = 'C''S''T''1'（小端）。 */
#define CERT_SLOT_MAGIC             0x31545343u
#define CERT_SLOT_FORMAT_VERSION    1u

/** 单份证书材料上限（与 CONFIG_EHOME_DEVICE_LINK_CERT_BYTES 的既定口径一致）。
 *  不放宽：超过即"材料不可用"（否则 mbedTLS 侧会在运行期才失败）。 */
#define CERT_PEM_MAX_BYTES         4096u

typedef enum {
    CERT_SLOT_EMPTY = 0,      /* 未写入 / 已擦除 */
    CERT_SLOT_PROVISIONAL,    /* 已写入、尚未验证/激活（试连中）*/
    CERT_SLOT_ACTIVE,         /* 现役 */
    CERT_SLOT_STANDBY,        /* 上一套，用于回滚 */
} cert_slot_state_t;

/* ── 证书包 ── */

/** BLE 双方握手密钥长度（方案 §6.2：16 字节）。 */
#define CERT_BLE_AUTH_KEY_LEN 16

/** 包内布局：u16 ca_len / u16 cert_len / u16 key_len / u16 flags / u8 ble_key[16]。 */
#define CERT_BUNDLE_HEADER_BYTES 24u
#define CERT_BUNDLE_FLAG_BLE_AUTH_KEY 0x0001u
/** 单个证书包的绝对上界（三段 PEM 各自上限 + 包头）。 */
#define CERT_BUNDLE_MAX_BYTES \
    (CERT_BUNDLE_HEADER_BYTES + 3u * CERT_PEM_MAX_BYTES)

/**
 * 一套设备身份材料（PEM 原文 + 可选 BLE 鉴权密钥）。
 *
 * 指针/长度语义：
 *   - `*_pem` 指向 PEM 原文（**不含** NUL；本组件不要求 NUL，
 *     `tls_esp` 的 NUL 契约由 device_link_wiring.c 的 devlink_pem_terminate
 *     这一处负责）；
 *   - `has_ble_auth_key == false` 表示"本次未提供"，`stage` 会**保留**
 *     当前已有的密钥（BLE 上传字节流不带密钥，方案 §6.2/§10 决策 2）。
 */
typedef struct cert_bundle {
    const uint8_t *ca_pem;   size_t ca_len;
    const uint8_t *cert_pem; size_t cert_len;
    const uint8_t *key_pem;  size_t key_len;
    uint8_t  ble_auth_key[CERT_BLE_AUTH_KEY_LEN];
    bool     has_ble_auth_key;
    uint32_t epoch;
    /* 内部记账：cert_store_load/load_slot 分配的 arena 基址。
     * 调用方**不要**改它；由 cert_store_bundle_free 释放。
     * 旧 NVS 回退路径（main 注入的 loader）自带分配，这里为 NULL。 */
    void    *owned_arena;
} cert_bundle_t;

/** 存储状态（`cert_store_status` 的口径，方案 §5.3）。 */
typedef struct {
    cert_slot_t       active;             /* 当前 ACTIVE 槽；无 ACTIVE 时 = 生效槽 */
    uint32_t          epoch;              /* 生效槽的 epoch；无槽且无旧 NVS 时为 0 */
    cert_slot_state_t slot_state[2];      /* 两槽的**原始**状态（含 CRC 是否合法）*/
    bool              legacy_nvs;         /* true = 材料来自旧 NVS eh_tls（迁移期）*/
    bool              partition_ready;    /* false = certs 分区不存在（旧布局设备）*/
} cert_store_status_t;

/* ── 后端注入（宿主测试与 main 的旧 NVS 兼容用） ── */

/**
 * 槽级 I/O（由 cert_store_idf.c 用 esp_partition 实现；宿主测试用 RAM 假实现）。
 *
 * 语义：
 *   - `read(ctx, slot, offset, buf, len)`：从**槽起始**偏移 offset 读 len 字节；
 *     槽越界（offset+len > CERT_STORE_SLOT_BYTES）⇒ ESP_ERR_INVALID_ARG；
 *   - `write(ctx, slot, offset, buf, len)`：写；len 由调用方保证是 4 的倍数；
 *   - `erase(ctx, slot)`：擦除整槽（32 KB）；
 *   - 未写过的槽读出 0xFF（magic 不符 ⇒ 视为无记录，**不是错误**）。
 */
typedef struct {
    esp_err_t (*read)(void *ctx, cert_slot_t slot, size_t offset,
                      uint8_t *buf, size_t len);
    esp_err_t (*write)(void *ctx, cert_slot_t slot, size_t offset,
                       const uint8_t *buf, size_t len);
    esp_err_t (*erase)(void *ctx, cert_slot_t slot);
    /* 可选：仅改写槽头（激活/回滚，不搬证书包）。
     * NOR flash 不能把已写字节改回 1：在真实分区上覆写槽头必须先擦扇区，
     * 而扇区包含槽头后的部分证书包 ⇒ 由后端做 read-modify-erase-write
     * 首个 4KB 扇区（证书包其余部分不动）。未提供时退回 write()，
     * 仅适用于 RAM 假后端。 */
    esp_err_t (*write_header)(void *ctx, cert_slot_t slot,
                              const uint8_t header[CERT_SLOT_HEADER_BYTES]);
    void      *ctx;
} cert_store_io_t;

/**
 * 旧 NVS `eh_tls` 读取器（迁移期兼容）。
 *
 * @param out  填充 ca/cert/key（**调用方负责** malloc/free —— main 的实现分配
 *             带 NUL 终止符的缓冲，与改动前逐字节一致）；ble_auth_key 不提供。
 * @return ESP_OK 读到；ESP_ERR_NVS_NOT_FOUND 未铺开；其它 = 真实错误。
 *
 * ⚠ 实现刻意留在 `main/device_link_wiring.c` 而不是本组件：
 * `tools/check_cert_nvs_contract.py` 以该文件为固件侧的**唯一真源**
 * （它按 `nvs_read_blob_alloc(h, "ca"/"cert"/"key")` 的实参顺序对锚工具），
 * 把读取搬进组件会让门禁"无法判定"（退出码 2 = 红）。
 */
typedef esp_err_t (*cert_store_legacy_loader_t)(void *ctx, cert_bundle_t *out);

/** 注入槽 I/O 后端（NULL 恢复默认；宿主测试用）。 */
void cert_store_set_io(const cert_store_io_t *io);
/** 注入旧 NVS 读取器（main 启动时注入；未注入则不做旧布局回退）。 */
void cert_store_set_legacy_loader(cert_store_legacy_loader_t fn, void *ctx);

/* ── 并发串行化（事务锁） ── */

/** 锁操作集合：IDF main 注入 FreeRTOS 互斥量；宿主测试用 mock；NULL 清除。 */
typedef struct {
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void *ctx;
} cert_store_lock_ops_t;

/**
 * 注入锁实现（`ops == NULL` 或任一回调为 NULL ⇒ 清除，恢复 no-op）。
 * 必须在首次 `cert_store_lock()` 前调用；main 通常在 `cert_store_init()` 之前注入。
 * `cert_store_init()` 不会清除已注入的锁。
 */
void cert_store_set_lock_ops(const cert_store_lock_ops_t *ops);

/** 进入/离开证书存储事务临界区。未注入锁时为 no-op。**不可重入**。 */
void cert_store_lock(void);
void cert_store_unlock(void);

/* cert_store_load 的旧 NVS 回退状态：`cert_store_status_get()` 在无可用槽且
 * 最近一次 load 确实走了旧 NVS 时把 `legacy_nvs` 置 true；有合法槽时恒 false。 */

/* ── 方案 §5.3 的对外接口 ── */

/** 绑定后端并复位内部状态。幂等；未启用/分区缺失**不报错**（load 时如实返回）。 */
esp_err_t cert_store_init(void);

/**
 * 取当前生效材料。
 *
 * @param out     输出（内部 malloc，用完 `cert_store_bundle_free`）
 * @param status  可选：两槽状态 / 是否走了旧 NVS 回退
 * @return ESP_OK；ESP_ERR_NOT_FOUND 无任何可用材料（**不猜、不降级为不校验**）；
 *         ESP_ERR_INVALID_CRC / ESP_ERR_INVALID_STATE 槽损坏。
 */
esp_err_t cert_store_load(cert_bundle_t *out, cert_store_status_t *status);

/** 取**指定槽**的材料（试连用；同样 malloc，调用方 free）。 */
esp_err_t cert_store_load_slot(cert_slot_t slot, cert_bundle_t *out);

/** 释放 load/load_slot 分配的 arena（可传 NULL；幂等）。 */
void cert_store_bundle_free(cert_bundle_t *b);

/**
 * 写入**非激活槽**并置 PROVISIONAL（不动在役槽 ⇒ 失败不影响当前连接）。
 *
 * @param slot    目标槽（应 != 当前 ACTIVE；传 ACTIVE 槽返回 ESP_ERR_INVALID_STATE）
 * @param bundle  材料；`has_ble_auth_key == false` 时保留已有密钥
 * @return ESP_OK；ESP_ERR_INVALID_ARG（PEM 形状/上限）；ESP_ERR_INVALID_STATE；
 *         ESP_ERR_NOT_FOUND（分区不可用）；底层 I/O 错误原样返回。
 */
esp_err_t cert_store_stage(cert_slot_t slot, const cert_bundle_t *bundle);

/**
 * 写入**非激活槽**，材料来自 BLE 上传字节流：
 *   little-endian [u16 ca_len][ca_pem][u16 cert_len][cert_pem][u16 key_len][key_pem]
 * （不含 ble_auth_key ⇒ 保留已有密钥）。epoch 自动取「当前最大 + 1」。
 */
esp_err_t cert_store_stage_ble_stream(cert_slot_t slot, const uint8_t *stream, size_t len);

/** 读回逐字节比对（magic/version/CRC/SHA + PEM 形状）。 */
esp_err_t cert_store_verify(cert_slot_t slot);

/** 把已验证的槽置为 ACTIVE（旧 ACTIVE ⇒ STANDBY，只写槽头，不搬证书）。 */
esp_err_t cert_store_activate(cert_slot_t slot);

/** 回滚：把指定槽重新置为 ACTIVE（其余 ⇒ STANDBY）；槽必须材料合法。 */
esp_err_t cert_store_rollback(cert_slot_t slot);

/** 丢弃 provisional 槽（试连失败/校验失败）；ACTIVE 槽拒绝。 */
esp_err_t cert_store_discard(cert_slot_t slot);

/** 读两槽状态（不分配）。 */
esp_err_t cert_store_status_get(cert_store_status_t *out);

/* ── 小工具 ── */

/* 校验和（实现在 cert_store_codec.c；与 CERT_PUSH / 宿主测试共用同一份实现）。
 * 声明同时出现在 cert_store_codec.h（codec 内部用）；这里放进公共头，
 * 让 msg_handler 等组件只依赖公开头即可调用。 */
uint32_t cert_store_crc32(const uint8_t *data, size_t len);
void cert_store_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void cert_store_sha256_parts(const uint8_t *a, size_t alen,
                             const uint8_t *b, size_t blen,
                             const uint8_t *c, size_t clen,
                             uint8_t out[32]);
void cert_store_sha256_hex(const uint8_t digest[32], char out[65]);
bool cert_store_sha256_hex_parse(const char *hex, uint8_t out[32]);

cert_slot_t cert_store_other_slot(cert_slot_t slot);
const char *cert_store_slot_name(cert_slot_t slot);
const char *cert_store_state_name(cert_slot_state_t state);
/** 槽内记录长度（槽头 + 包，按 4 字节向上取整 —— esp_partition_write 对齐要求）。 */
size_t cert_store_record_bytes(size_t bundle_len);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_CERT_STORE_H */
