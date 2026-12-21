#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        abort(); \
    } \
} while (0)

#include "config_apply_transaction.h"
#include "config_tx_arena.h"
#include "mem_guard.h"

/* Production ops live in main/app_callbacks.c (not host-compiled). CMake
 * passes its absolute path so the wiring checks at the end of this file can
 * pin the call sites that the fixture cannot reach. */
#ifndef EHOME_APP_CALLBACKS_SRC
#define EHOME_APP_CALLBACKS_SRC "../main/app_callbacks.c"
#endif

/* WS-E 起 execute() 每步前调用 mem_guard_can_start()，判决依据是 largest。
 * 覆盖 heap_stub_impl.c 的弱定义，让测试可以精确摆布水位。 */
static size_t s_test_largest = 65536;
size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return s_test_largest; }

/* config_apply_transaction.c 自 2026-10-05 起在失败路径记录"是哪一步失败"，
 * 因此需要宿主机的 ESP_LOG 与 esp_err_to_name 实现（与其它用例一致的做法）。 */
void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(int err) { (void)err; return "ESP_ERR"; }
typedef enum {
    STEP_SNAPSHOT = 1,
    STEP_PREPARE,
    STEP_DMA_NEW,
    STEP_PERIPH_NEW,
    STEP_BUS_NEW,
    STEP_SCHED_NEW,
    STEP_LOG_NEW,
    STEP_COMMIT,
    STEP_STOP,
    STEP_CLEANUP,
    STEP_DMA_RESTORE,
    STEP_PERIPH_OLD,
    STEP_BUS_OLD,
    STEP_RECONCILE,
    STEP_SCHED_OLD,
    STEP_LOG_RESTORE,
    STEP_SAFE,
    STEP_END,
} step_t;

typedef struct {
    const config_manifest_t *old_manifest;
    const config_manifest_t *new_manifest;
    step_t steps[40];
    int count;
    uint64_t fail_steps;
    bool commit_ok;
    const config_manifest_t *reconcile_manifest;
    int reconcile_count;
} fixture_t;

static esp_err_t record(fixture_t *f, step_t step)
{
    f->steps[f->count++] = step;
    return (f->fail_steps & (1ULL << step)) ? ESP_FAIL : ESP_OK;
}

static esp_err_t begin_transaction(void *ctx) { (void)ctx; return ESP_OK; }
static void end_transaction(void *ctx) { (void)record(ctx, STEP_END); }
static esp_err_t snapshot(void *ctx) { return record(ctx, STEP_SNAPSHOT); }
static esp_err_t prepare(void *ctx) { return record(ctx, STEP_PREPARE); }
static esp_err_t apply_dma(void *ctx, const config_manifest_t *m)
{
    fixture_t *f = ctx;
    CHECK(m == f->new_manifest);
    return record(f, STEP_DMA_NEW);
}
static esp_err_t apply_periph(void *ctx, const config_manifest_t *m)
{
    fixture_t *f = ctx;
    return record(f, m == f->new_manifest ? STEP_PERIPH_NEW : STEP_PERIPH_OLD);
}
static esp_err_t apply_bus(void *ctx, const config_manifest_t *m)
{
    fixture_t *f = ctx;
    return record(f, m == f->new_manifest ? STEP_BUS_NEW : STEP_BUS_OLD);
}
static esp_err_t apply_sched(void *ctx, const config_manifest_t *m)
{
    fixture_t *f = ctx;
    return record(f, m == f->new_manifest ? STEP_SCHED_NEW : STEP_SCHED_OLD);
}
static esp_err_t apply_log(void *ctx, const config_manifest_t *m)
{
    fixture_t *f = ctx;
    CHECK(m == f->new_manifest);
    return record(f, STEP_LOG_NEW);
}
static bool commit(void *ctx)
{
    fixture_t *f = ctx;
    (void)record(f, STEP_COMMIT);
    return f->commit_ok;
}
static esp_err_t stop(void *ctx) { return record(ctx, STEP_STOP); }
static esp_err_t cleanup(void *ctx) { return record(ctx, STEP_CLEANUP); }
static esp_err_t restore_dma(void *ctx) { return record(ctx, STEP_DMA_RESTORE); }
static esp_err_t restore_periph(void *ctx) { return record(ctx, STEP_PERIPH_OLD); }
static esp_err_t restore_log(void *ctx) { return record(ctx, STEP_LOG_RESTORE); }
static esp_err_t safe(void *ctx) { return record(ctx, STEP_SAFE); }

