/*
 * fw_identity_tests.c -- EHOMEID1 身份块解析/扫描/统一流式校验宿主测试
 *
 * 向量契约：protocol/firmware-identity/vectors/cases.json + *.bin（Go/Python/C/TS 共用）。
 * 覆盖：块级解析（合法/CRC/截断/非法 NUL/字符集/保留/flags/psram/格式版本）、
 * 镜像扫描（无块/坏 CRC/魔数诱饵/多块/跨读块边界/尾部截断/块贴尾）、
 * 以及 fw_validate_image 的全部分支与 HTTP legacy / BLE 严格模式。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fw_identity.h"

#ifndef EHOME_FW_IDENTITY_VECTORS_DIR
#error "EHOME_FW_IDENTITY_VECTORS_DIR must be defined by CMake"
#endif

static int g_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* ==================================================================== */
/* 最小 cases.json 解析器（cases.json 由 gen_vectors.py 固定缩进输出）    */
/* ==================================================================== */
#define MAX_CASES 64
#define MAX_CHUNKS 16

typedef struct {
    char kind[16];
    char file[128];
    char expect[32];
    char sha256_hex[65];
    char image_version[32];
    int size;
    int offset;
    bool has_offset;
    bool has_identity;
    char profile[16];
    char version[32];
    int chip_id;
    int flash_mb;
    bool psram;
} vector_case_t;

static vector_case_t g_cases[MAX_CASES];
static int g_case_count = 0;
static int g_chunk_sizes[MAX_CHUNKS];
static int g_chunk_count = 0;

static bool extract_string(const char *line, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (p == NULL) return false;
    p = strchr(p + strlen(pat), ':');
    if (p == NULL) return false;
    p = strchr(p, '"');
    if (p == NULL) return false;
    p++;
    size_t i = 0;
    while (*p != '\0' && *p != '"' && i + 1 < out_sz) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

static bool extract_int(const char *line, const char *key, int *out)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (p == NULL) return false;
    p = strchr(p + strlen(pat), ':');
    if (p == NULL) return false;
    *out = (int)strtol(p + 1, NULL, 10);
    return true;
}

