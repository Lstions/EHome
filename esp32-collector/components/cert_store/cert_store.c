/**
 * @file cert_store.c
 * @brief cert_store 的核心逻辑（不依赖 IDF；落盘通过注入的 cert_store_io_t）
 *
 * 为什么核心不碰 esp_partition：本文件里的每一条判断（槽选择、PROVISIONAL 的
 * 生命周期、激活时不搬证书、试连失败不碰在役槽、BLE 上传不带密钥要保留旧密钥）
 * 都是"错了不会报错、只会在现场表现为设备失联"的那一类。它们必须能在宿主上
 * 被穷举（host_tests/cert_store_tests.c），而不是只能靠真机 + 目视日志。
 * 真实后端在 cert_store_idf.c（esp_partition），由 cert_store_init() 通过
 * cert_store_default_io() 取得；宿主测试提供 RAM 假实现。
 */
#include "cert_store.h"
#include "cert_store_codec.h"

#include <stdlib.h>
#include <string.h>

/* ============================ 注入项 ============================ */

/** 默认后端（cert_store_idf.c 提供；宿主测试提供 RAM 假实现）。 */
extern const cert_store_io_t *cert_store_default_io(void);

static const cert_store_io_t *s_io;
static cert_store_legacy_loader_t s_legacy_fn;
static void *s_legacy_ctx;
static bool s_inited;
static cert_store_lock_ops_t s_lock_ops;
static bool s_lock_set;
/* 最近一次 cert_store_load 是否真的经由旧 NVS 回退取得材料（P2#5）。
 * 仅在没有可用槽时对 status_get 可见；一旦有合法槽/重新初始化即清除。 */
static bool s_legacy_in_use;

void cert_store_set_io(const cert_store_io_t *io)
{
    s_io = io;
    s_inited = true;
}

void cert_store_set_legacy_loader(cert_store_legacy_loader_t fn, void *ctx)
{
    s_legacy_fn = fn;
    s_legacy_ctx = ctx;
    s_legacy_in_use = false;
}

void cert_store_set_lock_ops(const cert_store_lock_ops_t *ops)
{
    if (ops == NULL || ops->lock == NULL || ops->unlock == NULL) {
        memset(&s_lock_ops, 0, sizeof(s_lock_ops));
        s_lock_set = false;
        return;
    }
    s_lock_ops = *ops;
    s_lock_set = true;
}

void cert_store_lock(void)
{
    if (s_lock_set) s_lock_ops.lock(s_lock_ops.ctx);
}

void cert_store_unlock(void)
{
    if (s_lock_set) s_lock_ops.unlock(s_lock_ops.ctx);
}

esp_err_t cert_store_init(void)
{
    s_io = cert_store_default_io();
    s_inited = true;
    s_legacy_in_use = false;
    /* 分区缺失（旧布局设备）不当致命错误：load 会回退旧 NVS 并如实上报
     * status.partition_ready=false。这里只如实返回一次诊断。 */
    return (s_io == NULL) ? ESP_ERR_NOT_FOUND : ESP_OK;
}

static void ensure_inited(void)
{
    if (!s_inited) {
        s_io = cert_store_default_io();
        s_inited = true;
    }
}

/* ============================ 名称 ============================ */

cert_slot_t cert_store_other_slot(cert_slot_t slot)
{
    return (slot == CERT_SLOT_A) ? CERT_SLOT_B : CERT_SLOT_A;
}

const char *cert_store_slot_name(cert_slot_t slot)
{
    switch (slot) {
    case CERT_SLOT_A: return "A";
    case CERT_SLOT_B: return "B";
    default:          return "?";
    }
}

const char *cert_store_state_name(cert_slot_state_t state)
{
    switch (state) {
    case CERT_SLOT_EMPTY:       return "EMPTY";
    case CERT_SLOT_PROVISIONAL: return "PROVISIONAL";
    case CERT_SLOT_ACTIVE:      return "ACTIVE";
    case CERT_SLOT_STANDBY:     return "STANDBY";
    default:                    return "UNKNOWN";
    }
}

/* ============================ 槽级读写 ============================ */