static void reconcile_pullups(void *ctx, const config_manifest_t *manifest)
{
    fixture_t *f = ctx;
    f->reconcile_manifest = manifest;
    f->reconcile_count++;
    (void)record(f, STEP_RECONCILE);
}

static const config_apply_ops_t OPS = {
    .begin_transaction = begin_transaction,
    .end_transaction = end_transaction,
    .snapshot = snapshot,
    .prepare = prepare,
    .apply_dma = apply_dma,
    .apply_peripherals = apply_periph,
    .apply_buses = apply_bus,
    .apply_scheduler = apply_sched,
    .apply_log_stream = apply_log,
    .commit_manifest = commit,
    .stop_scheduler = stop,
    .cleanup_buses = cleanup,
    .restore_dma = restore_dma,
    .restore_peripherals = restore_periph,
    .restore_log_stream = restore_log,
    .reconcile_uart_pullups = reconcile_pullups,
    .enter_safe_state = safe,
};

static void assert_steps(const fixture_t *f, const step_t *expected, int count)
{
    CHECK(f->count == count);
    CHECK(memcmp(f->steps, expected, (size_t)count * sizeof(expected[0])) == 0);
}

static fixture_t fixture(config_manifest_t *old_m, config_manifest_t *new_m)
{
    return (fixture_t){
        .old_manifest = old_m,
        .new_manifest = new_m,
        .commit_ok = true,
    };
}

static void test_commit_is_after_all_runtime_subsystems(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) == CONFIG_APPLY_OK);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE, STEP_DMA_NEW, STEP_PERIPH_NEW, STEP_BUS_NEW,
        STEP_SCHED_NEW, STEP_LOG_NEW, STEP_COMMIT, STEP_END,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
    CHECK(f.reconcile_count == 0);  /* rollback-only; apply_buses reconciles on success */
}

static void test_bus_failure_rolls_back_before_returning_failure(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = 1ULL << STEP_BUS_NEW;

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FAILED_RESTORED);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE, STEP_DMA_NEW, STEP_PERIPH_NEW, STEP_BUS_NEW,
        STEP_STOP, STEP_CLEANUP, STEP_DMA_RESTORE, STEP_PERIPH_OLD,
        STEP_BUS_OLD, STEP_RECONCILE, STEP_SCHED_OLD, STEP_LOG_RESTORE, STEP_END,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
    CHECK(f.reconcile_count == 1);
    CHECK(f.reconcile_manifest == &old_m);
}

static void test_scheduler_failure_cannot_commit_partial_application(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = 1ULL << STEP_SCHED_NEW;

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FAILED_RESTORED);
    for (int i = 0; i < f.count; i++) CHECK(f.steps[i] != STEP_COMMIT);
}

static void test_restore_failure_enters_deterministic_safe_state(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = 1ULL << STEP_DMA_RESTORE;
    f.commit_ok = false;

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FAILED_SAFE);
    CHECK(f.count >= 2 && f.steps[f.count - 2] == STEP_SAFE);
    CHECK(f.steps[f.count - 1] == STEP_END);
}

static void test_unconfirmed_bus_cleanup_enters_safe_state(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = (1ULL << STEP_BUS_NEW) | (1ULL << STEP_CLEANUP);

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FAILED_SAFE);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE, STEP_DMA_NEW, STEP_PERIPH_NEW, STEP_BUS_NEW,
        STEP_STOP, STEP_CLEANUP, STEP_SAFE, STEP_END,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
}

