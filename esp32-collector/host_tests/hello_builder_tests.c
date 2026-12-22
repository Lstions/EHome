/*
 * hello_builder_tests.c -- Hello(0x01) 共用编码（字段 1–13）宿主测试
 *
 * 覆盖：字段 1–13 编码、最长字段组合（node_id/model/version/last_manifest_id/
 * profile/32B ELF 摘要）不溢出、缓冲不足时整条失败（out_len=0，不发半帧）、
 * 超长字段拒绝、以及 hello_identity_collect 从 board_profile/app descriptor 取值。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hello_builder.h"
#include "hello_identity_stubs.h"
#include "frame_codec.h"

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

typedef struct {
    bool seen[16];
    uint64_t varint[16];
    char str[16][64];
    uint8_t bytes[16][64];
    size_t bytes_len[16];
} decoded_t;

static void decode_all(const uint8_t *buf, size_t len, decoded_t *out)
{
    memset(out, 0, sizeof(*out));
    frame_decoder_t dec;
    frame_field_t field;
    CHECK(frame_decoder_init(&dec, buf, len) == FRAME_OK, "decoder init");
    while (frame_decoder_next(&dec, &field) == FRAME_OK) {
        if (field.field_num >= 16) continue;
        out->seen[field.field_num] = true;
        if (field.wire_type == WIRE_VARINT) {
            out->varint[field.field_num] = field.value.varint;
        } else if (field.wire_type == WIRE_LENGTH_DELIMITED) {
            size_t n = field.value.bytes.len;
            if (field.field_num == 13) {
                size_t c = n < 64 ? n : 64;
                memcpy(out->bytes[13], field.value.bytes.ptr, c);
                out->bytes_len[13] = n;
            } else {
                size_t c = n < 63 ? n : 63;
                memcpy(out->str[field.field_num], field.value.bytes.ptr, c);
                out->str[field.field_num][c] = '\0';
            }
        }
    }
}

static void fill_fields(hello_fields_t *f, const uint8_t *sha)
{
    memset(f, 0, sizeof *f);
    f->node_id = "node";
    f->fw_version = "3.1.0";
    f->model = "esp32s3p";
    f->channel_count = 4;
    f->config_epoch = 7;
    f->has_manifest = true;
    f->last_manifest_id = "mfst-1";
    f->handshake_nonce = 0xDEADBEEFu;
    f->hw_profile = "s3p-n16";
    f->flash_mb = 16;
    f->psram = true;
    f->elf_sha256 = sha;
}

static void test_basic_fields(void)
{
    uint8_t sha[32];
    for (int i = 0; i < 32; i++) sha[i] = (uint8_t)(i + 1);
    hello_fields_t f;
    fill_fields(&f, sha);
    uint8_t buf[HELLO_ENCODED_MAX_BYTES];
    size_t len = 0;
    CHECK(hello_encode_fields(buf, sizeof buf, &f, &len) == FRAME_OK, "encode ok");
    CHECK(len > 0 && len <= sizeof buf, "len=%zu", len);
    CHECK(buf[0] == MSG_HELLO, "type byte MSG_HELLO");
    decoded_t d;
    decode_all(buf, len, &d);
    for (int i = 1; i <= 13; i++) {
        if (i == 7 || i == 8) continue;
        CHECK(d.seen[i] || i == 4 || i == 5 || i == 6 || i == 9, "field %d present", i);
    }
    CHECK(strcmp(d.str[1], "node") == 0, "field1 node_id");
    CHECK(strcmp(d.str[2], "3.1.0") == 0, "field2 version");
    CHECK(strcmp(d.str[3], "esp32s3p") == 0, "field3 model");
    CHECK(d.varint[4] == 4, "field4 channel_count");
    CHECK(d.varint[5] == 7, "field5 epoch");
    CHECK(d.varint[6] == 1, "field6 has_manifest");
    CHECK(strcmp(d.str[7], "mfst-1") == 0, "field7 manifest");
    CHECK(strcmp(d.str[8], "2.6") == 0, "field8 proto 2.6");
    CHECK(d.varint[9] == 0xDEADBEEFu, "field9 nonce");
    CHECK(strcmp(d.str[10], "s3p-n16") == 0, "field10 hw_profile");
    CHECK(d.varint[11] == 16, "field11 flash_mb");
    CHECK(d.varint[12] == 1, "field12 psram");
    CHECK(d.bytes_len[13] == 32 && memcmp(d.bytes[13], sha, 32) == 0,
          "field13 elf_sha256 32 bytes");
}

static void test_max_lengths_fit(void)
{
    /* 最长合法字段组合：node_id 31 / fw_version 31 / model 15 /
     * last_manifest_id 31 / hw_profile 15 / 32B ELF / 最大 varint */
    char node[32], ver[32], model[16], mfst[32], profile[16];
    memset(node, 'n', 31); node[31] = '\0';
    memset(ver, 'v', 31); ver[31] = '\0';
    memset(model, 'm', 15); model[15] = '\0';
    memset(mfst, 'f', 31); mfst[31] = '\0';
    memset(profile, 'p', 15); profile[15] = '\0';
    uint8_t sha[32];
    for (int i = 0; i < 32; i++) sha[i] = (uint8_t)(0xF0 + i);

    hello_fields_t f;
    memset(&f, 0, sizeof f);
    f.node_id = node;
    f.fw_version = ver;
    f.model = model;
    f.channel_count = 255;
    f.config_epoch = UINT64_MAX;
    f.has_manifest = true;
    f.last_manifest_id = mfst;
    f.handshake_nonce = UINT32_MAX;
    f.hw_profile = profile;
    f.flash_mb = UINT16_MAX;
    f.psram = true;
    f.elf_sha256 = sha;

    uint8_t buf[HELLO_ENCODED_MAX_BYTES];
    size_t len = 0;
    CHECK(hello_encode_fields(buf, sizeof buf, &f, &len) == FRAME_OK,
          "max-length combination must fit HELLO_ENCODED_MAX_BYTES");
    CHECK(len > 0 && len <= HELLO_ENCODED_MAX_BYTES && len <= 208,
          "worst-case encoded len %zu must be <= 208 (and <= 256 buffer)", len);
    decoded_t d;
    decode_all(buf, len, &d);
    CHECK(strlen(d.str[1]) == 31 && strlen(d.str[2]) == 31 && strlen(d.str[3]) == 15 &&
          strlen(d.str[7]) == 31 && strlen(d.str[10]) == 15,
          "long fields decode at full length");
    CHECK(d.varint[5] == UINT64_MAX && d.varint[9] == UINT32_MAX && d.varint[11] == 65535,
          "max varints decode");
    CHECK(d.bytes_len[13] == 32 && memcmp(d.bytes[13], sha, 32) == 0, "sha bytes");
}