/** 读槽头。present 为 false 表示该槽没有可用记录（未写 / 半写 / 格式不符）。 */
static esp_err_t read_header(cert_slot_t slot, cert_slot_header_t *hdr, bool *present)
{
    if (hdr == NULL || present == NULL) return ESP_ERR_INVALID_ARG;
    *present = false;

    uint8_t raw[CERT_SLOT_HEADER_BYTES];
    esp_err_t err = s_io->read(s_io->ctx, slot, 0, raw, sizeof(raw));
    if (err != ESP_OK) return err;

    err = cert_store_slot_header_decode(raw, sizeof(raw), hdr);
    if (err == ESP_ERR_INVALID_CRC) {
        /* 统一视为『没有可用记录』—— 这不是错误：另一个槽仍然可用，
         * 这正是双槽存在的意义（半写/掉电只毁自己那一槽）。 */
        return ESP_OK;
    }
    if (err != ESP_OK) return err;

    *present = true;
    return ESP_OK;
}

/** 读整条记录（槽头 + 包），malloc 交由调用方 free。 */
static esp_err_t read_record(cert_slot_t slot, cert_slot_header_t *hdr,
                            uint8_t **record_out, size_t *record_len_out)
{
    bool present = false;
    esp_err_t err = read_header(slot, hdr, &present);
    if (err != ESP_OK) return err;
    if (!present) return ESP_ERR_NOT_FOUND;

    const size_t len = cert_store_record_bytes(hdr->bundle_len);
    if (len > CERT_STORE_SLOT_BYTES) return ESP_ERR_INVALID_SIZE;

    uint8_t *rec = (uint8_t *)malloc(len);
    if (rec == NULL) return ESP_ERR_NO_MEM;
    err = s_io->read(s_io->ctx, slot, 0, rec, len);
    if (err != ESP_OK) { free(rec); return err; }

    /* 读回后重新解一遍槽头：用第一次读到的长度去信，会把半写内容当完整记录。 */
    cert_slot_header_t recheck;
    err = cert_store_slot_header_decode(rec, CERT_SLOT_HEADER_BYTES, &recheck);
    if (err != ESP_OK) { free(rec); return ESP_ERR_INVALID_CRC; }
    if (recheck.bundle_len != hdr->bundle_len || recheck.epoch != hdr->epoch ||
        recheck.state != hdr->state) {
        free(rec);
        return ESP_ERR_INVALID_CRC;
    }

    *record_out = rec;
    *record_len_out = len;
    *hdr = recheck;
    return ESP_OK;
}

/** 校验记录里的包：SHA-256 与槽头一致 + PEM 形状合法。 */
static esp_err_t check_record_sha(const cert_slot_header_t *hdr,
                                 const uint8_t *record, size_t record_len)
{
    const size_t need = CERT_BUNDLE_HEADER_BYTES + hdr->bundle_len;
    if (record_len < need) return ESP_ERR_INVALID_SIZE;

    uint8_t digest[32];
    cert_store_sha256(record + CERT_SLOT_HEADER_BYTES, hdr->bundle_len, digest);
    if (memcmp(digest, hdr->sha256, sizeof(digest)) != 0) return ESP_ERR_INVALID_CRC;

    cert_bundle_t bundle;
    return cert_store_bundle_decode(record + CERT_SLOT_HEADER_BYTES,
                                   hdr->bundle_len, &bundle);
}

/** 槽记录是否**完整**合法：槽头 + 证书包 SHA-256 + PEM 形状全部通过。
 *  仅槽头 CRC 合法还不够：半写可能把槽头写全了而证书包没写完。 */
static bool slot_fully_valid(cert_slot_t slot, cert_slot_header_t *hdr_out)
{
    cert_slot_header_t hdr;
    uint8_t *rec = NULL;
    size_t rec_len = 0;
    if (read_record(slot, &hdr, &rec, &rec_len) != ESP_OK) return false;
    esp_err_t err = check_record_sha(&hdr, rec, rec_len);
    free(rec);
    if (err != ESP_OK) return false;
    if (hdr_out != NULL) *hdr_out = hdr;
    return true;
}

/** 只重写槽头（激活/回滚：不搬证书）。 */
static esp_err_t write_header_only(cert_slot_t slot, const cert_slot_header_t *hdr)
{
    uint8_t raw[CERT_SLOT_HEADER_BYTES];
    cert_store_slot_header_encode(hdr, raw);
    if (s_io->write_header != NULL) {
        return s_io->write_header(s_io->ctx, slot, raw);
    }
    return s_io->write(s_io->ctx, slot, 0, raw, sizeof(raw));
}