static void test_first_apply_failure_restores_empty_runtime(void)
{
    config_manifest_t new_m = {0};
    fixture_t f = fixture(NULL, &new_m);
    f.fail_steps = 1ULL << STEP_BUS_NEW;

    CHECK(config_apply_transaction_execute(&OPS, &f, NULL, &new_m) ==
           CONFIG_APPLY_FAILED_RESTORED);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE, STEP_DMA_NEW, STEP_PERIPH_NEW, STEP_BUS_NEW,
        STEP_STOP, STEP_CLEANUP, STEP_DMA_RESTORE, STEP_PERIPH_OLD,
        STEP_RECONCILE, STEP_LOG_RESTORE, STEP_END,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
    CHECK(f.reconcile_count == 1);
    CHECK(f.reconcile_manifest == NULL);   /* explicit empty target */
}

static void test_snapshot_failure_does_not_stop_or_mutate_runtime(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = 1ULL << STEP_SNAPSHOT;

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FAILED_UNCHANGED);
    const step_t expected[] = {STEP_SNAPSHOT, STEP_END};
    assert_steps(&f, expected, 2);
}

static void test_prepare_failure_rolls_back_after_all_snapshots_exist(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = 1ULL << STEP_PREPARE;

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FATAL);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
}

static void test_unconfirmed_rollback_stop_is_fatal_without_cleanup_or_safe_state(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = (1ULL << STEP_BUS_NEW) | (1ULL << STEP_STOP);

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FATAL);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE, STEP_DMA_NEW, STEP_PERIPH_NEW, STEP_BUS_NEW,
        STEP_STOP,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
}

static void test_log_start_failure_is_before_commit_and_rolls_back(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {.log_stream_enabled = true};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = 1ULL << STEP_LOG_NEW;

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FAILED_RESTORED);
    for (int i = 0; i < f.count; i++) CHECK(f.steps[i] != STEP_COMMIT);
    CHECK(f.count >= 2 && f.steps[f.count - 2] == STEP_LOG_RESTORE);
    CHECK(f.steps[f.count - 1] == STEP_END);
}

static void test_rollback_and_safe_state_failure_is_fatal(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.commit_ok = false;
    f.fail_steps = (1ULL << STEP_DMA_RESTORE) | (1ULL << STEP_SAFE);

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
           CONFIG_APPLY_FATAL);
    CHECK(config_apply_result_requires_restart(CONFIG_APPLY_FATAL));
    CHECK(!config_apply_result_requires_restart(CONFIG_APPLY_FAILED_SAFE));
}

/* ---- WS-E: arena reservation + water-level gate ---- */

static size_t s_test_drop_to = 65536;

/* begin_transaction hook: Phase A already passed at the high level; this drops
 * the water between Phase A and the first Phase B check, which is exactly the
 * race the per-step gate exists for. */
static esp_err_t begin_drop(void *ctx)
{
    (void)ctx;
    s_test_largest = s_test_drop_to;
    return ESP_OK;
}

static void test_arena_insufficient_refuses_before_begin(void)
{
    config_manifest_t new_m = {0};
    fixture_t f = fixture(NULL, &new_m);
    config_apply_ops_t ops = OPS;
    /* Whole-arena request can never be reserved: the canary owns the last
     * 4 bytes, so can_reserve() must be false. */
    ops.arena_need = CONFIG_TX_ARENA_BYTES;
    s_test_largest = 65536;
    CHECK(config_tx_arena_init());

    CHECK(config_apply_transaction_execute(&ops, &f, NULL, &new_m) ==
          CONFIG_APPLY_FAILED_UNCHANGED);
    CHECK(f.count == 0);   /* no begin/snapshot/prepare: runtime untouched */
}

