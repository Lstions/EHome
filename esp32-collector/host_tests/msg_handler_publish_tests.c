/* msg_handler_publish_tests.c —— R4.4：上行注入回调的唯一出口
 *
 * 直接 #include 真实 msg_handler.c，锁住：
 *   1. 未注入上行回调 ⇒ 如实失败（ESP_ERR_INVALID_STATE），不得假装成功；
 *   2. 注入回调成功 ⇒ 恰好调用一次并返回 ESP_OK；
 *   3. 注入回调失败 ⇒ 原样返回失败，不重试、不兜底（无第二条出口）；
 *   4. 空数据/空长度 ⇒ ESP_ERR_INVALID_ARG，不调用回调；
 *   5. msg_handler_publish() 走同一出口。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err) { (void)err; return "ESP_OK"; }
void esp_restart(void) { }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)1; }
int xSemaphoreTake(SemaphoreHandle_t sem, uint32_t ticks) { (void)sem; (void)ticks; return 1; }
int xSemaphoreGive(SemaphoreHandle_t sem) { (void)sem; return 1; }
void vSemaphoreDelete(SemaphoreHandle_t sem) { (void)sem; }

#include "../components/msg_handler/msg_handler.c"

static int s_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); s_failures++; } \
    } while (0)

/* === 注入的上行回调（被断言对象）=== */
static int s_send_calls = 0;
static size_t s_last_len = 0;
static esp_err_t s_send_result = ESP_OK;

static esp_err_t fake_uplink_send(const uint8_t *data, size_t len)
{
    (void)data;
    s_send_calls++;
    s_last_len = len;
    return s_send_result;
}

/* === msg_handler.c 引用到的其它 handler（本用例不测它们）=== */
void handler_hello_process_ack(frame_decoder_t *d) { (void)d; }
void handler_hello_process_ping(frame_decoder_t *d) { (void)d; }
void handler_config_process_manifest(frame_decoder_t *d) { (void)d; }
void handler_config_process_query(frame_decoder_t *d) { (void)d; }
void handler_config_process_query_resources(frame_decoder_t *d) { (void)d; }
void handler_writecmd_process(frame_decoder_t *d) { (void)d; }
void handler_writecmd_process_scan(frame_decoder_t *d) { (void)d; }
void handler_writecmd_process_query(frame_decoder_t *d) { (void)d; }
void handler_data_process_ota(frame_decoder_t *d) { (void)d; }
void handler_channel_cmd_v2_process(frame_decoder_t *d) { (void)d; }
void handler_periph_process(frame_decoder_t *d) { (void)d; }
void handler_diag_process_ack(frame_decoder_t *d) { (void)d; }
void on_query_resources_received(const char *request_id) { (void)request_id; }
void on_write_cmd_received(uint32_t a, uint32_t b, const uint8_t *c, size_t d,
                           uint32_t e, uint32_t f, uint32_t g)
{ (void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g; }
void on_scan_req_received(const char *a, uint32_t b) { (void)a; (void)b; }
void on_adc_read_received(uint32_t a, uint32_t b) { (void)a; (void)b; }
void on_dma_selftest_received(uint32_t a) { (void)a; }
void on_modbus_scan_req_received(const char *a, uint32_t b, uint32_t c, uint32_t d)
{ (void)a;(void)b;(void)c;(void)d; }
const char *channel_cmd_v2_current_boot_id(void) { return "boot"; }
uint64_t channel_cmd_v2_current_time_ms(void) { return 0; }
bool on_channel_cmd_v2_received(const struct channel_cmd_v2 *c, uint8_t s) { (void)c; (void)s; return false; }
bool ehome_mem_can_start(size_t n) { (void)n; return true; }

static void reset_all(void)
{
    msg_handler_set_uplink_send(NULL);
    s_send_calls = 0;
    s_last_len = 0;
    s_send_result = ESP_OK;
}

static void test_no_callback_fails(void)
{
    reset_all();
    esp_err_t r = msg_handler_publish_checked((const uint8_t *)"frame", 5);
    CHECK(r == ESP_ERR_INVALID_STATE);
    CHECK(s_send_calls == 0);
}

static void test_callback_success_once(void)
{
    reset_all();
    msg_handler_set_uplink_send(fake_uplink_send);
    esp_err_t r = msg_handler_publish_checked((const uint8_t *)"frame", 5);
    CHECK(r == ESP_OK);
    CHECK(s_send_calls == 1);
    CHECK(s_last_len == 5);
}

static void test_callback_failure_passthrough_no_retry(void)
{
    reset_all();
    msg_handler_set_uplink_send(fake_uplink_send);
    s_send_result = ESP_ERR_TIMEOUT;
    esp_err_t r = msg_handler_publish_checked((const uint8_t *)"frame", 5);
    CHECK(r == ESP_ERR_TIMEOUT);
    CHECK(s_send_calls == 1);   /* 不得重试/兜底 */
}

static void test_bad_args_do_not_call(void)
{
    reset_all();
    msg_handler_set_uplink_send(fake_uplink_send);
    CHECK(msg_handler_publish_checked(NULL, 5) == ESP_ERR_INVALID_ARG);
    CHECK(msg_handler_publish_checked((const uint8_t *)"frame", 0) == ESP_ERR_INVALID_ARG);
    CHECK(s_send_calls == 0);
}

static void test_publish_wrapper_uses_same_path(void)
{
    reset_all();
    msg_handler_set_uplink_send(fake_uplink_send);
    msg_handler_publish((const uint8_t *)"abc", 3);
    CHECK(s_send_calls == 1);
    CHECK(s_last_len == 3);
}

int main(void)
{
    test_no_callback_fails();
    test_callback_success_once();
    test_callback_failure_passthrough_no_retry();
    test_bad_args_do_not_call();
    test_publish_wrapper_uses_same_path();
    if (s_failures) { printf("msg_handler_publish_tests: %d FAILURE(S)\n", s_failures); return 1; }
    printf("msg_handler_publish_tests: all checks passed\n");
    return 0;
}