static esp_err_t load_slot_infos(cert_store_slot_info_t slots[CERT_SLOT_COUNT])
{
    for (int i = 0; i < CERT_SLOT_COUNT; i++) {
        slots[i].valid = false;
        memset(&slots[i].hdr, 0, sizeof(slots[i].hdr));
        esp_err_t err = read_header((cert_slot_t)i, &slots[i].hdr, &slots[i].valid);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

/** 读两槽槽头，并额外过滤掉「槽头合法但证书包 SHA/PEM 不合法」的槽。
 *  good 用于选槽/判在役槽；slots 保留原始槽头状态供状态上报。 */
static esp_err_t load_slot_infos_full(cert_store_slot_info_t slots[CERT_SLOT_COUNT],
                                      cert_store_slot_info_t good[CERT_SLOT_COUNT])
{
    esp_err_t err = load_slot_infos(slots);
    if (err != ESP_OK) return err;
    memcpy(good, slots, sizeof(cert_store_slot_info_t) * CERT_SLOT_COUNT);
    for (int i = 0; i < CERT_SLOT_COUNT; i++) {
        if (good[i].valid && !slot_fully_valid((cert_slot_t)i, NULL)) {
            good[i].valid = false;
        }
    }
    return ESP_OK;
}

static uint32_t max_epoch(const cert_store_slot_info_t slots[CERT_SLOT_COUNT])
{
    uint32_t m = 0;
    for (int i = 0; i < CERT_SLOT_COUNT; i++) {
        if (!slots[i].valid) continue;
        /* 只算完整合法的记录：半写留下的槽头（epoch 更高但包不完整）
         * 不能把后续合法 epoch 挡在门外。 */
        cert_slot_header_t h;
        if (!slot_fully_valid((cert_slot_t)i, &h)) continue;
        if (h.epoch > m) m = h.epoch;
    }
    return m;
}

/** 取某槽里的 BLE 密钥（『本次未提供 => 保留旧密钥』的唯一来源）。 */
static bool find_existing_ble_key(const cert_store_slot_info_t slots[CERT_SLOT_COUNT],
                                  cert_slot_t skip_slot,
                                  uint8_t out[CERT_BLE_AUTH_KEY_LEN])
{
    /* 两轮：先找在役槽（那才是当前正在用的密钥的唯一来源），再找任意槽。 */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < CERT_SLOT_COUNT; i++) {
            if ((cert_slot_t)i == skip_slot) continue;
            if (!slots[i].valid) continue;
            if (pass == 0 && slots[i].hdr.state != CERT_SLOT_ACTIVE) continue;

            cert_slot_header_t hdr = slots[i].hdr;
            uint8_t *rec = NULL;
            size_t rec_len = 0;
            if (read_record((cert_slot_t)i, &hdr, &rec, &rec_len) != ESP_OK) continue;

            cert_bundle_t b;
            esp_err_t err = check_record_sha(&hdr, rec, rec_len);
            if (err == ESP_OK) {
                err = cert_store_bundle_decode(rec + CERT_SLOT_HEADER_BYTES,
                                               hdr.bundle_len, &b);
            }
            const bool found = (err == ESP_OK && b.has_ble_auth_key);
            if (found) {
                memcpy(out, b.ble_auth_key, CERT_BLE_AUTH_KEY_LEN);
            }
            free(rec);
            if (found) return true;
        }
    }
    return false;
}

/* ============================ 状态 ============================ */