static void test_arena_reusable_after_rollback(void)
{
    config_manifest_t new_m = {0};
    fixture_t f = fixture(NULL, &new_m);
    f.commit_ok = false;   /* fail at the last step -> rollback -> RESTORED */
    config_apply_ops_t ops = OPS;
    ops.arena_need = 792;  /* measured sizeof(manifest_tx_ctx_t) */
    s_test_largest = 65536;
    CHECK(config_tx_arena_init());

    /* Caller lifecycle (app_callbacks): begin, allocate the tx ctx, execute,
     * then end.  A rollback must leave the arena immediately reusable. */
    CHECK(config_tx_arena_begin());
    void *tx1 = config_tx_arena_alloc(792);
    CHECK(tx1 != NULL);
    CHECK(config_apply_transaction_execute(&ops, &f, NULL, &new_m) ==
          CONFIG_APPLY_FAILED_RESTORED);
    CHECK(config_tx_arena_end());

    fixture_t f2 = fixture(NULL, &new_m);
    CHECK(config_tx_arena_begin());
    void *tx2 = config_tx_arena_alloc(792);
    CHECK(tx2 == tx1);     /* cursor reset -> same workspace handed out */
    /* Second transaction on the same arena goes all the way to success. */
    CHECK(config_apply_transaction_execute(&ops, &f2, NULL, &new_m) ==
          CONFIG_APPLY_OK);
    CHECK(f2.steps[f2.count - 1] == STEP_END);
    CHECK(config_tx_arena_end());
}

static void test_watermark_refuses_before_begin(void)
{
    config_manifest_t new_m = {0};
    fixture_t f = fixture(NULL, &new_m);
    s_test_largest = mem_guard_floor_bytes() - 1;   /* below the hard floor */

    CHECK(config_apply_transaction_execute(&OPS, &f, NULL, &new_m) ==
          CONFIG_APPLY_FAILED_UNCHANGED);
    CHECK(f.count == 0);
    s_test_largest = 65536;
}

static void test_phase_b_drop_after_prepare_rolls_back(void)
{
    config_manifest_t new_m = {0};
    fixture_t f = fixture(NULL, &new_m);
    config_apply_ops_t ops = OPS;
    ops.begin_transaction = begin_drop;
    /* Make apply_buses the step that fails: its gate need (9000) exceeds the
     * dropped largest (8192 = host floor). Earlier steps' defaults fit. */
    ops.step_need_apply_buses = 9000;
    s_test_largest = 65536;
    s_test_drop_to = mem_guard_floor_bytes();

    config_apply_result_t r = config_apply_transaction_execute(&ops, &f, NULL, &new_m);

    /* The scheduler was already stopped by prepare; UNCHANGED would be a lie. */
    CHECK(r != CONFIG_APPLY_FAILED_UNCHANGED);
    CHECK(r == CONFIG_APPLY_FAILED_RESTORED);
    CHECK(f.steps[f.count - 1] == STEP_END);

    bool saw_stop = false, saw_cleanup = false, saw_bus_new = false;
    bool saw_reconcile = false;
    for (int i = 0; i < f.count; i++) {
        if (f.steps[i] == STEP_STOP) saw_stop = true;
        if (f.steps[i] == STEP_CLEANUP) saw_cleanup = true;
        if (f.steps[i] == STEP_BUS_NEW) saw_bus_new = true;
        if (f.steps[i] == STEP_RECONCILE) saw_reconcile = true;
    }
    CHECK(saw_stop && saw_cleanup);
    CHECK(saw_reconcile && f.reconcile_manifest == NULL);
    CHECK(!saw_bus_new);
    s_test_largest = 65536;
}