static bool extract_bool(const char *line, const char *key, bool *out)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (p == NULL) return false;
    p = strchr(p + strlen(pat), ':');
    if (p == NULL) return false;
    while (*p == ' ' || *p == ':') p++;
    if (strncmp(p, "true", 4) == 0) { *out = true; return true; }
    if (strncmp(p, "false", 5) == 0) { *out = false; return true; }
    return false;
}

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
    if (dst_sz == 0) return;
    size_t n = strlen(src);
    if (n >= dst_sz) n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void parse_cases_json(void)
{
    const char *path = EHOME_FW_IDENTITY_VECTORS_DIR "/cases.json";
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        printf("FATAL: cannot open %s\n", path);
        exit(2);
    }
    static char line[1024];
    static vector_case_t cur;
    bool in_cases = false;
    bool in_case = false;
    bool in_identity = false;
    while (fgets(line, sizeof line, fp) != NULL) {
        if (!in_cases) {
            if (strstr(line, "\"cases\"") != NULL) in_cases = true;
            if (strstr(line, "\"scan_chunk_sizes\"") != NULL) {
                const char *p = strchr(line, '[');
                if (p != NULL) {
                    p++;
                    while (*p != '\0' && *p != ']' && g_chunk_count < MAX_CHUNKS) {
                        while (*p == ' ' || *p == ',') p++;
                        if (*p == ']' || *p == '\0') break;
                        g_chunk_sizes[g_chunk_count++] = (int)strtol(p, (char **)&p, 10);
                    }
                }
            }
            continue;
        }
        if (!in_case) {
            if (strncmp(line, "    {", 5) == 0) {
                memset(&cur, 0, sizeof cur);
                in_case = true;
                in_identity = false;
            } else {
                continue;
            }
        }
        /* case 关闭行：4 空格 + }；identity 关闭行：6 空格 + } */
        if (in_identity && strncmp(line, "      }", 7) == 0) {
            in_identity = false;
        }
        if (!in_identity && strncmp(line, "    }", 5) == 0) {
            if (g_case_count < MAX_CASES) g_cases[g_case_count++] = cur;
            in_case = false;
            continue;
        }
        char sval[128];
        int ival = 0;
        bool bval = false;
        if (in_identity) {
            if (extract_string(line, "profile", sval, sizeof sval)) {
                memcpy(cur.profile, sval, sizeof cur.profile);
            } else if (extract_string(line, "version", sval, sizeof sval)) {
                memcpy(cur.version, sval, sizeof cur.version);
            } else if (extract_int(line, "chip_id", &ival)) {
                cur.chip_id = ival;
            } else if (extract_int(line, "flash_mb", &ival)) {
                cur.flash_mb = ival;
            } else if (extract_bool(line, "psram", &bval)) {
                cur.psram = bval;
            }
            continue;
        }
        if (extract_string(line, "kind", sval, sizeof sval)) {
            copy_str(cur.kind, sizeof cur.kind, sval);
        } else if (extract_string(line, "file", sval, sizeof sval)) {
            copy_str(cur.file, sizeof cur.file, sval);
        } else if (extract_string(line, "expect", sval, sizeof sval)) {
            copy_str(cur.expect, sizeof cur.expect, sval);
        } else if (extract_string(line, "sha256", sval, sizeof sval)) {
            copy_str(cur.sha256_hex, sizeof cur.sha256_hex, sval);
        } else if (extract_string(line, "image_version", sval, sizeof sval)) {
            copy_str(cur.image_version, sizeof cur.image_version, sval);
        } else if (extract_int(line, "size", &ival)) {
            cur.size = ival;
        } else if (extract_int(line, "offset", &ival)) {
            cur.offset = ival;
            cur.has_offset = true;
        } else if (strstr(line, "\"identity\"") != NULL) {
            cur.has_identity = true;
            in_identity = true;
        }
    }
    fclose(fp);
    CHECK(g_case_count >= 20, "expected >=20 vector cases, parsed %d", g_case_count);
    CHECK(g_chunk_count >= 3, "expected scan_chunk_sizes, parsed %d", g_chunk_count);
}

static uint8_t *read_file(const char *name, size_t *out_len)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", EHOME_FW_IDENTITY_VECTORS_DIR, name);
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        printf("FATAL: cannot open %s\n", path);
        exit(2);
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) {
        printf("FATAL: bad size %s\n", path);
        exit(2);
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf == NULL) exit(2);
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) exit(2);
    *out_len = got;
    return buf;
}