esp_err_t cert_store_status_get(cert_store_status_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    ensure_inited();

    cert_store_slot_info_t slots[CERT_SLOT_COUNT];
    cert_store_slot_info_t good[CERT_SLOT_COUNT];
    esp_err_t err = ESP_OK;
    if (s_io == NULL) {
        memset(slots, 0, sizeof(slots));
        memset(good, 0, sizeof(good));
        err = ESP_ERR_NOT_FOUND;
    } else {
        err = load_slot_infos_full(slots, good);
        if (err != ESP_OK) return err;
    }

    memset(out, 0, sizeof(*out));
    out->partition_ready = (s_io != NULL);
    for (int i = 0; i < CERT_SLOT_COUNT; i++) {
        out->slot_state[i] = slots[i].valid ? slots[i].hdr.state : CERT_SLOT_EMPTY;
    }
    const cert_slot_t sel = cert_store_select_slot(good);
    if ((int)sel >= 0) {
        out->active = sel;
        out->epoch = good[sel].hdr.epoch;
        out->legacy_nvs = false;
        s_legacy_in_use = false;
    } else {
        /* 两槽都没有可用记录 => 没有 ACTIVE；load 会回退旧 NVS。
         * legacy_nvs 只有在最近一次 load 确实从旧 NVS 取到材料时才置 true
         * （仅在 loader 存在但 NVS 为空时不能谎报有材料）。 */
        out->active = CERT_SLOT_A;
        out->epoch = 0;
        out->legacy_nvs = s_legacy_in_use;
    }
    return err;
}

/* ============================ load ============================ */

esp_err_t cert_store_load_slot(cert_slot_t slot, cert_bundle_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;

    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_slot_header_t hdr;
    uint8_t *rec = NULL;
    size_t rec_len = 0;
    esp_err_t err = read_record(slot, &hdr, &rec, &rec_len);
    if (err != ESP_OK) return err;

    err = check_record_sha(&hdr, rec, rec_len);
    if (err != ESP_OK) { free(rec); return err; }

    /* 拷到独立 arena：调用方（tls_esp 浅拷贝持有指针）的生命周期与分区读取
     * 无关，且 bundle_free 一次释放。 */
    uint8_t *arena = (uint8_t *)malloc(hdr.bundle_len);
    if (arena == NULL) { free(rec); return ESP_ERR_NO_MEM; }
    memcpy(arena, rec + CERT_SLOT_HEADER_BYTES, hdr.bundle_len);
    free(rec);

    err = cert_store_bundle_decode(arena, hdr.bundle_len, out);
    if (err != ESP_OK) { free(arena); memset(out, 0, sizeof(*out)); return err; }

    out->epoch = hdr.epoch;
    out->owned_arena = arena;
    return ESP_OK;
}

void cert_store_bundle_free(cert_bundle_t *b)
{
    if (b == NULL) return;
    free(b->owned_arena);
    memset(b, 0, sizeof(*b));
}

esp_err_t cert_store_load(cert_bundle_t *out, cert_store_status_t *status)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    ensure_inited();

    cert_store_slot_info_t slots[CERT_SLOT_COUNT];
    cert_store_slot_info_t good[CERT_SLOT_COUNT];
    if (s_io != NULL) {
        esp_err_t err = load_slot_infos_full(slots, good);
        if (err != ESP_OK) return err;
    } else {
        memset(slots, 0, sizeof(slots));
        memset(good, 0, sizeof(good));
    }

    const cert_slot_t sel = cert_store_select_slot(good);
    if ((int)sel >= 0) {
        s_legacy_in_use = false;
        esp_err_t err = cert_store_load_slot(sel, out);
        if (err != ESP_OK) return err;
        if (status != NULL) {
            memset(status, 0, sizeof(*status));
            status->active = sel;
            status->epoch = out->epoch;
            status->partition_ready = (s_io != NULL);
            for (int i = 0; i < CERT_SLOT_COUNT; i++) {
                status->slot_state[i] =
                    slots[i].valid ? slots[i].hdr.state : CERT_SLOT_EMPTY;
            }
        }
        return ESP_OK;
    }

    /* ==== 两槽都非法 => 迁移期回退旧 NVS eh_tls ====
     * 旧布局设备（没有 certs 分区，或刷了分区表但还没重新铺证书）必须仍然能上线，
     * 否则『加了双槽』本身就会让现网设备失联。
     * 旧 NVS 路径的所有权在 loader 实现（main 的 devlink_free_certs 负责），
     * 因此这里不设 owned_arena。 */
    if (status != NULL) {
        memset(status, 0, sizeof(*status));
        status->active = CERT_SLOT_A;
        status->epoch = 0;
        status->legacy_nvs = true;
        status->partition_ready = (s_io != NULL);
    }

    if (s_legacy_fn == NULL) return ESP_ERR_NOT_FOUND;

    esp_err_t lerr = s_legacy_fn(s_legacy_ctx, out);
    if (lerr != ESP_OK) {
        memset(out, 0, sizeof(*out));
        s_legacy_in_use = false;
        return lerr;
    }
    s_legacy_in_use = true;
    out->owned_arena = NULL;
    return ESP_OK;
}

