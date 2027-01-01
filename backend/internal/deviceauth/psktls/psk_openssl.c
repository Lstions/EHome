/*
 * TLS 1.3 external PSK handshake layer on top of OpenSSL 3.x.
 *
 * The Go side parses the key file once and copies every (identity, 32-byte
 * key) pair into psk_ctx's immutable table. The OpenSSL PSK callback only
 * looks up that table, so no Go callback runs inside the OpenSSL handshake.
 */
#include "psk_openssl.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

typedef struct {
    char identity[65];
    unsigned char key[32];
    size_t key_len;
} psk_entry;

struct psk_ctx {
    SSL_CTX *ctx;
    psk_entry *entries;
    size_t count;
    size_t cap;
    pthread_mutex_t ref_mu;
    int refs;
};

struct psk_conn {
    SSL *ssl;
    int fd;
    psk_ctx *ctx;
    char identity[65];
    unsigned long last_err;
    int last_ssl_err;
};

static pthread_once_t s_ex_index_once = PTHREAD_ONCE_INIT;
static int s_ssl_conn_index = -1;

static void init_ex_index(void)
{
    s_ssl_conn_index = SSL_get_ex_new_index(0, (void *)"ehome_psk_conn", NULL, NULL, NULL);
}

static void clear_openssl_errors(void)
{
    ERR_clear_error();
}

static void record_ssl_error(psk_conn *conn, int ssl_ret)
{
    if (conn == NULL) return;
    int err = SSL_get_error(conn->ssl, ssl_ret);
    conn->last_ssl_err = err;
    unsigned long e = ERR_get_error();
    if (e == 0 && err == SSL_ERROR_SYSCALL) {
        e = (errno != 0) ? (unsigned long)errno : 0;
    }
    conn->last_err = e;
}

/*
 * PSK find-session callback. identity comes from the network and is only
 * compared with the configured table; it is never logged or echoed.
 */
static int psk_find_session_cb(SSL *ssl, const unsigned char *identity,
                               size_t identity_len, SSL_SESSION **sess)
{
    if (ssl == NULL || identity == NULL || sess == NULL) return 0;
    if (identity_len == 0 || identity_len > 64) return 0;

    SSL_CTX *ssl_ctx = SSL_get_SSL_CTX(ssl);
    psk_ctx *c = (psk_ctx *)SSL_CTX_get_app_data(ssl_ctx);
    if (c == NULL) return 0;

    psk_conn *conn = (psk_conn *)SSL_get_ex_data(ssl, s_ssl_conn_index);
    static const unsigned char aes128_gcm_sha256[2] = {0x13, 0x01};

    for (size_t i = 0; i < c->count; i++) {
        const psk_entry *e = &c->entries[i];
        if (e->key_len != 32) continue;
        if (strlen(e->identity) != identity_len) continue;
        if (memcmp(e->identity, identity, identity_len) != 0) continue;

        const SSL_CIPHER *cipher = SSL_CIPHER_find(ssl, aes128_gcm_sha256);
        if (cipher == NULL) return 0;
        SSL_SESSION *s = SSL_SESSION_new();
        if (s == NULL) return 0;
        int ok = SSL_SESSION_set1_master_key(s, e->key, e->key_len) == 1 &&
                 SSL_SESSION_set_cipher(s, cipher) == 1 &&
                 SSL_SESSION_set_protocol_version(s, TLS1_3_VERSION) == 1;
        if (!ok) {
            SSL_SESSION_free(s);
            return 0;
        }
        SSL_SESSION_set_max_early_data(s, 0);
        if (conn != NULL) {
            memcpy(conn->identity, identity, identity_len);
            conn->identity[identity_len] = '\0';
        }
        *sess = s;
        return 1;
    }
    return 0;
}