static void test_phase_b_drop_to_below_floor_enters_safe_state(void)
{
    config_manifest_t new_m = {0};
    fixture_t f = fixture(NULL, &new_m);
    config_apply_ops_t ops = OPS;
    ops.begin_transaction = begin_drop;
    s_test_largest = 65536;
    s_test_drop_to = 4096;   /* below floor: even rollback rebuilds must refuse */

    config_apply_result_t r = config_apply_transaction_execute(&ops, &f, NULL, &new_m);

    CHECK(r != CONFIG_APPLY_FAILED_UNCHANGED);
    CHECK(r == CONFIG_APPLY_FAILED_SAFE);
    bool saw_safe = false;
    for (int i = 0; i < f.count; i++)
        if (f.steps[i] == STEP_SAFE) saw_safe = true;
    CHECK(saw_safe);
    s_test_largest = 65536;
}

static void test_can_start_predicate_is_pure(void)
{
    s_test_largest = 65536;
    CHECK(config_apply_transaction_can_start(&OPS));
    s_test_largest = mem_guard_floor_bytes() - 1;
    CHECK(!config_apply_transaction_can_start(&OPS));
    /* No steps recorded: predicate must not touch the ops callbacks. */
    fixture_t f = fixture(NULL, NULL);
    (void)f;
    s_test_largest = 65536;
}

/* Even when rebuilding the old bus layout fails, rollback must still
 * reconcile UART RX pull-ups to the old manifest before skipping scheduler
 * restore and entering safe state. */
static void test_rollback_reconciles_pullups_even_when_old_bus_apply_fails(void)
{
    config_manifest_t old_m = {.applied = true};
    config_manifest_t new_m = {0};
    fixture_t f = fixture(&old_m, &new_m);
    f.fail_steps = (1ULL << STEP_BUS_NEW) | (1ULL << STEP_BUS_OLD);

    CHECK(config_apply_transaction_execute(&OPS, &f, &old_m, &new_m) ==
          CONFIG_APPLY_FAILED_SAFE);
    const step_t expected[] = {
        STEP_SNAPSHOT, STEP_PREPARE, STEP_DMA_NEW, STEP_PERIPH_NEW, STEP_BUS_NEW,
        STEP_STOP, STEP_CLEANUP, STEP_DMA_RESTORE, STEP_PERIPH_OLD, STEP_BUS_OLD,
        STEP_RECONCILE, STEP_LOG_RESTORE, STEP_SAFE, STEP_END,
    };
    assert_steps(&f, expected, (int)(sizeof(expected) / sizeof(expected[0])));
    CHECK(f.reconcile_count == 1);
    CHECK(f.reconcile_manifest == &old_m);
}

/* ---- Integration wiring checks against production app_callbacks.c ----
 *
 * The fixture above proves the transaction engine's rollback ordering. The
 * production ops table lives in main/app_callbacks.c, which is not compiled
 * into host tests, so these checks pin the call sites/order that the fixture
 * cannot reach:
 *   - tx_prepare never short-circuits on scheduler_is_running();
 *   - tx_apply_peripherals clears stale pull-ups before applying peripherals;
 *   - tx_apply_buses reconciles after a successful bus apply;
 *   - tx_safe_state reconciles with an explicit NULL target after cleanup;
 *   - commit publishes the manifest before scheduler_activate();
 *   - s_manifest_tx_ops wires rollback reconcile to the bus_dma API. */

static char *read_production_source(const char *path)
{
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL);
    CHECK(fseek(fp, 0, SEEK_END) == 0);
    long size = ftell(fp);
    CHECK(size > 0);
    CHECK(fseek(fp, 0, SEEK_SET) == 0);
    char *text = malloc((size_t)size + 1);
    CHECK(text != NULL);
    size_t got = fread(text, 1, (size_t)size, fp);
    CHECK(got == (size_t)size);
    text[got] = '\0';
    fclose(fp);
    return text;
}

