/* session_transport_rebind_tests.c —— task-13：会话重建后 transport 跟随新 session
 *
 * 真机故障：CERT_PUSH 证书重载 / SET_LINK_CFG 改端口触发 device_link 安全点
 * session_destroy(old)+session_create(new) 后，main 启动时创建的 session_transport
 * 仍持有已释放的旧 session 指针 -> StatusReport 广播失败（No transport connected），
 * 后端节点 offline 至重启。
 *
 * 本用例直接编译**真实 IDF 胶水段**（不定义 SESSION_TRANSPORT_HOST_TEST），
 * 用假的 session（可注入阻塞 send）与真实 transport.c 验证：
 *   1. rebind 后 is_connected/send 走新 session；旧 session 可安全销毁（无 UAF）；
 *   2. rebind(NULL) 先解绑再 destroy：解绑期间不触碰旧指针，send 返回 NOT_READY；
 *   3. SET_LINK_CFG 与 CERT reload 两条重建路径（两次 detach->destroy->new->bind）；
 *   4. 正常断线重连（同一 session 状态流转）不需要 rebind；
 *   5. 并发：send 阻塞在旧 session 上时 rebind(NULL) 等待其退出；返回后才销毁旧
 *      session，全程无 UAF（poison 检测）。
 */
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "session_transport.h"
#include "transport.h"
#include "device_link_wiring.h"

static int s_failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d  ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); s_failures++; } \
} while (0)

/* ---- 假 session（session_t 在 session.h 中不透明，测试里给出定义）---- */
#define SESS_MAGIC 0x5E55A11Eu
struct session {
    uint32_t magic;
    session_state_t state;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    bool block_send;
    bool send_entered;
    bool release_send;
    int send_calls;
};

static volatile int s_uaf_touch = 0;

session_state_t session_state(const session_t *s)
{
    if (s == NULL || s->magic != SESS_MAGIC) {
        __atomic_fetch_add(&s_uaf_touch, 1, __ATOMIC_RELAXED);
        return SESSION_DOWN;
    }
    return s->state;
}

link_result_t session_send(session_t *s, const uint8_t *frame, size_t len,
                           size_t *progress)
{
    (void)frame;
    if (s == NULL || s->magic != SESS_MAGIC) {
        __atomic_fetch_add(&s_uaf_touch, 1, __ATOMIC_RELAXED);
        return LINK_FATAL;
    }
    pthread_mutex_lock(&s->mtx);
    s->send_calls++;
    s->send_entered = true;
    pthread_cond_broadcast(&s->cv);
    while (s->block_send && !s->release_send) {
        pthread_cond_wait(&s->cv, &s->mtx);
    }
    bool valid = (s->magic == SESS_MAGIC);
    pthread_mutex_unlock(&s->mtx);
    if (!valid) {
        __atomic_fetch_add(&s_uaf_touch, 1, __ATOMIC_RELAXED);
        return LINK_FATAL;
    }
    if (progress != NULL) *progress = len;
    return LINK_SENT_FULL;
}

/* 生产成帧函数的宿主替身（session_transport.c 只依赖它的符号）。 */
int devlink_encode_frame(uint8_t *out, size_t cap, const uint8_t *payload,
                         size_t payload_len, uint32_t seq, size_t *out_len)
{
    (void)seq;
    if (out == NULL || out_len == NULL || payload == NULL || payload_len == 0)
        return DEVLINK_FRAME_ERR_BAD_ARG;
    size_t total = 12u + payload_len;
    if (cap < total) return DEVLINK_FRAME_ERR_CAP;
    memset(out, 0, 12);
    out[0] = 0x45; out[1] = 0x48; out[2] = 0x30;
    memcpy(out + 12, payload, payload_len);
    *out_len = total;
    return DEVLINK_FRAME_OK;
}

void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag; (void)format;
}

static session_t *sess_new(session_state_t st)
{
    session_t *s = (session_t *)calloc(1, sizeof(*s));
    if (s == NULL) { printf("calloc failed\n"); exit(2); }
    s->magic = SESS_MAGIC;
    s->state = st;
    pthread_mutex_init(&s->mtx, NULL);
    pthread_cond_init(&s->cv, NULL);
    return s;
}

static void sess_destroy(session_t *s)
{
    if (s == NULL) return;
    s->magic = 0;          /* poison：之后任何访问都会被 s_uaf_touch 记到 */
    s->state = SESSION_DOWN;
}

static void sess_free(session_t *s)
{
    if (s == NULL) return;
    pthread_mutex_destroy(&s->mtx);
    pthread_cond_destroy(&s->cv);
    free(s);
}

static int sess_send_calls(session_t *s)
{
    pthread_mutex_lock(&s->mtx);
    int n = s->send_calls;
    pthread_mutex_unlock(&s->mtx);
    return n;
}

static int send_probe(transport_t *t)
{
    static const uint8_t payload[3] = { 0x10, 0x01, 0x00 };
    return (int)t->ops->send(t, payload, sizeof(payload));
}

static void reset_env(void)
{
    transport_manager_init();
    s_uaf_touch = 0;
}