static void hex_to_32(const char *hex, uint8_t out[32])
{
    for (int i = 0; i < 32; i++) {
        unsigned v = 0;
        sscanf(hex + i * 2, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static bool identity_matches(const fw_image_identity_t *id, const vector_case_t *c)
{
    return strcmp(id->profile, c->profile) == 0 &&
           strcmp(id->version, c->version) == 0 &&
           (int)id->chip_id == c->chip_id &&
           (int)id->flash_mb == c->flash_mb &&
           id->psram == c->psram;
}

/* ==================================================================== */
/* 向量驱动：块解析 + 镜像扫描（含跨读块边界）                            */
/* ==================================================================== */
static void test_block_vectors(void)
{
    int seen = 0;
    for (int i = 0; i < g_case_count; i++) {
        const vector_case_t *c = &g_cases[i];
        if (strcmp(c->kind, "block") != 0) continue;
        size_t len = 0;
        uint8_t *data = read_file(c->file, &len);
        CHECK((int)len == c->size, "%s: size %zu != %d", c->file, len, c->size);
        fw_image_identity_t id;
        bool ok = fw_identity_parse_block(data, len, &id);
        if (strcmp(c->expect, "ok") == 0) {
            CHECK(ok, "%s: expected ok", c->file);
            if (ok) {
                CHECK(identity_matches(&id, c), "%s: parsed identity mismatch "
                      "(profile=%s version=%s chip=%u flash=%u psram=%d)",
                      c->file, id.profile, id.version, id.chip_id, id.flash_mb, (int)id.psram);
            }
        } else {
            CHECK(!ok, "%s: expected identity_invalid", c->file);
        }
        free(data);
        seen++;
    }
    CHECK(seen >= 10, "expected block vectors, seen %d", seen);
}

static void test_image_scan_vectors(void)
{
    int seen = 0;
    for (int i = 0; i < g_case_count; i++) {
        const vector_case_t *c = &g_cases[i];
        if (strcmp(c->kind, "image") != 0) continue;
        size_t len = 0;
        uint8_t *data = read_file(c->file, &len);
        CHECK((int)len == c->size, "%s: size %zu != %d", c->file, len, c->size);

        /* 整块扫描 */
        fw_image_identity_t id;
        uint32_t offset = 0;
        fw_identity_scan_result_t r = fw_identity_scan_buffer(data, len, &id, &offset);
        fw_identity_scan_result_t want =
            (strcmp(c->expect, "ok") == 0) ? FW_IDENTITY_SCAN_OK :
            (strcmp(c->expect, "no_identity") == 0) ? FW_IDENTITY_SCAN_NO_IDENTITY :
            FW_IDENTITY_SCAN_INVALID;
        CHECK(r == want, "%s: whole-buffer scan got %d want %d", c->file, (int)r, (int)want);
        if (want == FW_IDENTITY_SCAN_OK) {
            CHECK(c->has_offset && (int)offset == c->offset, "%s: offset %u != %d",
                  c->file, (unsigned)offset, c->offset);
            CHECK(identity_matches(&id, c), "%s: identity mismatch", c->file);
        }

        /* 按 scan_chunk_sizes 逐一切块流式扫描，结果必须与整块一致 */
        for (int ci = 0; ci < g_chunk_count; ci++) {
            int chunk = g_chunk_sizes[ci];
            if (chunk <= 0) continue;
            fw_identity_scanner_t sc;
            fw_identity_scanner_init(&sc);
            for (size_t off = 0; off < len; ) {
                size_t n = (size_t)chunk;
                if (n > len - off) n = len - off;
                fw_identity_scanner_feed(&sc, data + off, n);
                off += n;
            }
            fw_image_identity_t cid;
            uint32_t coff = 0;
            fw_identity_scan_result_t cr = fw_identity_scanner_finish(&sc, &cid, &coff);
            CHECK(cr == want, "%s: chunk=%d scan got %d want %d",
                  c->file, chunk, (int)cr, (int)want);
            if (want == FW_IDENTITY_SCAN_OK && cr == FW_IDENTITY_SCAN_OK) {
                CHECK((int)coff == c->offset, "%s: chunk=%d offset %u != %d",
                      c->file, chunk, (unsigned)coff, c->offset);
                CHECK(identity_matches(&cid, c), "%s: chunk=%d identity mismatch",
                      c->file, chunk);
            }
        }
        free(data);
        seen++;
    }
    CHECK(seen >= 8, "expected image vectors, seen %d", seen);
}

/* ==================================================================== */
/* fw_validate_image                                                    */
/* ==================================================================== */
typedef struct {
    const uint8_t *data;
    size_t len;
    int fail_at;      /* >=0: 读到 offset >= fail_at 时返回 ESP_FAIL */
    int short_at;     /* >=0: offset+want 超过 short_at 时只返回 short_at-offset */
    int calls;
} mem_ctx_t;

static esp_err_t mem_read(void *vctx, uint32_t offset, uint8_t *buf, size_t len,
                          size_t *out_read)
{
    mem_ctx_t *c = (mem_ctx_t *)vctx;
    c->calls++;
    if (c->fail_at >= 0 && (size_t)offset >= (size_t)c->fail_at) {
        return ESP_FAIL;
    }
    if (offset >= c->len) {
        *out_read = 0;
        return ESP_OK;
    }
    size_t n = c->len - offset;
    if (n > len) n = len;
    if (c->short_at >= 0 && (size_t)offset + n > (size_t)c->short_at) {
        if ((size_t)offset >= (size_t)c->short_at) {
            *out_read = 0;
            return ESP_OK;
        }
        n = (size_t)c->short_at - offset;
    }
    if (c->fail_at >= 0 && (size_t)offset + n > (size_t)c->fail_at) {
        n = (size_t)c->fail_at - offset;
    }
    memcpy(buf, c->data + offset, n);
    *out_read = n;
    return ESP_OK;
}

static const vector_case_t *find_case(const char *file, const char *kind)
{
    for (int i = 0; i < g_case_count; i++) {
        if (strcmp(g_cases[i].kind, kind) == 0 && strcmp(g_cases[i].file, file) == 0) {
            return &g_cases[i];
        }
    }
    return NULL;
}

/* 固定 s3p-n16 设备事实（与正例向量一致）。 */
static const fw_device_profile_t kDevS3P = {
    .profile = "s3p-n16", .chip_id = 0x0009, .flash_mb = 16, .psram = true,
    .ota_slot_bytes = 6815744u,
};

typedef struct {
    uint8_t *data;
    size_t len;
    uint8_t sha[32];
    const vector_case_t *vc;
} image_fixture_t;

static image_fixture_t load_image_fixture(const char *file)
{
    image_fixture_t f;
    memset(&f, 0, sizeof f);
    f.data = read_file(file, &f.len);
    f.vc = find_case(file, "image");
    CHECK(f.vc != NULL, "cases.json missing image case %s", file);
    if (f.vc != NULL) {
        CHECK(strlen(f.vc->sha256_hex) == 64, "%s: missing sha256 in cases.json", file);
        hex_to_32(f.vc->sha256_hex, f.sha);
    }
    return f;
}

static fw_validate_result_t run_validate(const image_fixture_t *f,
                                         const fw_device_profile_t *dev,
                                         uint16_t runtime_flash, bool runtime_psram,
                                         const char *expected_version,
                                         uint64_t expected_size,
                                         bool allow_legacy, size_t ws_len,
                                         fw_image_identity_t *out)
{
    mem_ctx_t ctx = { .data = f->data, .len = f->len, .fail_at = -1, .short_at = -1, .calls = 0 };
    uint8_t *buf = (uint8_t *)malloc(ws_len);
    fw_validate_workspace_t ws = { .buf = buf, .buf_len = ws_len };
    fw_expected_t exp;
    memset(&exp, 0, sizeof exp);
    exp.device = dev;
    exp.runtime_flash_mb = runtime_flash;
    exp.runtime_psram = runtime_psram;
    exp.expected_version = expected_version;
    exp.expected_artifact_sha256 = f->sha;
    exp.expected_size = expected_size ? expected_size : (uint64_t)f->len;
    exp.allow_legacy_no_identity = allow_legacy;
    fw_validate_result_t r = fw_validate_image(mem_read, &ctx, (uint64_t)f->len, &exp, &ws, out);
    free(buf);
    return r;
}

static void test_validate_positive_and_legacy(void)
{
    image_fixture_t ok = load_image_fixture("image_ok.bin");
    image_fixture_t legacy = load_image_fixture("image_no_identity.bin");
    fw_image_identity_t out;

    /* 正例：多种 workspace 大小（含小于 208B 头部长度和小于 72B 块长度） */
    const size_t sizes[] = { 5, 13, 64, 71, 208, 512 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        memset(&out, 0xAA, sizeof out);
        fw_validate_result_t r = run_validate(&ok, &kDevS3P, 16, true, "3.1.0", 0,
                                              false, sizes[i], &out);
        CHECK(r == FW_VALIDATE_OK, "ws=%zu: expected OK, got %s",
              sizes[i], fw_validate_result_name(r));
        CHECK(strcmp(out.profile, "s3p-n16") == 0 && strcmp(out.version, "3.1.0") == 0 &&
              out.chip_id == 0x0009 && out.flash_mb == 16 && out.psram,
              "ws=%zu: identity out mismatch", sizes[i]);
    }
    /* expected_version 为空 = 跳过版本比对 */
    CHECK(run_validate(&ok, &kDevS3P, 16, true, NULL, 0, false, 512, &out) == FW_VALIDATE_OK,
          "NULL expected_version skips version check");
    CHECK(run_validate(&ok, &kDevS3P, 16, true, "", 0, false, 512, &out) == FW_VALIDATE_OK,
          "empty expected_version skips version check");

    /* BLE 严格模式：无身份块拒绝 */
    CHECK(run_validate(&legacy, &kDevS3P, 16, true, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_NO_IDENTITY, "BLE strict rejects missing identity");

    /* HTTP legacy：允许无块，但仍做镜像头/芯片/Flash/大小/SHA/版本校验 */
    memset(&out, 0xAA, sizeof out);
    CHECK(run_validate(&legacy, &kDevS3P, 16, true, "3.1.0", 0, true, 512, &out) ==
          FW_VALIDATE_OK, "HTTP legacy accepts missing identity");
    CHECK(out.profile[0] == '\0', "legacy out.profile empty");
    CHECK(strcmp(out.version, "3.1.0") == 0, "legacy out.version is image version (%s)",
          out.version);
    CHECK(strcmp(out.version, legacy.vc->image_version) == 0, "legacy version matches header");
    CHECK(run_validate(&legacy, &kDevS3P, 16, true, "3.1.1", 0, true, 512, &out) ==
          FW_VALIDATE_VERSION_MISMATCH, "legacy version mismatch rejected");
    CHECK(run_validate(&legacy, &kDevS3P, 16, true, "3.1.0", 0, true, 512, &out) == FW_VALIDATE_OK,
          "legacy still OK");
    /* legacy 镜像头芯片/Flash 仍须与 device 一致 */
    fw_device_profile_t dev_c6 = kDevS3P;
    strcpy(dev_c6.profile, "c6-n8");
    dev_c6.chip_id = 0x000D;
    dev_c6.flash_mb = 8;
    dev_c6.psram = false;
    CHECK(run_validate(&legacy, &dev_c6, 8, false, "3.1.0", 0, true, 512, &out) ==
          FW_VALIDATE_HARDWARE_MISMATCH, "legacy header chip/flash vs device mismatch");

    free(ok.data);
    free(legacy.data);
}

static void test_validate_identity_failures(void)
{
    fw_image_identity_t out;
    const char *bad_files[] = {
        "image_bad_crc.bin", "image_decoy_magic.bin", "image_multi_block.bin",
        "image_truncated_block.bin", "image_bad_nul.bin",
    };
    for (size_t i = 0; i < sizeof(bad_files) / sizeof(bad_files[0]); i++) {
        image_fixture_t f = load_image_fixture(bad_files[i]);
        CHECK(run_validate(&f, &kDevS3P, 16, true, "3.1.0", 0, false, 512, &out) ==
              FW_VALIDATE_IDENTITY_INVALID, "%s: strict mode identity_invalid", bad_files[i]);
        /* 即使 allow_legacy=true，坏块/诱饵/多块仍必须拒绝（不得当作无身份块） */
        CHECK(run_validate(&f, &kDevS3P, 16, true, "3.1.0", 0, true, 512, &out) ==
              FW_VALIDATE_IDENTITY_INVALID, "%s: legacy still rejects bad block", bad_files[i]);
        free(f.data);
    }

    /* 尾部 / 跨块正例 */
    const char *good_files[] = { "image_cross_chunk.bin", "image_block_at_end.bin" };
    for (size_t i = 0; i < sizeof(good_files) / sizeof(good_files[0]); i++) {
        image_fixture_t f = load_image_fixture(good_files[i]);
        CHECK(run_validate(&f, &kDevS3P, 16, true, "3.1.0", 0, false, 512, &out) ==
              FW_VALIDATE_OK, "%s: expected OK", good_files[i]);
        free(f.data);
    }

    /* 身份块 profile=unknown：扫描结构合法，但设备侧必须拒绝占位档位用于 OTA */
    image_fixture_t unk = load_image_fixture("image_unknown_profile.bin");
    fw_device_profile_t dev_unk = {
        .profile = "unknown", .chip_id = 0x000D, .flash_mb = 8, .psram = false,
        .ota_slot_bytes = 3670016u,
    };
    CHECK(run_validate(&unk, &dev_unk, 8, false, "0.0.0", 0, false, 512, &out) ==
          FW_VALIDATE_PROFILE_MISMATCH, "unknown placeholder profile rejected by device");
    CHECK(run_validate(&unk, &kDevS3P, 16, true, "0.0.0", 0, false, 512, &out) ==
          FW_VALIDATE_HARDWARE_MISMATCH, "unknown placeholder mismatches s3p device hardware");
    free(unk.data);

    /* 槽容量未知/为 0 的设备配置必须 fail-closed */
    image_fixture_t ok = load_image_fixture("image_ok.bin");
    fw_device_profile_t dev_no_slot = kDevS3P;
    dev_no_slot.ota_slot_bytes = 0;
    CHECK(run_validate(&ok, &dev_no_slot, 16, true, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_IMAGE_INVALID, "zero OTA slot capacity rejected");
    free(ok.data);
}

static void test_validate_field_and_header_checks(void)
{
    image_fixture_t ok = load_image_fixture("image_ok.bin");
    fw_image_identity_t out;

    /* profile mismatch：设备事实芯片/Flash/PSRAM 全一致，仅 profile 不同 */
    fw_device_profile_t dev_other = kDevS3P;
    strcpy(dev_other.profile, "s3x-n16");
    CHECK(run_validate(&ok, &dev_other, 16, true, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_PROFILE_MISMATCH, "profile mismatch");

    /* 设备事实芯片/Flash/PSRAM mismatch */
    fw_device_profile_t dev_nops = kDevS3P;
    strcpy(dev_nops.profile, "s3-n16");
    dev_nops.psram = false;
    CHECK(run_validate(&ok, &dev_nops, 16, false, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_HARDWARE_MISMATCH, "identity psram vs device mismatch");

    /* runtime 探测与编译档位不一致 → HARDWARE_MISMATCH */
    CHECK(run_validate(&ok, &kDevS3P, 8, true, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_HARDWARE_MISMATCH, "runtime flash mismatch");
    CHECK(run_validate(&ok, &kDevS3P, 16, false, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_HARDWARE_MISMATCH, "runtime psram mismatch");

    /* 大小 / 槽容量 / SHA / 版本 */
    CHECK(run_validate(&ok, &kDevS3P, 16, true, "3.1.0", ok.len + 1, false, 512, &out) ==
          FW_VALIDATE_SIZE_MISMATCH, "expected_size mismatch");
    fw_device_profile_t dev_small_slot = kDevS3P;
    dev_small_slot.ota_slot_bytes = (uint32_t)ok.len - 1u;
    CHECK(run_validate(&ok, &dev_small_slot, 16, true, "3.1.0", 0, false, 512, &out) ==
          FW_VALIDATE_SLOT_EXCEEDED, "slot exceeded");
    CHECK(run_validate(&ok, &kDevS3P, 16, true, "3.1.1", 0, false, 512, &out) ==
          FW_VALIDATE_VERSION_MISMATCH, "expected version mismatch");

    /* SHA 错：改期望 SHA（而非镜像/身份块 CRC） */
    {
        image_fixture_t badsha = ok;
        badsha.sha[0] ^= 0x01;
        CHECK(run_validate(&badsha, &kDevS3P, 16, true, "3.1.0", 0, false, 512, &out) ==
              FW_VALIDATE_SHA_MISMATCH, "artifact sha mismatch");
    }

    /* 镜像头非法（project 名被改）→ IMAGE_INVALID（优先级先于身份块/其他错误） */
    {
        uint8_t *copy = (uint8_t *)malloc(ok.len);
        memcpy(copy, ok.data, ok.len);
        copy[0x50] = 'X';
        mem_ctx_t ctx = { .data = copy, .len = ok.len, .fail_at = -1, .short_at = -1, .calls = 0 };
        uint8_t wsbuf[512];
        fw_validate_workspace_t ws = { .buf = wsbuf, .buf_len = sizeof wsbuf };
        fw_expected_t exp;
        memset(&exp, 0, sizeof exp);
        exp.device = &kDevS3P;
        exp.runtime_flash_mb = 16;
        exp.runtime_psram = true;
        exp.expected_version = "3.1.0";
        exp.expected_artifact_sha256 = ok.sha;
        exp.expected_size = ok.len;
        fw_validate_result_t r = fw_validate_image(mem_read, &ctx, ok.len, &exp, &ws, &out);
        CHECK(r == FW_VALIDATE_IMAGE_INVALID, "bad project name -> IMAGE_INVALID (got %s)",
              fw_validate_result_name(r));
        free(copy);
    }

    /* 镜像头版本与身份块版本不一致 → IDENTITY_CONFLICT */
    {
        uint8_t *copy = (uint8_t *)malloc(ok.len);
        memcpy(copy, ok.data, ok.len);
        memcpy(copy + 0x30, "3.1.1\0", 6);
        memset(copy + 0x36, 0, 32 - 6);
        mem_ctx_t ctx = { .data = copy, .len = ok.len, .fail_at = -1, .short_at = -1, .calls = 0 };
        uint8_t wsbuf[512];
        fw_validate_workspace_t ws = { .buf = wsbuf, .buf_len = sizeof wsbuf };
        fw_expected_t exp;
        memset(&exp, 0, sizeof exp);
        exp.device = &kDevS3P;
        exp.runtime_flash_mb = 16;
        exp.runtime_psram = true;
        exp.expected_version = "3.1.1";
        exp.expected_artifact_sha256 = ok.sha;
        exp.expected_size = ok.len;
        fw_validate_result_t r = fw_validate_image(mem_read, &ctx, ok.len, &exp, &ws, &out);
        CHECK(r == FW_VALIDATE_IDENTITY_CONFLICT,
              "header/identity version conflict -> IDENTITY_CONFLICT (got %s)",
              fw_validate_result_name(r));
        free(copy);
    }

    /* IO 错误：读失败 / 提前 EOF */
    {
        uint8_t *copy = (uint8_t *)malloc(ok.len);
        memcpy(copy, ok.data, ok.len);
        mem_ctx_t ctx = { .data = copy, .len = ok.len, .fail_at = 300, .short_at = -1, .calls = 0 };
        uint8_t wsbuf[64];
        fw_validate_workspace_t ws = { .buf = wsbuf, .buf_len = sizeof wsbuf };
        fw_expected_t exp;
        memset(&exp, 0, sizeof exp);
        exp.device = &kDevS3P;
        exp.runtime_flash_mb = 16;
        exp.runtime_psram = true;
        exp.expected_version = "3.1.0";
        exp.expected_artifact_sha256 = ok.sha;
        exp.expected_size = ok.len;
        fw_validate_result_t r = fw_validate_image(mem_read, &ctx, ok.len, &exp, &ws, &out);
        CHECK(r == FW_VALIDATE_IO_ERROR, "read failure -> IO_ERROR (got %s)",
              fw_validate_result_name(r));

        ctx.fail_at = -1;
        ctx.short_at = 300; /* 短读到 300 后下一次读返回 0 字节 */
        r = fw_validate_image(mem_read, &ctx, ok.len, &exp, &ws, &out);
        CHECK(r == FW_VALIDATE_IO_ERROR, "early EOF -> IO_ERROR (got %s)",
              fw_validate_result_name(r));
        free(copy);
    }

    /* 参数错误（fail-closed） */
    {
        uint8_t wsbuf[64];
        fw_validate_workspace_t ws = { .buf = wsbuf, .buf_len = sizeof wsbuf };
        fw_expected_t exp;
        memset(&exp, 0, sizeof exp);
        mem_ctx_t ctx = { .data = ok.data, .len = ok.len, .fail_at = -1, .short_at = -1, .calls = 0 };
        CHECK(fw_validate_image(NULL, &ctx, ok.len, &exp, &ws, &out) == FW_VALIDATE_IMAGE_INVALID,
              "NULL read rejected");
        exp.device = &kDevS3P;
        exp.runtime_flash_mb = 16;
        exp.runtime_psram = true;
        exp.expected_artifact_sha256 = ok.sha;
        exp.expected_size = 0;
        CHECK(fw_validate_image(mem_read, &ctx, ok.len, &exp, &ws, &out) ==
              FW_VALIDATE_IMAGE_INVALID, "expected_size=0 rejected");
        exp.expected_size = ok.len;
        exp.expected_artifact_sha256 = NULL;
        CHECK(fw_validate_image(mem_read, &ctx, ok.len, &exp, &ws, &out) ==
              FW_VALIDATE_IMAGE_INVALID, "NULL sha rejected");
        exp.expected_artifact_sha256 = ok.sha;
        fw_validate_workspace_t bad_ws = { .buf = NULL, .buf_len = 64 };
        CHECK(fw_validate_image(mem_read, &ctx, ok.len, &exp, &bad_ws, &out) ==
              FW_VALIDATE_IMAGE_INVALID, "NULL workspace buf rejected");
        fw_validate_workspace_t zero_ws = { .buf = wsbuf, .buf_len = 0 };
        CHECK(fw_validate_image(mem_read, &ctx, ok.len, &exp, &zero_ws, &out) ==
              FW_VALIDATE_IMAGE_INVALID, "zero workspace len rejected");
        CHECK(fw_validate_image(mem_read, &ctx, 100, &exp, &ws, &out) ==
              FW_VALIDATE_IMAGE_INVALID, "total_len < header rejected");
    }

    free(ok.data);
}

static void test_running_identity_block(void)
{
    /* host CMake 用 gen_fw_identity.py 生成同一 s3p-n16/3.1.0 身份块（与 block_ok 向量同值） */
    const uint8_t *block = fw_identity_running_block();
    CHECK(block != NULL, "running block non-NULL");
    size_t len = 0;
    uint8_t *vec = read_file("block_ok.bin", &len);
    CHECK(len == FW_IDENTITY_BLOCK_SIZE, "block_ok size 72");
    CHECK(memcmp(block, vec, FW_IDENTITY_BLOCK_SIZE) == 0,
          "running block bytes == block_ok vector");
    free(vec);
    fw_image_identity_t id;
    CHECK(fw_identity_running_identity(&id), "running identity parses");
    CHECK(strcmp(id.profile, "s3p-n16") == 0 && strcmp(id.version, "3.1.0") == 0 &&
          id.chip_id == 0x0009 && id.flash_mb == 16 && id.psram,
          "running identity fields");
}

int main(void)
{
    parse_cases_json();
    test_block_vectors();
    test_image_scan_vectors();
    test_validate_positive_and_legacy();
    test_validate_identity_failures();
    test_validate_field_and_header_checks();
    test_running_identity_block();
    if (g_failures != 0) {
        printf("fw_identity_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("fw_identity_tests: ALL PASS (%d cases)\n", g_case_count);
    return 0;
}
