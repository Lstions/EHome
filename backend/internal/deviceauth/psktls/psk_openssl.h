#ifndef EHOME_PSK_OPENSSL_H
#define EHOME_PSK_OPENSSL_H

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes shared by the non-blocking OpenSSL steps. */
#define PSK_IO_OK          1
#define PSK_IO_WANT_READ  -1
#define PSK_IO_WANT_WRITE -2
#define PSK_IO_ERROR      -3

typedef struct psk_ctx psk_ctx;
typedef struct psk_conn psk_conn;

/*
 * Create the TLS 1.3 server context for external PSK only.
 * ciphersuites is the OpenSSL ciphersuites string, e.g.
 * "TLS_AES_128_GCM_SHA256". No certificate is loaded and no session tickets
 * are issued. Returns NULL on failure.
 */
psk_ctx *psk_ctx_new(const char *ciphersuites);
/*
 * Reference counting keeps the context alive while handshakes are in flight.
 * psk_ctx_new() returns one owner reference; psk_conn_new() takes an extra
 * reference and psk_conn_free() releases it. psk_ctx_close() releases one
 * reference and frees the context when the last reference is gone.
 * Every retain/close must be paired; the context pointer must not be used
 * after the reference it was obtained through has been released.
 */
void psk_ctx_retain(psk_ctx *ctx);
void psk_ctx_close(psk_ctx *ctx);

/*
 * Copy one identity/key pair into the context's immutable lookup table.
 * identity_len must be 1..64 and key_len must be 32. Returns 0 on success.
 */
int psk_ctx_add_key(psk_ctx *ctx, const char *identity, size_t identity_len,
                    const unsigned char *key, size_t key_len);
size_t psk_ctx_key_count(const psk_ctx *ctx);

/* Duplicate a socket fd with FD_CLOEXEC and put the duplicate in
 * non-blocking mode. Returns -1 on failure. */
int psk_dup_fd(int fd);

/* Poll helper (POLLIN=1 / POLLOUT=2). Returns 1 ready, 0 timeout, -1 error. */
int psk_poll(int fd, int events, int timeout_ms);

/* Call shutdown(fd, SHUT_RDWR) to wake a concurrent poll. */
void psk_shutdown_fd(int fd);

/*
 * Create an SSL connection object bound to fd (which is consumed, including
 * on failure). The accept handshake is driven by psk_conn_accept().
 */
psk_conn *psk_conn_new(psk_ctx *ctx, int fd);
void psk_conn_free(psk_conn *conn);

/* Perform one non-blocking SSL_accept step.
 * Returns PSK_IO_OK on completed handshake, PSK_IO_WANT_READ/WRITE when the
 * caller should poll, or PSK_IO_ERROR. */
int psk_conn_accept(psk_conn *conn);
const char *psk_conn_identity(psk_conn *conn);

/* Non-blocking SSL_read: >0 bytes, 0 on clean EOF/close_notify, or
 * PSK_IO_WANT_READ / PSK_IO_WANT_WRITE / PSK_IO_ERROR. */
ssize_t psk_conn_read(psk_conn *conn, void *buf, size_t len);

/* Non-blocking SSL_write: >0 bytes, or PSK_IO_WANT_READ/WRITE/ERROR. */
ssize_t psk_conn_write(psk_conn *conn, const void *buf, size_t len);

/* Best-effort close_notify (non-blocking; must not be called concurrently). */
void psk_conn_shutdown(psk_conn *conn);

/* Diagnostic information about the last failure; never contains key bytes. */
unsigned long psk_conn_last_err_code(psk_conn *conn);
void psk_conn_last_err_text(psk_conn *conn, char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_PSK_OPENSSL_H */
