/*
 * ota_cmd_mailbox_tests.c -- OTA 常驻任务单槽命令邮箱的宿主测试
 *
 * 覆盖：取件即清槽、失败后快速重试复用空槽、并发取件只有一个赢家。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "ota.h"
#include "ota_cmd_mailbox.h"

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

static ota_cmd_t *make_mail_cmd(const char *id)
{
    ota_cmd_t *cmd = (ota_cmd_t *)calloc(1, sizeof(*cmd));
    if (cmd != NULL) snprintf(cmd->ota_id, sizeof(cmd->ota_id), "%s", id);
    return cmd;
}

static void test_cmd_mailbox_single_slot_and_fast_retry(void)
{
    ota_cmd_mailbox_t mailbox = NULL;
    ota_cmd_t *first = make_mail_cmd("first");
    CHECK(first != NULL, "alloc first command");
    if (first == NULL) return;

    ota_cmd_mailbox_put(&mailbox, first);
    ota_cmd_t *taken = ota_cmd_mailbox_take(&mailbox);
    CHECK(taken == first, "take returns the queued command");
    CHECK(ota_cmd_mailbox_take(&mailbox) == NULL,
          "worker clears the slot before running the command");
    free(taken);

    /* Failure path frees the command and only then clears s_upgrading; a fast
     * retry writes the now-empty slot and reuses the same mailbox. */
    ota_cmd_t *second = make_mail_cmd("second");
    CHECK(second != NULL, "alloc retry command");
    if (second == NULL) return;
    ota_cmd_mailbox_put(&mailbox, second);
    CHECK(ota_cmd_mailbox_take(&mailbox) == second,
          "fast retry takes the new command from the same slot");
    CHECK(ota_cmd_mailbox_take(&mailbox) == NULL, "slot is empty after take");
    free(second);
}

typedef struct {
    ota_cmd_mailbox_t *mailbox;
    ota_cmd_t *got;
    pthread_barrier_t *barrier;
} mailbox_take_arg_t;

static void *mailbox_take_thread(void *arg)
{
    mailbox_take_arg_t *ctx = (mailbox_take_arg_t *)arg;
    (void)pthread_barrier_wait(ctx->barrier);
    ctx->got = ota_cmd_mailbox_take(ctx->mailbox);
    return NULL;
}

static void test_cmd_mailbox_concurrent_take_has_one_winner(void)
{
    ota_cmd_mailbox_t mailbox = NULL;
    ota_cmd_t *cmd = make_mail_cmd("race");
    CHECK(cmd != NULL, "alloc race command");
    if (cmd == NULL) return;

    pthread_barrier_t barrier;
    CHECK(pthread_barrier_init(&barrier, NULL, 3) == 0, "barrier init");
    mailbox_take_arg_t a = { .mailbox = &mailbox, .got = NULL, .barrier = &barrier };
    mailbox_take_arg_t b = { .mailbox = &mailbox, .got = NULL, .barrier = &barrier };
    ota_cmd_mailbox_put(&mailbox, cmd);

    pthread_t ta, tb;
    bool created = pthread_create(&ta, NULL, mailbox_take_thread, &a) == 0 &&
                   pthread_create(&tb, NULL, mailbox_take_thread, &b) == 0;
    CHECK(created, "consumer threads created");
    if (created) {
        (void)pthread_barrier_wait(&barrier);
        (void)pthread_join(ta, NULL);
        (void)pthread_join(tb, NULL);
        CHECK((a.got == cmd) != (b.got == cmd),
              "exactly one consumer takes the command");
        CHECK(a.got == NULL || b.got == NULL,
              "the losing consumer observes an empty slot");
    }
    free(cmd);
    (void)pthread_barrier_destroy(&barrier);
}

int main(void)
{
    test_cmd_mailbox_single_slot_and_fast_retry();
    test_cmd_mailbox_concurrent_take_has_one_winner();
    if (g_failures != 0) {
        printf("ota_cmd_mailbox_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("ota_cmd_mailbox_tests: ALL PASS\n");
    return 0;
}