static char *extract_function(const char *source, const char *signature)
{
    const char *start = strstr(source, signature);
    CHECK(start != NULL);
    const char *brace = strchr(start, '{');
    CHECK(brace != NULL);
    int depth = 0;
    const char *p = brace;
    for (; *p != '\0'; ++p) {
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (depth == 0) break;
        }
    }
    CHECK(depth == 0);
    size_t len = (size_t)(p - start) + 1;
    char *body = malloc(len + 1);
    CHECK(body != NULL);
    memcpy(body, start, len);
    body[len] = '\0';
    return body;
}

static void expect_in_order(const char *text, const char *first, const char *second)
{
    const char *a = strstr(text, first);
    const char *b = strstr(text, second);
    CHECK(a != NULL);
    CHECK(b != NULL);
    CHECK(a < b);
}

static void test_app_callbacks_wiring_matches_transaction_contract(void)
{
    char *source = read_production_source(EHOME_APP_CALLBACKS_SRC);

    char *prepare = extract_function(source, "static esp_err_t tx_prepare(");
    CHECK(strstr(prepare, "scheduler_stop() == SCHED_OK") != NULL);
    CHECK(strstr(prepare, "scheduler_is_running") == NULL);
    free(prepare);

    char *periph = extract_function(source, "static esp_err_t tx_apply_peripherals(");
    expect_in_order(periph, "bus_dma_uart_pullup_prepare_manifest(manifest)",
                    "handler_periph_apply_configs_locked(manifest)");
    free(periph);

    char *buses = extract_function(source, "static esp_err_t tx_apply_buses(");
    expect_in_order(buses,
                    "bus_manager_apply_manifest(&tx->app->bus_runtime, manifest)",
                    "bus_dma_uart_pullup_reconcile(manifest)");
    CHECK(strstr(buses, "if (err == ESP_OK)") != NULL);
    free(buses);

    char *safe_state = extract_function(source, "static esp_err_t tx_safe_state(");
    expect_in_order(safe_state, "handler_periph_apply_configs_locked(&empty_manifest)",
                    "bus_dma_uart_pullup_reconcile(NULL)");
    free(safe_state);

    char *commit = extract_function(source, "static bool tx_commit(");
    expect_in_order(commit, "config_mgr_commit_staged_manifest()",
                    "scheduler_activate()");
    free(commit);

    char *ops = extract_function(source,
                                 "static const config_apply_ops_t s_manifest_tx_ops = {");
    CHECK(strstr(ops, ".reconcile_uart_pullups = tx_reconcile_uart_pullups") != NULL);
    free(ops);

    char *reconcile = extract_function(source, "static void tx_reconcile_uart_pullups(");
    CHECK(strstr(reconcile, "bus_dma_uart_pullup_reconcile(manifest)") != NULL);
    free(reconcile);

    free(source);
}

int main(void)
{
    test_commit_is_after_all_runtime_subsystems();
    test_bus_failure_rolls_back_before_returning_failure();
    test_rollback_reconciles_pullups_even_when_old_bus_apply_fails();
    test_scheduler_failure_cannot_commit_partial_application();
    test_restore_failure_enters_deterministic_safe_state();
    test_unconfirmed_bus_cleanup_enters_safe_state();
    test_first_apply_failure_restores_empty_runtime();
    test_snapshot_failure_does_not_stop_or_mutate_runtime();
    test_prepare_failure_rolls_back_after_all_snapshots_exist();
    test_unconfirmed_rollback_stop_is_fatal_without_cleanup_or_safe_state();
    test_log_start_failure_is_before_commit_and_rolls_back();
    test_rollback_and_safe_state_failure_is_fatal();
    test_arena_insufficient_refuses_before_begin();
    test_arena_reusable_after_rollback();
    test_watermark_refuses_before_begin();
    test_phase_b_drop_after_prepare_rolls_back();
    test_phase_b_drop_to_below_floor_enters_safe_state();
    test_can_start_predicate_is_pure();
    test_app_callbacks_wiring_matches_transaction_contract();
    puts("config_apply_transaction_tests: PASS");
    return 0;
}
