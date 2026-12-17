/*
 * ota_nvs_meta_tests.c
 *
 * Host tests for the single-blob OTA replay metadata codec (方案 v0.2 §4.2 / §4.3).
 *
 * Coverage:
 *   1. round-trip encode/decode keeps every field
 *   2. blob size is fixed and independent of struct padding
 *   3. CRC mismatch (bit flip) is rejected
 *   4. truncated blob (half write) is rejected
 *   5. wrong magic / version is rejected
 *   6. identity helper and legacy key table
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "ota_nvs_meta.h"

static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); g_failures++; } \
} while (0)

static void fill_meta(ota_nvs_meta_t *m)
{
    memset(m, 0, sizeof(*m));
    m->magic = OTA_NVS_META_MAGIC;
    m->version = OTA_NVS_META_VERSION;
    m->state = 2;
    m->progress_status = 1;
    m->progress_pct = 100;
    snprintf(m->fw_version, sizeof(m->fw_version), "2.8.1");
    memset(m->checksum, 'a', 64); m->checksum[64] = '\0';
    snprintf(m->ota_id, sizeof(m->ota_id), "ota-2026-12-17-001");
    for (int i = 0; i < OTA_NVS_META_DIGEST_LEN; i++) m->cmd_digest[i] = (uint8_t)(0xA0 + i);
    m->size_bytes = 0x123456789ULL;
    m->sequence = 42;
    snprintf(m->error, sizeof(m->error), "download failed after retries");
}

static void test_round_trip(void)
{
    ota_nvs_meta_t in, out;
    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    fill_meta(&in);

    size_t n = ota_nvs_meta_encode(&in, blob, sizeof(blob));
    CHECK(n == OTA_NVS_META_BLOB_SIZE, "encode returns fixed blob size");
    CHECK(ota_nvs_meta_decode(blob, n, &out), "decode accepts freshly encoded blob");
    CHECK(out.state == in.state, "state round-trips");
    CHECK(out.progress_status == in.progress_status, "progress_status round-trips");
    CHECK(out.progress_pct == in.progress_pct, "progress_pct round-trips");
    CHECK(strcmp(out.fw_version, in.fw_version) == 0, "fw_version round-trips");
    CHECK(strcmp(out.checksum, in.checksum) == 0, "checksum round-trips");
    CHECK(strcmp(out.ota_id, in.ota_id) == 0, "ota_id round-trips");
    CHECK(memcmp(out.cmd_digest, in.cmd_digest, OTA_NVS_META_DIGEST_LEN) == 0,
          "cmd_digest round-trips");
    CHECK(out.size_bytes == in.size_bytes, "size_bytes round-trips");
    CHECK(out.sequence == in.sequence, "sequence round-trips");
    CHECK(strcmp(out.error, in.error) == 0, "error round-trips");
    CHECK(out.magic == OTA_NVS_META_MAGIC, "magic round-trips");
    CHECK(out.version == OTA_NVS_META_VERSION, "version round-trips");
    CHECK(ota_nvs_meta_has_identity(&out), "identity present when ota_id set");
}

static void test_encode_rejects_small_buffer(void)
{
    ota_nvs_meta_t in;
    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    fill_meta(&in);
    CHECK(ota_nvs_meta_encode(&in, blob, OTA_NVS_META_BLOB_SIZE - 1) == 0,
          "encode fails when buffer is one byte short");
    CHECK(ota_nvs_meta_encode(NULL, blob, sizeof(blob)) == 0, "encode rejects NULL meta");
    CHECK(ota_nvs_meta_encode(&in, NULL, sizeof(blob)) == 0, "encode rejects NULL buffer");
}

static void test_crc_mismatch_rejected(void)
{
    ota_nvs_meta_t in, out;
    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    fill_meta(&in);
    ota_nvs_meta_encode(&in, blob, sizeof(blob));

    /* Flip one bit in a payload field without fixing the CRC. */
    blob[OTA_NVS_META_OFF_OTA_ID] ^= 0x01;
    CHECK(!ota_nvs_meta_decode(blob, sizeof(blob), &out),
          "CRC mismatch must be rejected");

    /* Corrupting the stored CRC itself is also rejected. */
    ota_nvs_meta_encode(&in, blob, sizeof(blob));
    blob[OTA_NVS_META_OFF_CRC32] ^= 0x80;
    CHECK(!ota_nvs_meta_decode(blob, sizeof(blob), &out),
          "corrupted CRC field must be rejected");
}

static void test_half_write_rejected(void)
{
    ota_nvs_meta_t in, out;
    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    fill_meta(&in);
    ota_nvs_meta_encode(&in, blob, sizeof(blob));

    /* Every truncation (partial NVS write / power loss) is treated as no replay. */
    CHECK(!ota_nvs_meta_decode(blob, 0, &out), "empty blob rejected");
    CHECK(!ota_nvs_meta_decode(blob, OTA_NVS_META_OFF_CRC32, &out),
          "truncated before CRC rejected");
    CHECK(!ota_nvs_meta_decode(blob, sizeof(blob) - 1, &out), "one byte short rejected");
    CHECK(!ota_nvs_meta_decode(blob, sizeof(blob) + 1, &out), "oversized blob rejected");
}

static void test_magic_and_version_rejected(void)
{
    ota_nvs_meta_t in, out;
    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    fill_meta(&in);
    ota_nvs_meta_encode(&in, blob, sizeof(blob));

    blob[OTA_NVS_META_OFF_MAGIC] ^= 0xFF;
    CHECK(!ota_nvs_meta_decode(blob, sizeof(blob), &out), "bad magic rejected");

    ota_nvs_meta_encode(&in, blob, sizeof(blob));
    blob[OTA_NVS_META_OFF_VERSION] = (uint8_t)(OTA_NVS_META_VERSION + 1);
    CHECK(!ota_nvs_meta_decode(blob, sizeof(blob), &out), "unknown version rejected");
}

static void test_reset_and_identity(void)
{
    ota_nvs_meta_t meta;
    memset(&meta, 0xEE, sizeof(meta));
    ota_nvs_meta_reset(&meta);
    CHECK(meta.magic == OTA_NVS_META_MAGIC, "reset sets magic");
    CHECK(meta.version == OTA_NVS_META_VERSION, "reset sets version");
    CHECK(!ota_nvs_meta_has_identity(&meta), "fresh meta has no identity");
    CHECK(!ota_nvs_meta_has_identity(NULL), "NULL meta has no identity");
}

static void test_legacy_key_table(void)
{
    CHECK(OTA_NVS_LEGACY_KEY_COUNT >= 10, "legacy table covers all old keys");
    bool found_replay_id = false, found_url = false;
    for (size_t i = 0; i < OTA_NVS_LEGACY_KEY_COUNT; i++) {
        if (strcmp(OTA_NVS_LEGACY_KEYS[i], "replay_id") == 0) found_replay_id = true;
        if (strcmp(OTA_NVS_LEGACY_KEYS[i], "replay_url") == 0) found_url = true;
    }
    CHECK(found_replay_id && found_url, "legacy keys include replay_id and replay_url");
}

int main(void)
{
    test_round_trip();
    test_encode_rejects_small_buffer();
    test_crc_mismatch_rejected();
    test_half_write_rejected();
    test_magic_and_version_rejected();
    test_reset_and_identity();
    test_legacy_key_table();
    if (g_failures) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ota_nvs_meta_tests: all passed\n");
    return 0;
}
