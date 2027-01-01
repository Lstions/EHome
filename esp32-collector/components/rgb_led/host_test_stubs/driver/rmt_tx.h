/* 宿主测试专用 RMT TX 桩头（仅 housekeeping_tests 的 include 路径引用）。 */
#ifndef EHOME_RGB_LED_HOST_RMT_TX_H
#define EHOME_RGB_LED_HOST_RMT_TX_H

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef void *rmt_channel_handle_t;
typedef void *rmt_encoder_handle_t;

#define RMT_CLK_SRC_DEFAULT 0

typedef struct {
    int gpio_num;
    int clk_src;
    uint32_t resolution_hz;
    int mem_block_symbols;
    int trans_queue_depth;
} rmt_tx_channel_config_t;

typedef struct {
    struct {
        int level0;
        uint32_t duration0;
        int level1;
        uint32_t duration1;
    } bit0;
    struct {
        int level0;
        uint32_t duration0;
        int level1;
        uint32_t duration1;
    } bit1;
    struct {
        int msb_first;
    } flags;
} rmt_bytes_encoder_config_t;

typedef struct {
    int loop_count;
} rmt_transmit_config_t;

esp_err_t rmt_new_tx_channel(const rmt_tx_channel_config_t *config,
                             rmt_channel_handle_t *ret_chan);
esp_err_t rmt_new_bytes_encoder(const rmt_bytes_encoder_config_t *config,
                                rmt_encoder_handle_t *ret_encoder);
esp_err_t rmt_enable(rmt_channel_handle_t chan);
esp_err_t rmt_transmit(rmt_channel_handle_t chan, rmt_encoder_handle_t encoder,
                       const void *payload, size_t payload_bytes,
                       const rmt_transmit_config_t *config);
esp_err_t rmt_tx_wait_all_done(rmt_channel_handle_t chan, int timeout_ms);

#endif