psk_ctx *psk_ctx_new(const char *ciphersuites)
{
    if (ciphersuites == NULL) return NULL;
    pthread_once(&s_ex_index_once, init_ex_index);
    if (s_ssl_conn_index < 0) return NULL;

    psk_ctx *c = (psk_ctx *)calloc(1, sizeof(*c));
    if (c == NULL) return NULL;
    if (pthread_mutex_init(&c->ref_mu, NULL) != 0) {
        free(c);
        return NULL;
    }
    c->refs = 1;
    c->ctx = SSL_CTX_new(TLS_server_method());
    if (c->ctx == NULL) {
        pthread_mutex_destroy(&c->ref_mu);
        free(c);
        return NULL;
    }
    SSL_CTX_set_app_data(c->ctx, c);
    if (SSL_CTX_set_min_proto_version(c->ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(c->ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_ciphersuites(c->ctx, ciphersuites) != 1) {
        SSL_CTX_free(c->ctx);
        pthread_mutex_destroy(&c->ref_mu);
        free(c);
        return NULL;
    }
    SSL_CTX_set_psk_find_session_callback(c->ctx, psk_find_session_cb);
    SSL_CTX_set_num_tickets(c->ctx, 0);
    SSL_CTX_set_options(c->ctx, SSL_OP_NO_COMPRESSION | SSL_OP_CIPHER_SERVER_PREFERENCE);
    SSL_CTX_set_mode(c->ctx, SSL_MODE_ENABLE_PARTIAL_WRITE |
                              SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return c;
}

void psk_ctx_retain(psk_ctx *c)
{
    if (c == NULL) return;
    pthread_mutex_lock(&c->ref_mu);
    if (c->refs > 0) c->refs++;
    pthread_mutex_unlock(&c->ref_mu);
}

void psk_ctx_close(psk_ctx *c)
{
    if (c == NULL) return;
    int last = 0;
    pthread_mutex_lock(&c->ref_mu);
    if (c->refs > 0) {
        c->refs--;
        last = (c->refs == 0);
    }
    pthread_mutex_unlock(&c->ref_mu);
    if (!last) return;
    if (c->entries != NULL) {
        for (size_t i = 0; i < c->count; i++) {
            OPENSSL_cleanse(c->entries[i].key, sizeof(c->entries[i].key));
            OPENSSL_cleanse(c->entries[i].identity, sizeof(c->entries[i].identity));
        }
        free(c->entries);
    }
    if (c->ctx != NULL) SSL_CTX_free(c->ctx);
    pthread_mutex_destroy(&c->ref_mu);
    free(c);
}

int psk_ctx_add_key(psk_ctx *c, const char *identity, size_t identity_len,
                    const unsigned char *key, size_t key_len)
{
    if (c == NULL || identity == NULL || key == NULL) return -1;
    if (identity_len == 0 || identity_len > 64 || key_len != 32) return -1;

    if (c->count == c->cap) {
        size_t new_cap = c->cap == 0 ? 8 : c->cap * 2;
        psk_entry *ne = (psk_entry *)realloc(c->entries, new_cap * sizeof(*ne));
        if (ne == NULL) return -1;
        c->entries = ne;
        c->cap = new_cap;
    }
    psk_entry *e = &c->entries[c->count];
    memset(e, 0, sizeof(*e));
    memcpy(e->identity, identity, identity_len);
    e->identity[identity_len] = '\0';
    memcpy(e->key, key, key_len);
    e->key_len = key_len;
    c->count++;
    return 0;
}

size_t psk_ctx_key_count(const psk_ctx *c)
{
    return c != NULL ? c->count : 0;
}

int psk_dup_fd(int fd)
{
    int d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (d < 0) return -1;
    int flags = fcntl(d, F_GETFL, 0);
    if (flags < 0 || fcntl(d, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(d);
        return -1;
    }
    return d;
}

int psk_poll(int fd, int events, int timeout_ms)
{
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = (short)events;
    pfd.revents = 0;
    for (;;) {
        int r = poll(&pfd, 1, timeout_ms);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        return r > 0 ? 1 : 0;
    }
}

void psk_shutdown_fd(int fd)
{
    if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
}

psk_conn *psk_conn_new(psk_ctx *c, int fd)
{
    if (c == NULL || fd < 0) {
        if (fd >= 0) close(fd);
        return NULL;
    }
    psk_conn *conn = (psk_conn *)calloc(1, sizeof(*conn));
    if (conn == NULL) {
        close(fd);
        return NULL;
    }
    conn->fd = fd;
    psk_ctx_retain(c);
    conn->ctx = c;
    conn->ssl = SSL_new(c->ctx);
    if (conn->ssl == NULL) {
        close(fd);
        psk_ctx_close(c);
        free(conn);
        return NULL;
    }
    SSL_set_ex_data(conn->ssl, s_ssl_conn_index, conn);
    BIO *bio = BIO_new_socket(fd, BIO_NOCLOSE);
    if (bio == NULL) {
        SSL_free(conn->ssl);
        close(fd);
        psk_ctx_close(c);
        free(conn);
        return NULL;
    }
    SSL_set_bio(conn->ssl, bio, bio);
    SSL_set_accept_state(conn->ssl);
    return conn;
}

void psk_conn_free(psk_conn *conn)
{
    if (conn == NULL) return;
    if (conn->ssl != NULL) {
        SSL_free(conn->ssl);
        conn->ssl = NULL;
    }
    if (conn->fd >= 0) {
        close(conn->fd);
        conn->fd = -1;
    }
    if (conn->ctx != NULL) {
        psk_ctx_close(conn->ctx);
        conn->ctx = NULL;
    }
    OPENSSL_cleanse(conn->identity, sizeof(conn->identity));
    free(conn);
}

static void clear_last_error(psk_conn *conn)
{
    if (conn == NULL) return;
    conn->last_err = 0;
    conn->last_ssl_err = 0;
}

int psk_conn_accept(psk_conn *conn)
{
    if (conn == NULL || conn->ssl == NULL) return PSK_IO_ERROR;
    clear_last_error(conn);
    clear_openssl_errors();
    int r = SSL_accept(conn->ssl);
    if (r == 1) {
        if (conn->identity[0] == '\0') {
            const char *id = SSL_get_psk_identity(conn->ssl);
            if (id != NULL && id[0] != '\0') {
                snprintf(conn->identity, sizeof(conn->identity), "%s", id);
            }
        }
        if (conn->identity[0] == '\0') {
            conn->last_err = 0;
            conn->last_ssl_err = SSL_ERROR_SSL;
            return PSK_IO_ERROR;
        }
        return PSK_IO_OK;
    }
    int err = SSL_get_error(conn->ssl, r);
    if (err == SSL_ERROR_WANT_READ) return PSK_IO_WANT_READ;
    if (err == SSL_ERROR_WANT_WRITE) return PSK_IO_WANT_WRITE;
    record_ssl_error(conn, r);
    return PSK_IO_ERROR;
}

const char *psk_conn_identity(psk_conn *conn)
{
    return conn != NULL ? conn->identity : NULL;
}

ssize_t psk_conn_read(psk_conn *conn, void *buf, size_t len)
{
    if (conn == NULL || conn->ssl == NULL || buf == NULL || len == 0) return PSK_IO_ERROR;
    if (len > 0x7fffffffU) len = 0x7fffffffU;
    clear_last_error(conn);
    clear_openssl_errors();
    int r = SSL_read(conn->ssl, buf, (int)len);
    if (r > 0) return (ssize_t)r;
    int err = SSL_get_error(conn->ssl, r);
    if (err == SSL_ERROR_WANT_READ) return PSK_IO_WANT_READ;
    if (err == SSL_ERROR_WANT_WRITE) return PSK_IO_WANT_WRITE;
    if (err == SSL_ERROR_ZERO_RETURN) return 0;
    if (err == SSL_ERROR_SYSCALL && r == 0 && ERR_peek_error() == 0) return 0;
    record_ssl_error(conn, r);
    return PSK_IO_ERROR;
}

ssize_t psk_conn_write(psk_conn *conn, const void *buf, size_t len)
{
    if (conn == NULL || conn->ssl == NULL || buf == NULL || len == 0) return PSK_IO_ERROR;
    if (len > 0x7fffffffU) len = 0x7fffffffU;
    clear_last_error(conn);
    clear_openssl_errors();
    int r = SSL_write(conn->ssl, buf, (int)len);
    if (r > 0) return (ssize_t)r;
    int err = SSL_get_error(conn->ssl, r);
    if (err == SSL_ERROR_WANT_READ) return PSK_IO_WANT_READ;
    if (err == SSL_ERROR_WANT_WRITE) return PSK_IO_WANT_WRITE;
    if (err == SSL_ERROR_SYSCALL && r == 0 && ERR_peek_error() == 0) return PSK_IO_ERROR;
    record_ssl_error(conn, r);
    return PSK_IO_ERROR;
}

void psk_conn_shutdown(psk_conn *conn)
{
    if (conn == NULL || conn->ssl == NULL) return;
    clear_openssl_errors();
    (void)SSL_shutdown(conn->ssl);
}

unsigned long psk_conn_last_err_code(psk_conn *conn)
{
    return conn != NULL ? conn->last_err : 0;
}

void psk_conn_last_err_text(psk_conn *conn, char *buf, size_t len)
{
    if (buf == NULL || len == 0) return;
    buf[0] = '\0';
    if (conn == NULL) return;
    if (conn->last_err != 0) {
        ERR_error_string_n(conn->last_err, buf, len);
        return;
    }
    if (conn->last_ssl_err == SSL_ERROR_SYSCALL && errno != 0) {
        snprintf(buf, len, "syscall errno %d", errno);
        return;
    }
    snprintf(buf, len, "ssl_error=%d", conn->last_ssl_err);
}