/* 1) rebind 后 is_connected/send 跟随新 session；旧 session 可销毁。 */
static void test_rebind_follows_new_session(void)
{
    reset_env();
    session_t *a = sess_new(SESSION_READY);
    session_t *b = sess_new(SESSION_READY);
    transport_t *t = session_transport_create(a);
    CHECK(t != NULL, "create from A");
    CHECK(t->ops->is_connected(t), "A READY => connected");
    CHECK(send_probe(t) == 0, "send to A succeeds");
    CHECK(sess_send_calls(a) == 1, "A saw 1 send");

    session_transport_rebind(t, b);
    CHECK(t->ops->is_connected(t), "B READY => connected");
    CHECK(send_probe(t) == 0, "send to B succeeds");
    CHECK(sess_send_calls(b) == 1, "B saw 1 send");
    CHECK(sess_send_calls(a) == 1, "A not used after rebind");

    /* 旧会话销毁（poison）后 transport 仍只访问 B：无 UAF。 */
    sess_destroy(a);
    CHECK(t->ops->is_connected(t), "still connected via B after A destroyed");
    CHECK(send_probe(t) == 0, "send via B after A destroyed");
    CHECK(sess_send_calls(b) == 2, "B saw 2 sends");
    CHECK(s_uaf_touch == 0, "no access to destroyed A (uaf=%d)", s_uaf_touch);

    session_transport_destroy(t);
    sess_free(a); sess_free(b);
}

/* 2) 正常断线重连：同一 session 状态流转（WAIT/DOWN/BACKOFF/READY）无需 rebind。 */
static void test_normal_reconnect_same_session(void)
{
    reset_env();
    session_t *a = sess_new(SESSION_DOWN);
    transport_t *t = session_transport_create(a);
    CHECK(!t->ops->is_connected(t), "DOWN not connected");
    a->state = SESSION_WAIT_HANDSHAKE;
    CHECK(!t->ops->is_connected(t), "WAIT_HANDSHAKE not connected");
    a->state = SESSION_READY;
    CHECK(t->ops->is_connected(t), "READY connected");
    a->state = SESSION_BACKOFF;
    CHECK(!t->ops->is_connected(t), "BACKOFF not connected");
    a->state = SESSION_READY;
    CHECK(t->ops->is_connected(t), "reconnected same session is connected");
    CHECK(send_probe(t) == 0, "send after reconnect");
    CHECK(sess_send_calls(a) == 1, "A send count");
    CHECK(s_uaf_touch == 0, "no uaf");
    session_transport_destroy(t);
    sess_destroy(a); sess_free(a);
}

/* 3) 解绑 -> 销毁旧 -> 新会话：解绑期间不触碰旧指针/不广播空帧。 */
static void test_detach_before_destroy_no_empty_broadcast(void)
{
    reset_env();
    static const uint8_t frame[2] = { 0x04, 0x01 };
    session_t *a = sess_new(SESSION_READY);
    transport_t *t = session_transport_create(a);
    CHECK(t->ops->is_connected(t), "A connected");

    session_transport_rebind(t, NULL);
    CHECK(!t->ops->is_connected(t), "detached => not connected");
    CHECK(send_probe(t) != 0, "detached send returns error (not OK)");
    CHECK(sess_send_calls(a) == 0, "detached send must not touch A");
    CHECK(transport_broadcast(frame, sizeof(frame)) != ESP_OK,
          "broadcast with detached transport returns error");
    CHECK(sess_send_calls(a) == 0, "broadcast must not send on detached transport");

    sess_destroy(a);   /* 解绑返回后可安全销毁 */
    CHECK(!t->ops->is_connected(t), "destroyed old never touched");
    CHECK(send_probe(t) != 0, "send after destroy still error");
    CHECK(s_uaf_touch == 0, "no UAF after detach+destroy (uaf=%d)", s_uaf_touch);

    session_t *b = sess_new(SESSION_READY);
    session_transport_rebind(t, b);
    CHECK(t->ops->is_connected(t), "new session bound");
    CHECK(transport_broadcast(frame, sizeof(frame)) == ESP_OK,
          "broadcast reaches new session");
    CHECK(sess_send_calls(b) == 1, "B saw broadcast frame");
    CHECK(s_uaf_touch == 0, "no uaf at end");
    session_transport_destroy(t);
    sess_free(a); sess_free(b);
}

/* 4a) SET_LINK_CFG 路径：改端口触发重建（detach->destroy->new->bind）后上行恢复。 */
static void test_rebuild_path_set_link_cfg(void)
{
    reset_env();
    session_t *a = sess_new(SESSION_READY);
    transport_t *t = session_transport_create(a);
    CHECK(send_probe(t) == 0, "before rebuild: send via A");
    /* device_link_wiring 安全点：notify(NULL) -> destroy(old) -> create(new) -> notify(new) */
    session_transport_rebind(t, NULL);
    sess_destroy(a);
    session_t *b = sess_new(SESSION_READY);
    session_transport_rebind(t, b);
    CHECK(t->ops->is_connected(t), "after SET_LINK_CFG rebuild: connected via B");
    CHECK(send_probe(t) == 0, "after SET_LINK_CFG rebuild: send via B");
    CHECK(sess_send_calls(a) == 1, "old A not used");
    CHECK(sess_send_calls(b) == 1, "new B used");
    CHECK(s_uaf_touch == 0, "no uaf");
    session_transport_destroy(t);
    sess_free(a); sess_free(b);
}