/* ============================ stage ============================ */

/** 内部：写入指定槽（PROVISIONAL）。epoch 由调用方算好。 */
static esp_err_t stage_record(cert_slot_t slot, const cert_bundle_t *bundle,
                             uint32_t epoch)
{
    size_t bundle_len = CERT_BUNDLE_HEADER_BYTES + bundle->ca_len +
                       bundle->cert_len + bundle->key_len;
    if (bundle_len > CERT_BUNDLE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;

    const size_t record_len = cert_store_record_bytes(bundle_len);
    if (record_len > CERT_STORE_SLOT_BYTES) return ESP_ERR_INVALID_SIZE;

    uint8_t *record = (uint8_t *)malloc(record_len);
    if (record == NULL) return ESP_ERR_NO_MEM;
    memset(record, 0, record_len);   /* 尾部 4 字节对齐填充必须是 0 */

    char sha_hex[65];
    esp_err_t err = cert_store_bundle_encode(bundle, record + CERT_SLOT_HEADER_BYTES,
                                            record_len - CERT_SLOT_HEADER_BYTES,
                                            &bundle_len, sha_hex);
    if (err != ESP_OK) { free(record); return err; }

    cert_slot_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = CERT_SLOT_MAGIC;
    hdr.format_version = CERT_SLOT_FORMAT_VERSION;
    hdr.state = CERT_SLOT_PROVISIONAL;
    hdr.epoch = epoch;
    hdr.bundle_len = (uint32_t)bundle_len;
    (void)cert_store_sha256_hex_parse(sha_hex, hdr.sha256);
    cert_store_slot_header_encode(&hdr, record);

    /* 目标槽可能存着上一套 STANDBY 材料：flash 写前必须先擦整槽。
     * 擦除只影响这个非激活槽，ACTIVE 槽一个字节都不动。 */
    err = s_io->erase(s_io->ctx, slot);
    if (err == ESP_OK) {
        err = s_io->write(s_io->ctx, slot, 0, record, record_len);
    }
    free(record);
    return err;
}

esp_err_t cert_store_stage(cert_slot_t slot, const cert_bundle_t *bundle)
{
    if (bundle == NULL) return ESP_ERR_INVALID_ARG;
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;

    esp_err_t err = cert_store_bundle_validate(bundle);
    if (err != ESP_OK) return err;

    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_store_slot_info_t slots[CERT_SLOT_COUNT];
    cert_store_slot_info_t good[CERT_SLOT_COUNT];
    err = load_slot_infos_full(slots, good);
    if (err != ESP_OK) return err;

    /* (1) 绝不写在役槽：活动槽从未被写 => 写失败/掉电都不影响当前连接。 */
    const cert_slot_t active = cert_store_select_slot(good);
    if ((int)active >= 0 && active == slot) return ESP_ERR_INVALID_STATE;

    /* (2) BLE 上传的字节流不带密钥 => 保留已有密钥（方案 §6.2 / §10 决策 2）。
     *     若两槽都没有密钥，则如实置 has=false —— 不凭空造一个。 */
    cert_bundle_t b = *bundle;
    b.owned_arena = NULL;
    if (!b.has_ble_auth_key) {
        if (find_existing_ble_key(slots, slot, b.ble_auth_key)) {
            b.has_ble_auth_key = true;
        }
    }

    /* (3) epoch 单调：服务器给的必须大于设备当前值（防重放/降级）。 */
    const uint32_t current = max_epoch(slots);
    uint32_t epoch = b.epoch;
    if (epoch == 0) {
        epoch = (current == 0xFFFFFFFFu) ? 1u : (current + 1u);
    } else if (epoch <= current) {
        return ESP_ERR_INVALID_STATE;
    }

    return stage_record(slot, &b, epoch);
}

esp_err_t cert_store_stage_ble_stream(cert_slot_t slot, const uint8_t *stream,
                                     size_t len)
{
    cert_bundle_t b;
    esp_err_t err = cert_store_ble_stream_parse(stream, len, &b);
    if (err != ESP_OK) return err;

    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_store_slot_info_t slots[CERT_SLOT_COUNT];
    cert_store_slot_info_t good[CERT_SLOT_COUNT];
    err = load_slot_infos_full(slots, good);
    if (err != ESP_OK) return err;

    const cert_slot_t active = cert_store_select_slot(good);
    if ((int)active >= 0 && active == slot) return ESP_ERR_INVALID_STATE;

    if (!b.has_ble_auth_key && find_existing_ble_key(slots, slot, b.ble_auth_key)) {
        b.has_ble_auth_key = true;
    }

    const uint32_t current = max_epoch(slots);
    b.epoch = (current == 0xFFFFFFFFu) ? 1u : (current + 1u);
    return stage_record(slot, &b, b.epoch);
}

/* ==================== verify / activate / rollback / discard ==================== */

esp_err_t cert_store_verify(cert_slot_t slot)
{
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_slot_header_t hdr;
    uint8_t *rec = NULL;
    size_t rec_len = 0;
    esp_err_t err = read_record(slot, &hdr, &rec, &rec_len);
    if (err != ESP_OK) return err;

    err = check_record_sha(&hdr, rec, rec_len);
    free(rec);
    return err;
}

/** 把 slot 置为 ACTIVE，另一个槽若是 ACTIVE 则降为 STANDBY。 */
static esp_err_t promote_slot(cert_slot_t slot)
{
    cert_slot_header_t target;
    bool present = false;
    esp_err_t err = read_header(slot, &target, &present);
    if (err != ESP_OK) return err;
    if (!present) return ESP_ERR_NOT_FOUND;

    /* 激活前必须自己再验一遍：调用方可能跳过 verify（BLE/远程两条路径都会
     * 走到这里），而『文件写成功了』不等于『材料能用』。 */
    err = cert_store_verify(slot);
    if (err != ESP_OK) return err;

    const cert_slot_t other = cert_store_other_slot(slot);
    cert_slot_header_t os;
    bool opresent = false;
    err = read_header(other, &os, &opresent);
    if (err != ESP_OK) return err;

    /* 顺序有意：先把旧 ACTIVE 降级，再提升新槽。
     * 若中间掉电 => 两个 STANDBY => select 取 epoch 大的（= 新槽），仍然可用；
     * 反过来会短暂出现两个 ACTIVE（同样可用，但『现役是谁』有两个答案）。 */
    if (opresent && os.state == CERT_SLOT_ACTIVE) {
        os.state = CERT_SLOT_STANDBY;
        err = write_header_only(other, &os);
        if (err != ESP_OK) return err;
    }

    target.state = CERT_SLOT_ACTIVE;
    return write_header_only(slot, &target);
}

esp_err_t cert_store_activate(cert_slot_t slot)
{
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_slot_header_t hdr;
    bool present = false;
    esp_err_t err = read_header(slot, &hdr, &present);
    if (err != ESP_OK) return err;
    if (!present) return ESP_ERR_NOT_FOUND;

    return promote_slot(slot);
}

esp_err_t cert_store_rollback(cert_slot_t slot)
{
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_slot_header_t hdr;
    bool present = false;
    esp_err_t err = read_header(slot, &hdr, &present);
    if (err != ESP_OK) return err;
    if (!present) return ESP_ERR_NOT_FOUND;
    /* 只有 STANDBY 才叫『回滚』：ACTIVE 回滚到自己是无操作，PROVISIONAL 尚未
     * 激活过（那是 activate 的语义）。混用会让『回滚』变成『激活未验证材料』。 */
    if (hdr.state != CERT_SLOT_STANDBY) return ESP_ERR_INVALID_STATE;

    return promote_slot(slot);
}

esp_err_t cert_store_discard(cert_slot_t slot)
{
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    ensure_inited();
    if (s_io == NULL) return ESP_ERR_NOT_FOUND;

    cert_slot_header_t hdr;
    bool present = false;
    esp_err_t err = read_header(slot, &hdr, &present);
    if (err != ESP_OK) return err;
    if (present && hdr.state == CERT_SLOT_ACTIVE) return ESP_ERR_INVALID_STATE;

    return s_io->erase(s_io->ctx, slot);
}