static void test_failure_never_emits_partial(void)
{
    uint8_t sha[32] = {0};
    hello_fields_t f;
    fill_fields(&f, sha);
    uint8_t buf[HELLO_ENCODED_MAX_BYTES];
    memset(buf, 0xCC, sizeof buf);
    size_t len = 999;

    /* 缓冲写入身份字段前耗尽：必须返回错误且 out_len=0（调用方据此整条不发） */
    CHECK(hello_encode_fields(buf, 24, &f, &len) != FRAME_OK,
          "too-small buffer must fail");
    CHECK(len == 0, "failed encode must report out_len=0 (got %zu)", len);

    /* 仅比完整帧小 1 字节也不能成功 */
    size_t full_len = 0;
    CHECK(hello_encode_fields(buf, sizeof buf, &f, &full_len) == FRAME_OK, "full encode");
    CHECK(full_len > 0, "full len > 0");
    len = 777;
    CHECK(hello_encode_fields(buf, full_len - 1, &f, &len) != FRAME_OK,
          "cap=full_len-1 must fail");
    CHECK(len == 0, "out_len zero on cap-1 failure");
    len = 777;
    CHECK(hello_encode_fields(buf, full_len + 8, &f, &len) == FRAME_OK && len == full_len,
          "cap with encoder headroom succeeds");

    /* 超过生产字段上限：直接按溢出拒绝（保证 256B 上界成立） */
    char over[64];
    memset(over, 'x', sizeof over - 1);
    over[sizeof over - 1] = '\0';
    hello_fields_t bad = f;
    bad.node_id = over;
    len = 555;
    CHECK(hello_encode_fields(buf, sizeof buf, &bad, &len) == FRAME_ERR_OVERFLOW && len == 0,
          "node_id > 31 rejected");
    bad = f; bad.model = over; len = 555;
    CHECK(hello_encode_fields(buf, sizeof buf, &bad, &len) == FRAME_ERR_OVERFLOW && len == 0,
          "model > 15 rejected");
    bad = f; bad.hw_profile = over; len = 555;
    CHECK(hello_encode_fields(buf, sizeof buf, &bad, &len) == FRAME_ERR_OVERFLOW && len == 0,
          "hw_profile > 15 rejected");
    bad = f; bad.fw_version = over; len = 555;
    CHECK(hello_encode_fields(buf, sizeof buf, &bad, &len) == FRAME_ERR_OVERFLOW && len == 0,
          "fw_version > 31 rejected");
    bad = f; bad.last_manifest_id = over; len = 555;
    CHECK(hello_encode_fields(buf, sizeof buf, &bad, &len) == FRAME_ERR_OVERFLOW && len == 0,
          "last_manifest_id > 31 rejected");
    bad = f; bad.elf_sha256 = NULL; len = 555;
    CHECK(hello_encode_fields(buf, sizeof buf, &bad, &len) != FRAME_OK && len == 0,
          "NULL elf_sha256 rejected");
}

static void test_identity_collect(void)
{
    hello_identity_t id;
    memset(&id, 0xAA, sizeof id);
    hello_identity_collect(&id);
    CHECK(strcmp(id.profile, HELLO_STUB_PROFILE) == 0, "profile from board_profile");
    CHECK(id.flash_mb == HELLO_STUB_FLASH_MB, "flash from board_profile runtime");
    CHECK(id.psram == (HELLO_STUB_PSRAM != 0), "psram from board_profile runtime");
    for (int i = 0; i < 32; i++) {
        if (id.elf_sha256[i] != HELLO_STUB_ELF_BYTE(i)) {
            CHECK(false, "elf sha byte %d mismatch", i);
            break;
        }
    }
}

int main(void)
{
    test_basic_fields();
    test_max_lengths_fit();
    test_failure_never_emits_partial();
    test_identity_collect();
    if (g_failures != 0) {
        printf("hello_builder_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("hello_builder_tests: ALL PASS\n");
    return 0;
}