/* 4b) CERT_PUSH 证书重载路径：同样重建后 transport 跟随新 session。 */
static void test_rebuild_path_cert_reload(void)
{
    reset_env();
    session_t *a = sess_new(SESSION_READY);
    transport_t *t = session_transport_create(a);
    CHECK(send_probe(t) == 0, "before cert reload: send via A");
    session_transport_rebind(t, NULL);
    sess_destroy(a);
    session_t *b = sess_new(SESSION_WAIT_HANDSHAKE);
    session_transport_rebind(t, b);
    CHECK(!t->ops->is_connected(t), "new session WAIT_HANDSHAKE not connected");
    b->state = SESSION_READY;
    CHECK(t->ops->is_connected(t), "after HelloAck READY connected via B");
    CHECK(send_probe(t) == 0, "after cert reload rebuild: send via B");
    CHECK(sess_send_calls(a) == 1, "old A not used");
    CHECK(sess_send_calls(b) == 1, "new B used");
    CHECK(s_uaf_touch == 0, "no uaf");
    session_transport_destroy(t);
    sess_free(a); sess_free(b);
}

/* 5) 并发：send 阻塞在旧 session 时 rebind(NULL) 必须等它退出；之后销毁无 UAF。 */
typedef struct { transport_t *t; int result; } send_arg_t;
typedef struct { transport_t *t; } rebind_arg_t;
static pthread_mutex_t s_g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_g_cv  = PTHREAD_COND_INITIALIZER;
static int s_rebind_done = 0;

static void *send_thread(void *arg)
{
    send_arg_t *a = (send_arg_t *)arg;
    a->result = send_probe(a->t);
    return NULL;
}
static void *rebind_thread(void *arg)
{
    rebind_arg_t *a = (rebind_arg_t *)arg;
    session_transport_rebind(a->t, NULL);
    pthread_mutex_lock(&s_g_mtx);
    s_rebind_done = 1;
    pthread_cond_broadcast(&s_g_cv);
    pthread_mutex_unlock(&s_g_mtx);
    return NULL;
}

static void test_rebind_waits_inflight_send_no_uaf(void)
{
    reset_env();
    session_t *a = sess_new(SESSION_READY);
    pthread_mutex_lock(&a->mtx);
    a->block_send = true;
    pthread_mutex_unlock(&a->mtx);
    transport_t *t = session_transport_create(a);
    s_rebind_done = 0;

    send_arg_t sa = { .t = t, .result = -1 };
    pthread_t th_send, th_rebind;
    pthread_create(&th_send, NULL, send_thread, &sa);

    /* 等 send 进入 session_send（已持有 transport tx_lock，阻塞中）。 */
    pthread_mutex_lock(&a->mtx);
    while (!a->send_entered) pthread_cond_wait(&a->cv, &a->mtx);
    pthread_mutex_unlock(&a->mtx);

    rebind_arg_t ra = { .t = t };
    pthread_create(&th_rebind, NULL, rebind_thread, &ra);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 150 * 1000 * 1000 };
    nanosleep(&ts, NULL);

    pthread_mutex_lock(&s_g_mtx);
    int done_early = s_rebind_done;
    pthread_mutex_unlock(&s_g_mtx);
    CHECK(done_early == 0, "rebind(NULL) must wait for in-flight send");
    CHECK(a->magic == SESS_MAGIC, "old session still alive while send in flight");

    /* 放行 send；join 后 rebind 已完成，此时才允许销毁旧 session。 */
    pthread_mutex_lock(&a->mtx);
    a->release_send = true;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mtx);
    pthread_join(th_send, NULL);
    pthread_join(th_rebind, NULL);
    CHECK(sa.result == 0, "in-flight send completed OK");
    CHECK(sess_send_calls(a) == 1, "A saw exactly the in-flight send");

    sess_destroy(a);
    CHECK(!t->ops->is_connected(t), "after join+detach: not connected");
    CHECK(send_probe(t) != 0, "send after detach returns error");
    CHECK(sess_send_calls(a) == 1, "destroyed A not touched after rebind returned");
    CHECK(s_uaf_touch == 0, "no UAF in concurrent send/rebind (uaf=%d)", s_uaf_touch);
    session_transport_destroy(t);
    sess_free(a);
}

int main(void)
{
    printf("=== session_transport rebind / session rebuild (task-13) ===\n");
    test_rebind_follows_new_session();
    test_normal_reconnect_same_session();
    test_detach_before_destroy_no_empty_broadcast();
    test_rebuild_path_set_link_cfg();
    test_rebuild_path_cert_reload();
    test_rebind_waits_inflight_send_no_uaf();
    printf("=== %s (failures=%d) ===\n", s_failures == 0 ? "PASS" : "FAIL", s_failures);
    return s_failures == 0 ? 0 : 1;
}
