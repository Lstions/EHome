/* ble_test_crypto.h —— 宿主测试用的 SHA-256 / HMAC-SHA256 独立实现
 *
 * ## 为什么测试侧自带一份密码学实现
 * 设备侧 provider 在 ble_auth_esp.c 里用 mbedtls；宿主测试若也调 mbedtls，
 * 「两份实现一致」就退化成「自己比自己」（本仓 D-06 型假绿）。
 * 这里写一份**独立的** SHA-256 + HMAC 构造，并用公开测试向量自检：
 *   - RFC 4231（HMAC-SHA256 用例 1/2）、
 *   - FIPS 180-4（SHA-256 空串 / "abc"）、
 *   - 以及由 Python `hashlib`/`hmac` 算出的**握手组合输入**锚点（跨语言对拍）。
 * 自检不过就说明这份实现坏了，后续所有握手断言都无意义 —— 用例会先红。
 *
 * 头文件（static inline）而不是 .c：两个测试 target 各自独立编译，
 * 不会因为链接同一份实现而互相污染。
 */
#ifndef EHOME_BLE_TEST_CRYPTO_H
#define EHOME_BLE_TEST_CRYPTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TESTSHA_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buf[64];
    size_t   buflen;
} tests_sha256_ctx_t;

static const uint32_t TESTS_SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline void tests_sha256_init(tests_sha256_ctx_t *c) {
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
    c->bitlen = 0;
    c->buflen = 0;
}

static inline void tests_sha256_block(tests_sha256_ctx_t *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = TESTSHA_ROTR(w[i - 15], 7) ^ TESTSHA_ROTR(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = TESTSHA_ROTR(w[i - 2], 17) ^ TESTSHA_ROTR(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->state[0], b = c->state[1], cc = c->state[2], d = c->state[3];
    uint32_t e = c->state[4], f = c->state[5], g = c->state[6], h = c->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = TESTSHA_ROTR(e, 6) ^ TESTSHA_ROTR(e, 11) ^ TESTSHA_ROTR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + TESTS_SHA256_K[i] + w[i];
        uint32_t s0 = TESTSHA_ROTR(a, 2) ^ TESTSHA_ROTR(a, 13) ^ TESTSHA_ROTR(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static inline void tests_sha256_update(tests_sha256_ctx_t *c, const uint8_t *data,
                                       size_t len) {
    c->bitlen += (uint64_t)len * 8u;
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len) {
            take = len;
        }
        memcpy(&c->buf[c->buflen], data, take);
        c->buflen += take;
        data += take;
        len -= take;
        if (c->buflen == 64) {
            tests_sha256_block(c, c->buf);
            c->buflen = 0;
        }
    }
}

static inline void tests_sha256_final(tests_sha256_ctx_t *c, uint8_t out[32]) {
    uint64_t bitlen = c->bitlen;
    uint8_t pad = 0x80;
    tests_sha256_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->buflen != 56) {
        tests_sha256_update(c, &zero, 1);
    }
    uint8_t len_be[8];
    for (int i = 0; i < 8; i++) {
        len_be[i] = (uint8_t)(bitlen >> (56 - 8 * i));
    }
    tests_sha256_update(c, len_be, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(c->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->state[i]);
    }
}

static inline void tests_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    tests_sha256_ctx_t c;
    tests_sha256_init(&c);
    tests_sha256_update(&c, data, len);
    tests_sha256_final(&c, out);
}

/** H(a || b)（b 可为空），HMAC 构造用。 */
static inline void tests_sha256_concat(const uint8_t *a, size_t alen,
                                       const uint8_t *b, size_t blen, uint8_t out[32]) {
    tests_sha256_ctx_t c;
    tests_sha256_init(&c);
    tests_sha256_update(&c, a, alen);
    if (b != NULL && blen > 0) {
        tests_sha256_update(&c, b, blen);
    }
    tests_sha256_final(&c, out);
}

/** 标准 HMAC-SHA256（RFC 2104）。 */
static inline void tests_hmac_sha256(const uint8_t *key, size_t key_len,
                                     const uint8_t *msg, size_t msg_len,
                                     uint8_t out[32]) {
    uint8_t k[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    uint8_t inner[32];
    memset(k, 0, sizeof k);
    if (key_len > 64) {
        tests_sha256(key, key_len, k);
    } else if (key_len > 0) {
        memcpy(k, key, key_len);
    }
    for (size_t i = 0; i < 64; i++) {
        ipad[i] = (uint8_t)(k[i] ^ 0x36);
        opad[i] = (uint8_t)(k[i] ^ 0x5c);
    }
    tests_sha256_concat(ipad, sizeof ipad, msg, msg_len, inner);
    tests_sha256_concat(opad, sizeof opad, inner, sizeof inner, out);
}

/* === 十六进制/缓冲区小工具 === */

static inline void tests_to_hex(const uint8_t *data, size_t len, char *out) {
    static const char *d = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = d[data[i] >> 4];
        out[i * 2 + 1] = d[data[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

static inline int tests_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/** 解析 hex 字符串（长度必须恰好是 len*2）。 */
static inline int tests_from_hex(const char *hex, uint8_t *out, size_t len) {
    if (strlen(hex) != len * 2) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        int hi = tests_hex_nibble(hex[i * 2]);
        int lo = tests_hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

#endif /* EHOME_BLE_TEST_CRYPTO_H */
