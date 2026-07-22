/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "infra/vela_tls.h"
#include "infra/http_proxy.h"
#include "agent_compat.h"
#include "agent_config.h"

#ifdef CONFIG_AI_AGENT_NET_RPMSG
#include "network/network_manager.h"
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* POSIX networking */
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

/* mbedTLS */
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"

#include <fcntl.h>
#include <time.h>

static int simple_entropy_func(void* data, unsigned char* output, size_t len)
{
    (void)data;
    if (agent_secure_random(output, len) == 0) {
        return 0;
    }
    /* No fallback — cryptographic entropy is mandatory for TLS.
     * Returning an error forces the TLS handshake to fail safely
     * rather than proceeding with predictable key material. */
    syslog(LOG_ERR, "[vela_tls] CRITICAL: No secure entropy source available\n");
    return -1;  /* Generic error - TLS handshake will fail safely */
}

static const char* TAG = "vela_tls";

#define VELA_TLS_CONNECT_TIMEOUT_MS 15000
#define VELA_TLS_WRITE_TIMEOUT_MS 15000
#define VELA_TLS_READ_IDLE_TIMEOUT_MS 30000
#define VELA_TLS_REQUEST_TIMEOUT_MS 120000
#define VELA_TLS_CLOSE_TIMEOUT_MS 1000

#define TLS_STAGE_INIT "stage=init"
#define TLS_STAGE_DNS "stage=dns"
#define TLS_STAGE_CONNECT "stage=connect"
#define TLS_STAGE_HANDSHAKE "stage=handshake"
#define TLS_STAGE_WRITE "stage=write"
#define TLS_STAGE_FIRST_BYTE "stage=first_byte"
#define TLS_STAGE_READ "stage=read"
#define TLS_STAGE_DONE "stage=done"

static uint32_t s_tls_request_id;

static uint64_t tls_monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }

    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int tls_remaining_ms(uint64_t deadline_ms)
{
    uint64_t now = tls_monotonic_ms();

    if (now >= deadline_ms) {
        return 0;
    }

    uint64_t remaining = deadline_ms - now;
    return remaining > INT32_MAX ? INT32_MAX : (int)remaining;
}

static uint64_t tls_min_deadline(uint64_t total_deadline_ms, int phase_ms)
{
    uint64_t phase_deadline_ms = tls_monotonic_ms() + (uint64_t)phase_ms;

    return phase_deadline_ms < total_deadline_ms
        ? phase_deadline_ms
        : total_deadline_ms;
}

static void tls_log_stage(uint32_t request_id, const char* stage,
    uint64_t request_start_ms, int rc)
{
    uint64_t now = tls_monotonic_ms();
    uint64_t elapsed_ms = now >= request_start_ms ? now - request_start_ms : 0;

    syslog(rc < 0 ? LOG_ERR : LOG_INFO,
        "[%s] request_id=%u %s elapsed_ms=%llu rc=%d\n",
        TAG, (unsigned int)request_id, stage,
        (unsigned long long)elapsed_ms, rc);
}

/* ── Chunked transfer decoding ───────────────────────────────── */

/**
 * Decode chunked transfer encoding in-place.
 * Format: <hex-size>\r\n<data>\r\n ... 0\r\n\r\n
 * Returns the decoded length.
 */
static size_t decode_chunked(char* buf, size_t len)
{
    char* src = buf;
    char* end = buf + len;
    char* dst = buf;

    while (src < end) {
        /* Find end of chunk-size line */
        char* crlf = (char*)memmem(src, (size_t)(end - src), "\r\n", 2);
        if (!crlf)
            break;

        /* Parse hex chunk size */
        char* endptr;
        long chunk_sz = strtol(src, &endptr, 16);

        /* Validate: endptr should reach the CRLF (skip spaces) */
        while (endptr < crlf && *endptr == ' ')
            endptr++;

        if (endptr != crlf || chunk_sz < 0 || chunk_sz > (long)(end - crlf - 2))
            break;  /* malformed or oversized chunk header */

        if (chunk_sz == 0)
            break;  /* final chunk */

        src = crlf + 2;  /* skip past chunk-size CRLF */

        /* Clamp to available data */
        if (src + chunk_sz > end)
            chunk_sz = (long)(end - src);

        memmove(dst, src, (size_t)chunk_sz);
        dst += chunk_sz;
        src += chunk_sz;

        /* Skip trailing CRLF after chunk data */
        if (src + 2 <= end && src[0] == '\r' && src[1] == '\n')
            src += 2;
    }

    return (size_t)(dst - buf);
}

/* ── TLS context ─────────────────────────────────────────────── */

typedef struct {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config cfg;
    mbedtls_net_context net;
    mbedtls_ctr_drbg_context ctr_drbg;
    bool initialized;
#ifdef CONFIG_AI_AGENT_NET_RPMSG
    bool network_resource_acquired;
#endif
} tls_ctx_t;

typedef struct {
    tls_ctx_t ctx;
    char host[128];
    char port[8];
    bool connected;
    bool healthy;
} tls_session_impl_t;

static void tls_set_socket_timeout(int fd, int timeout_ms)
{
    if (fd < 0) {
        return;
    }

    if (timeout_ms < 1) {
        timeout_ms = 1;
    }

    struct timeval tv = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void tls_ctx_init(tls_ctx_t* ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    mbedtls_ssl_init(&ctx->ssl);
    mbedtls_ssl_config_init(&ctx->cfg);
    mbedtls_net_init(&ctx->net);
    mbedtls_ctr_drbg_init(&ctx->ctr_drbg);
    ctx->initialized = true;
}

static void tls_ctx_free(tls_ctx_t* ctx, bool graceful)
{
    if (!ctx || !ctx->initialized) {
        return;
    }

    if (graceful && ctx->net.fd >= 0) {
        uint64_t deadline_ms = tls_monotonic_ms() + VELA_TLS_CLOSE_TIMEOUT_MS;

        tls_set_socket_timeout(ctx->net.fd, VELA_TLS_CLOSE_TIMEOUT_MS);
        while (tls_remaining_ms(deadline_ms) > 0) {
            int ret = mbedtls_ssl_close_notify(&ctx->ssl);

            if (ret == 0) {
                break;
            }

            if (ret != MBEDTLS_ERR_SSL_WANT_READ
                && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
                break;
            }
        }
    }

    mbedtls_net_free(&ctx->net);
    mbedtls_ssl_free(&ctx->ssl);
    mbedtls_ssl_config_free(&ctx->cfg);
    mbedtls_ctr_drbg_free(&ctx->ctr_drbg);

#ifdef CONFIG_AI_AGENT_NET_RPMSG
    if (ctx->network_resource_acquired) {
        network_release_resource();
    }
#endif

    ctx->initialized = false;
}

void vela_tls_pool_cleanup(void)
{
    /* Compatibility no-op: explicit sessions own all TLS resources. */
}

static int tls_tcp_connect(tls_ctx_t* ctx, const char* host, const char* port,
    uint64_t deadline_ms, uint32_t request_id, uint64_t request_start_ms)
{
    struct addrinfo hints;
    struct addrinfo* addresses = NULL;
    struct addrinfo* address;
    int ret;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    ret = getaddrinfo(host, port, &hints, &addresses);
    if (ret != 0 || tls_remaining_ms(deadline_ms) <= 0) {
        if (addresses) {
            freeaddrinfo(addresses);
        }
        tls_log_stage(request_id, TLS_STAGE_DNS, request_start_ms,
            VELA_TLS_ERR_CONNECT);
        return VELA_TLS_ERR_CONNECT;
    }
    tls_log_stage(request_id, TLS_STAGE_DNS, request_start_ms, 0);

    for (address = addresses; address; address = address->ai_next) {
        int remaining_ms = tls_remaining_ms(deadline_ms);
        int fd;
        int flags;

        if (remaining_ms <= 0) {
            break;
        }

        fd = socket(address->ai_family, address->ai_socktype,
            address->ai_protocol);
        if (fd < 0) {
            continue;
        }

        flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            continue;
        }

        ret = connect(fd, address->ai_addr, address->ai_addrlen);
        if (ret < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
            close(fd);
            continue;
        }

        if (ret < 0) {
            struct pollfd pfd = {
                .fd = fd,
                .events = POLLOUT,
            };

            ret = poll(&pfd, 1, remaining_ms);
            if (ret <= 0 || !(pfd.revents & POLLOUT)) {
                close(fd);
                continue;
            }

            int socket_error = 0;
            socklen_t error_len = sizeof(socket_error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR,
                    &socket_error, &error_len) < 0
                || socket_error != 0) {
                close(fd);
                continue;
            }
        }

        if (fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
            close(fd);
            continue;
        }

        ctx->net.fd = fd;
        freeaddrinfo(addresses);
        tls_log_stage(request_id, TLS_STAGE_CONNECT, request_start_ms, 0);
        return 0;
    }

    freeaddrinfo(addresses);
    tls_log_stage(request_id, TLS_STAGE_CONNECT, request_start_ms,
        VELA_TLS_ERR_CONNECT);
    return VELA_TLS_ERR_CONNECT;
}

static int tls_ctx_connect(tls_ctx_t* ctx, const char* host, const char* port,
    uint64_t total_deadline_ms, uint32_t request_id,
    uint64_t request_start_ms)
{
    int ret;
    uint64_t connect_deadline_ms = tls_min_deadline(total_deadline_ms,
        VELA_TLS_CONNECT_TIMEOUT_MS);

    tls_ctx_init(ctx);

    /* Seed RNG directly with our robust function */
    const char* pers = "vela_tls";
    if ((ret = mbedtls_ctr_drbg_seed(&ctx->ctr_drbg, simple_entropy_func, NULL,
             (const unsigned char*)pers,
             strlen(pers)))
        != 0) {
        syslog(LOG_ERR, "[%s] ctr_drbg_seed ret=0x%x\n", TAG, -ret);
        return VELA_TLS_ERR_HANDSHAKE;
    }

    /* Check system time — crucial for TLS certificate validation. */
    time_t now = time(NULL);
    syslog(LOG_DEBUG, "[%s] Handshake start: Host=%s, UNIX=%ld\n", TAG, host, (long)now);

    if (now < 1704067200) { /* Jan 1 2024 */
        syslog(LOG_WARNING, "[%s] Clock too old, forcing to 2026\n", TAG);
        struct timespec ts = { .tv_sec = 1772275200, .tv_nsec = 0 };
        clock_settime(CLOCK_REALTIME, &ts);
    }

    /* TCP connect — use HTTP CONNECT proxy if configured */
#ifdef CONFIG_AI_AGENT_NET_RPMSG
    {
        int remaining_ms = tls_remaining_ms(connect_deadline_ms);
        int res_ret = remaining_ms > 0
            ? network_acquire_resource(remaining_ms)
            : -ETIMEDOUT;
        if (res_ret != 0) {
            syslog(LOG_ERR, "[%s] Resource acquire failed: %d\n", TAG, res_ret);
            tls_log_stage(request_id, TLS_STAGE_CONNECT, request_start_ms,
                VELA_TLS_ERR_CONNECT);
            return VELA_TLS_ERR_CONNECT;
        }
        ctx->network_resource_acquired = true;
    }
#endif

    if (http_proxy_is_enabled()) {
        int remaining_ms = tls_remaining_ms(connect_deadline_ms);
        int tunnel_fd;

        tls_log_stage(request_id, TLS_STAGE_DNS, request_start_ms, 0);
        tunnel_fd = remaining_ms > 0
            ? proxy_open_tunnel(host, atoi(port), remaining_ms)
            : -1;
        if (tunnel_fd < 0) {
            syslog(LOG_ERR, "[%s] proxy tunnel to %s:%s failed\n",
                TAG, host, port);
            tls_log_stage(request_id, TLS_STAGE_CONNECT, request_start_ms,
                VELA_TLS_ERR_CONNECT);
            return VELA_TLS_ERR_CONNECT;
        }
        ctx->net.fd = tunnel_fd;
        syslog(LOG_INFO, "[%s] Using proxy tunnel fd=%d for %s:%s\n",
            TAG, tunnel_fd, host, port);
        tls_log_stage(request_id, TLS_STAGE_CONNECT, request_start_ms, 0);
    } else {
        ret = tls_tcp_connect(ctx, host, port, connect_deadline_ms,
            request_id, request_start_ms);
        if (ret != 0) {
            return VELA_TLS_ERR_CONNECT;
        }
    }

    /* TLS I/O stays blocking; socket timeouts are tightened to the remaining
     * absolute phase deadline before every handshake/read/write operation. */
    mbedtls_net_set_block(&ctx->net);
    tls_set_socket_timeout(ctx->net.fd,
        tls_remaining_ms(connect_deadline_ms));

    /* SSL config: client, TLS, default ciphersuites */
    if ((ret = mbedtls_ssl_config_defaults(&ctx->cfg,
             MBEDTLS_SSL_IS_CLIENT,
             MBEDTLS_SSL_TRANSPORT_STREAM,
             MBEDTLS_SSL_PRESET_DEFAULT))
        != 0) {
        syslog(LOG_ERR, "[%s] ssl_config_defaults ret=0x%x\n", TAG, -ret);
        return VELA_TLS_ERR_HANDSHAKE;
    }

    /* Pin the TLS version range to what is actually compiled in.
     * Setting max to MBEDTLS_SSL_VERSION_TLS1_3 when MBEDTLS_SSL_PROTO_TLS1_3
     * is not defined causes mbedtls_ssl_setup() to return BAD_CONFIG (-0x5e80).
     * Use TLS 1.3 as the ceiling only when the library was built with TLS 1.3
     * support; otherwise cap at TLS 1.2. */
    mbedtls_ssl_conf_min_tls_version(&ctx->cfg, MBEDTLS_SSL_VERSION_TLS1_2);
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
    mbedtls_ssl_conf_max_tls_version(&ctx->cfg, MBEDTLS_SSL_VERSION_TLS1_3);
#else
    mbedtls_ssl_conf_max_tls_version(&ctx->cfg, MBEDTLS_SSL_VERSION_TLS1_2);
#endif

    /* Advertise ALPN so Cloudflare/OpenAI servers don't silently reject us.
     * Modern HTTPS servers send a fatal TLS alert or close the connection
     * when no ALPN extension is present in the ClientHello.
     * MBEDTLS_SSL_ALPN must be enabled in the build (it is). */
#if defined(MBEDTLS_SSL_ALPN)
    static const char* alpn_protos[] = { "http/1.1", NULL };
    if ((ret = mbedtls_ssl_conf_alpn_protocols(&ctx->cfg, alpn_protos)) != 0) {
        syslog(LOG_WARNING, "[%s] Failed to set ALPN protocols: -0x%04x (non-fatal)\n", TAG, -ret);
    }
#endif

    /* Skip full chain verification — keeps portability without CA bundle */
    mbedtls_ssl_conf_authmode(&ctx->cfg, MBEDTLS_SSL_VERIFY_OPTIONAL);
    mbedtls_ssl_conf_rng(&ctx->cfg, mbedtls_ctr_drbg_random, &ctx->ctr_drbg);

    /* Read timeout is handled at the socket level via SO_RCVTIMEO,
     * not via mbedtls_ssl_conf_read_timeout + mbedtls_net_recv_timeout,
     * because select()/poll() inside mbedtls_net_recv_timeout fails on
     * NuttX/QEMU with MBEDTLS_ERR_NET_POLL_FAILED (-0x0047). */

    if ((ret = mbedtls_ssl_setup(&ctx->ssl, &ctx->cfg)) != 0) {
        syslog(LOG_ERR, "[%s] ssl_setup ret=0x%x\n", TAG, -ret);
        return VELA_TLS_ERR_HANDSHAKE;
    }

    if ((ret = mbedtls_ssl_set_hostname(&ctx->ssl, host)) != 0) {
        syslog(LOG_ERR, "[%s] ssl_set_hostname ret=0x%x\n", TAG, -ret);
        return VELA_TLS_ERR_HANDSHAKE;
    }

    /* Use blocking recv — no select()/poll().  The read
     * timeout is enforced by the SO_RCVTIMEO socket option set above. */
    mbedtls_ssl_set_bio(&ctx->ssl, &ctx->net,
        mbedtls_net_send, mbedtls_net_recv, NULL);

    /* Handshake */
    ret = -ETIMEDOUT;
    while (tls_remaining_ms(connect_deadline_ms) > 0) {
        tls_set_socket_timeout(ctx->net.fd,
            tls_remaining_ms(connect_deadline_ms));
        ret = mbedtls_ssl_handshake(&ctx->ssl);
        if (ret == 0) {
            break;
        }

        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
#if defined(MBEDTLS_ERROR_C)
            char err_buf[128];
            mbedtls_strerror(ret, err_buf, sizeof(err_buf));
            syslog(LOG_ERR, "[%s] ssl_handshake ret=-0x%04x: %s\n", TAG, -ret, err_buf);
#else
            syslog(LOG_ERR, "[%s] ssl_handshake ret=-0x%04x\n", TAG, -ret);
#endif
            /* Log if it was a fatal alert */
            if (ret == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
                syslog(LOG_ERR, "[%s] Server sent fatal alert message\n", TAG);
            }
            tls_log_stage(request_id, TLS_STAGE_HANDSHAKE, request_start_ms,
                VELA_TLS_ERR_HANDSHAKE);
            return VELA_TLS_ERR_HANDSHAKE;
        }
    }

    if (ret != 0) {
        tls_log_stage(request_id, TLS_STAGE_HANDSHAKE, request_start_ms,
            VELA_TLS_ERR_HANDSHAKE);
        return VELA_TLS_ERR_HANDSHAKE;
    }

    syslog(LOG_INFO, "[%s] Handshake OK: %s / %s\n", TAG, mbedtls_ssl_get_version(&ctx->ssl),
        mbedtls_ssl_get_ciphersuite(&ctx->ssl));
    tls_log_stage(request_id, TLS_STAGE_HANDSHAKE, request_start_ms, 0);

    return 0;
}

/* ── HTTP/1.1 framing ────────────────────────────────────────── */

static int tls_ssl_write_all(tls_ctx_t* ctx, const unsigned char* data,
    size_t data_len, uint64_t deadline_ms,
    size_t* application_bytes_written)
{
    size_t offset = 0;

    while (offset < data_len) {
        int remaining_ms = tls_remaining_ms(deadline_ms);
        int ret;

        if (remaining_ms <= 0) {
            return VELA_TLS_ERR_WRITE;
        }

        tls_set_socket_timeout(ctx->net.fd, remaining_ms);
        ret = mbedtls_ssl_write(&ctx->ssl, data + offset, data_len - offset);
        if (ret > 0) {
            offset += (size_t)ret;
            *application_bytes_written += (size_t)ret;
        } else if (ret == MBEDTLS_ERR_SSL_WANT_WRITE
            || ret == MBEDTLS_ERR_SSL_WANT_READ) {
            continue;
        } else {
            return VELA_TLS_ERR_WRITE;
        }
    }

    return 0;
}

static int tls_write_request(tls_ctx_t* ctx,
    const char* method, const char* host,
    const char* path,
    const vela_header_t* headers,
    const char* body, size_t body_len,
    uint64_t total_deadline_ms, uint32_t request_id,
    uint64_t request_start_ms, size_t* application_bytes_written)
{
    /* Heap-allocate header buffer to reduce stack pressure.
     * This function is called from threads with limited stack
     * (outbound dispatch 16KB) and the TLS context already
     * consumes significant stack space. */
    uint64_t write_deadline_ms = tls_min_deadline(total_deadline_ms,
        VELA_TLS_WRITE_TIMEOUT_MS);
    char* hdr = malloc(4096);
    int pos = 0;
    int ret = 0;

    *application_bytes_written = 0;
    if (!hdr) {
        ret = VELA_TLS_ERR_OVERFLOW;
        goto done;
    }

#define HDR_APPEND(fmt, ...)                                              \
    do {                                                                  \
        int append_ret = snprintf(hdr + pos, 4096 - pos,                 \
            fmt, ##__VA_ARGS__);                                         \
        if (append_ret < 0 || append_ret >= 4096 - pos) {                \
            ret = VELA_TLS_ERR_OVERFLOW;                                 \
            goto done;                                                    \
        }                                                                 \
        pos += append_ret;                                                \
    } while (0)

    HDR_APPEND("%s %s HTTP/1.1\r\n", method, path);
    HDR_APPEND("Host: %s\r\n", host);
    HDR_APPEND("Connection: keep-alive\r\n");
    HDR_APPEND("User-Agent: agent-vela/1.0\r\n");

    if (body && body_len > 0) {
        HDR_APPEND("Content-Length: %zu\r\n", body_len);
    }

    if (headers) {
        for (const vela_header_t* h = headers; h->name != NULL; h++) {
            HDR_APPEND("%s: %s\r\n", h->name, h->value);
        }
    }

    HDR_APPEND("\r\n");
#undef HDR_APPEND

    ret = tls_ssl_write_all(ctx, (const unsigned char*)hdr, (size_t)pos,
        write_deadline_ms, application_bytes_written);
    if (ret != 0) {
        goto done;
    }

    /* Write body */
    if (body && body_len > 0) {
        ret = tls_ssl_write_all(ctx, (const unsigned char*)body, body_len,
            write_deadline_ms, application_bytes_written);
    }

done:
    free(hdr);
    tls_log_stage(request_id, TLS_STAGE_WRITE, request_start_ms, ret);
    return ret;
}

/**
 * Read full HTTP/1.1 response.
 * Returns HTTP status code; writes body into resp_buf (NUL-terminated).
 * Handles Transfer-Encoding: chunked and Content-Length.
 */
#define TLS_RAW_BUF_SIZE 8192  /* 8KB: enough for HTTP headers + initial body */

static int tls_read_with_deadline(tls_ctx_t* ctx, unsigned char* buf,
    size_t buf_len, uint64_t total_deadline_ms, uint64_t* idle_deadline_ms,
    uint32_t request_id, uint64_t request_start_ms, bool* first_byte_seen)
{
    int total_remaining_ms = tls_remaining_ms(total_deadline_ms);
    int idle_remaining_ms = tls_remaining_ms(*idle_deadline_ms);
    int remaining_ms = total_remaining_ms < idle_remaining_ms
        ? total_remaining_ms
        : idle_remaining_ms;
    int ret;

    if (remaining_ms <= 0) {
        return VELA_TLS_ERR_READ;
    }

    tls_set_socket_timeout(ctx->net.fd, remaining_ms);
    ret = mbedtls_ssl_read(&ctx->ssl, buf, buf_len);
    if (ret > 0) {
        *idle_deadline_ms = tls_min_deadline(total_deadline_ms,
            VELA_TLS_READ_IDLE_TIMEOUT_MS);
        if (!*first_byte_seen) {
            *first_byte_seen = true;
            tls_log_stage(request_id, TLS_STAGE_FIRST_BYTE,
                request_start_ms, 0);
        }
    }

    return ret;
}

static bool tls_chunked_body_complete(const char* buf, size_t len)
{
    static const char terminal[] = "\r\n0\r\n\r\n";

    if (len == 5 && memcmp(buf, "0\r\n\r\n", 5) == 0) {
        return true;
    }

    return len >= sizeof(terminal) - 1
        && memmem(buf, len, terminal, sizeof(terminal) - 1) != NULL;
}

static int tls_read_response(tls_ctx_t* ctx, char* resp_buf, size_t resp_cap,
    size_t* out_body_len, bool* out_keep_alive,
    uint64_t total_deadline_ms, uint32_t request_id,
    uint64_t request_start_ms)
{
    char* raw = malloc(TLS_RAW_BUF_SIZE);
    size_t raw_len = 0;
    uint64_t idle_deadline_ms = tls_min_deadline(total_deadline_ms,
        VELA_TLS_READ_IDLE_TIMEOUT_MS);
    bool first_byte_seen = false;
    bool eof = false;
    int result = VELA_TLS_ERR_READ;
    int ret = 0;

    if (out_keep_alive) {
        *out_keep_alive = false;
    }
    if (out_body_len) {
        *out_body_len = 0;
    }
    if (!raw) {
        tls_log_stage(request_id, TLS_STAGE_READ, request_start_ms,
            VELA_TLS_ERR_OVERFLOW);
        return VELA_TLS_ERR_OVERFLOW;
    }

    /* Read until we have the full header (double CRLF) or buffer full */
    while (!eof && raw_len < TLS_RAW_BUF_SIZE - 1) {
        ret = tls_read_with_deadline(ctx,
            (unsigned char*)(raw + raw_len),
            TLS_RAW_BUF_SIZE - 1 - raw_len,
            total_deadline_ms, &idle_deadline_ms,
            request_id, request_start_ms, &first_byte_seen);
        if (ret > 0) {
            raw_len += (size_t)ret;
            if (memmem(raw, raw_len, "\r\n\r\n", 4))
                break;
        } else if (ret == 0 || ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            eof = true;
            break;
        } else if (ret != MBEDTLS_ERR_SSL_WANT_READ
            && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            syslog(LOG_ERR, "[%s] ssl_read (header) ret=0x%x\n", TAG, -ret);
            goto done;
        }
    }
    raw[raw_len] = '\0';

    if (!first_byte_seen) {
        tls_log_stage(request_id, TLS_STAGE_FIRST_BYTE, request_start_ms,
            VELA_TLS_ERR_READ);
        goto done;
    }

    /* Parse status line */
    int http_status = 0;
    if (sscanf(raw, "HTTP/1.%*d %d", &http_status) != 1) {
        syslog(LOG_ERR, "[%s] Failed to parse HTTP status from: %.80s\n", TAG, raw);
        goto done;
    }

    /* Find header/body split */
    char* body_start = (char*)memmem(raw, raw_len, "\r\n\r\n", 4);
    if (!body_start) {
        resp_buf[0] = '\0';
        goto done;
    }

    /* Determine keep-alive from Connection header (default true for HTTP/1.1) */
    if (out_keep_alive) {
        *out_keep_alive = true;  /* HTTP/1.1 default */
        char* conn_hdr = strcasestr(raw, "Connection:");
        if (conn_hdr && conn_hdr < body_start) {
            char* close_value = strcasestr(conn_hdr, "close");
            *out_keep_alive = !close_value || close_value >= body_start;
        }
    }
    body_start += 4; /* skip double CRLF */

    /* Extract content-length if present */
    long content_length = -1;
    {
        char* cl_hdr = strcasestr(raw, "Content-Length:");
        if (cl_hdr && cl_hdr < body_start) {
            cl_hdr += strlen("Content-Length:");
            content_length = strtol(cl_hdr, NULL, 10);
            if (content_length < 0 || content_length > 10 * 1024 * 1024) {
                content_length = -1; /* reject absurd values */
            }
        }
    }
    int chunked = 0;
    {
        char* te_hdr = strcasestr(raw, "Transfer-Encoding:");
        if (te_hdr && te_hdr < body_start) {
            chunked = (strcasestr(te_hdr, "chunked") != NULL);
        }
    }

    /* Initial fragment already in raw buffer */
    size_t initial = (size_t)(raw + raw_len - body_start);
    size_t resp_pos = 0;

    /* Copy initial fragment */
    size_t copy = initial < resp_cap - 1 ? initial : resp_cap - 1;
    memcpy(resp_buf, body_start, copy);
    resp_pos = copy;

    bool body_complete = content_length >= 0
        ? (long)resp_pos >= content_length
        : (chunked && tls_chunked_body_complete(resp_buf, resp_pos));

    /* Keep reading body */
    if (!eof) {
        while (resp_pos < resp_cap - 1 && !body_complete) {
            ret = tls_read_with_deadline(ctx,
                (unsigned char*)(resp_buf + resp_pos),
                resp_cap - 1 - resp_pos,
                total_deadline_ms, &idle_deadline_ms,
                request_id, request_start_ms, &first_byte_seen);
            if (ret > 0) {
                resp_pos += (size_t)ret;
                body_complete = content_length >= 0
                    ? (long)resp_pos >= content_length
                    : (chunked
                        && tls_chunked_body_complete(resp_buf, resp_pos));
            } else if (ret == 0 || ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                eof = true;
                break;
            } else if (ret != MBEDTLS_ERR_SSL_WANT_READ
                && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
                goto done;
            }
        }
    }

    resp_buf[resp_pos] = '\0';

    if (content_length >= 0 && !body_complete
        && resp_pos < resp_cap - 1) {
        goto done;
    }
    if (chunked && !body_complete && resp_pos < resp_cap - 1) {
        goto done;
    }

    /* A body delimited only by EOF cannot leave a reusable connection. */
    if (content_length < 0 && !chunked && out_keep_alive) {
        *out_keep_alive = false;
    }

    /* A truncated response may leave unread bytes, so close this session's
     * connection after returning the compatibility result. */
    if (resp_pos == resp_cap - 1 && !body_complete && out_keep_alive) {
        *out_keep_alive = false;
    }

    /* Chunked decode */
    if (chunked) {
        resp_pos = decode_chunked(resp_buf, resp_pos);
        resp_buf[resp_pos] = '\0';
    }

    if (out_body_len)
        *out_body_len = resp_pos;

    result = http_status;

done:
    free(raw);
    tls_log_stage(request_id, TLS_STAGE_READ, request_start_ms, result);
    return result;
}

/* ── Public API ──────────────────────────────────────────────── */

static int vela_tls_session_validate_owner(const vela_tls_session_t* session)
{
    if (!session) {
        return -EINVAL;
    }

    return session->owner_pid == getpid() ? 0 : -EPERM;
}

static void tls_session_disconnect(tls_session_impl_t* impl, bool graceful)
{
    if (!impl) {
        return;
    }

    tls_ctx_free(&impl->ctx, graceful);
    impl->connected = false;
    impl->healthy = false;
}

static bool tls_method_retry_safe(const char* method)
{
    return strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0;
}

int vela_tls_session_init(vela_tls_session_t* session,
    const char* host, const char* port)
{
    tls_session_impl_t* impl;

    if (!session || !host || !host[0] || !port || !port[0]
        || strlen(host) >= sizeof(((tls_session_impl_t*)0)->host)
        || strlen(port) >= sizeof(((tls_session_impl_t*)0)->port)) {
        return -EINVAL;
    }

    impl = calloc(1, sizeof(*impl));
    if (!impl) {
        return -ENOMEM;
    }

    memset(session, 0, sizeof(*session));
    session->owner_pid = getpid();
    strncpy(impl->host, host, sizeof(impl->host) - 1);
    strncpy(impl->port, port, sizeof(impl->port) - 1);
    session->impl = impl;
    return 0;
}

int vela_https_request_session(
    vela_tls_session_t* session,
    const char* method,
    const char* path,
    const vela_header_t* headers,
    const char* body,
    size_t body_len,
    char* resp_buf,
    size_t resp_cap,
    size_t* out_body_len)
{
    int owner_ret = vela_tls_session_validate_owner(session);
    tls_session_impl_t* impl;
    uint64_t request_start_ms;
    uint64_t total_deadline_ms;
    uint32_t request_id;
    int result = -EINVAL;

    if (owner_ret != 0) {
        return owner_ret;
    }
    if (!method || !method[0] || !resp_buf || resp_cap == 0) {
        return -EINVAL;
    }

    impl = (tls_session_impl_t*)session->impl;
    if (!impl) {
        return -EINVAL;
    }

    request_start_ms = tls_monotonic_ms();
    total_deadline_ms = request_start_ms + VELA_TLS_REQUEST_TIMEOUT_MS;
    request_id = __atomic_add_fetch(&s_tls_request_id, 1,
        __ATOMIC_RELAXED);
    resp_buf[0] = '\0';
    if (out_body_len) {
        *out_body_len = 0;
    }
    tls_log_stage(request_id, TLS_STAGE_INIT, request_start_ms, 0);

    for (int attempt = 0; attempt < 2; attempt++) {
        size_t application_bytes_written = 0;
        bool keep_alive = false;

        if (tls_remaining_ms(total_deadline_ms) <= 0) {
            result = VELA_TLS_ERR_CONNECT;
            break;
        }

        if (!impl->connected) {
            result = tls_ctx_connect(&impl->ctx,
                impl->host, impl->port, total_deadline_ms,
                request_id, request_start_ms);
            if (result != 0) {
                tls_session_disconnect(impl, false);
                if (attempt == 0) {
                    continue;
                }
                break;
            }
            impl->connected = true;
            impl->healthy = true;
        }

        result = tls_write_request(&impl->ctx, method, impl->host,
            path && path[0] ? path : "/", headers, body, body_len,
            total_deadline_ms, request_id, request_start_ms,
            &application_bytes_written);
        if (result != 0) {
            tls_session_disconnect(impl, false);
            if (attempt == 0
                && (application_bytes_written == 0
                    || tls_method_retry_safe(method))) {
                continue;
            }
            break;
        }

        result = tls_read_response(&impl->ctx, resp_buf, resp_cap,
            out_body_len, &keep_alive, total_deadline_ms,
            request_id, request_start_ms);
        if (result < 0) {
            tls_session_disconnect(impl, false);
            /* POST has emitted application bytes and must never be replayed. */
            if (attempt == 0 && tls_method_retry_safe(method)) {
                continue;
            }
            break;
        }

        impl->healthy = true;
        if (!keep_alive) {
            tls_session_disconnect(impl, true);
        }
        break;
    }

    tls_log_stage(request_id, TLS_STAGE_DONE, request_start_ms, result);
    return result;
}

int vela_tls_session_close(vela_tls_session_t* session)
{
    int owner_ret = vela_tls_session_validate_owner(session);
    tls_session_impl_t* impl;

    if (owner_ret != 0) {
        return owner_ret;
    }

    impl = (tls_session_impl_t*)session->impl;
    if (impl) {
        tls_session_disconnect(impl, impl->healthy);
        free(impl);
    }

    memset(session, 0, sizeof(*session));
    return 0;
}

int vela_https_request(
    const char* host,
    const char* port,
    const char* method,
    const char* path,
    const vela_header_t* headers,
    const char* body,
    size_t body_len,
    char* resp_buf,
    size_t resp_cap,
    size_t* out_body_len)
{
    vela_tls_session_t session;
    int ret = vela_tls_session_init(&session, host, port);

    if (ret != 0) {
        return ret;
    }

    ret = vela_https_request_session(&session, method, path, headers,
        body, body_len, resp_buf, resp_cap, out_body_len);
    vela_tls_session_close(&session);
    return ret;
}

int vela_https_get(const char* host, const char* port, const char* path,
    char* resp_buf, size_t resp_cap)
{
    return vela_https_request(host, port, "GET", path, NULL, NULL, 0,
        resp_buf, resp_cap, NULL);
}

int vela_https_post_json_session(vela_tls_session_t* session,
    const char* path, const vela_header_t* extra_headers,
    const char* json_body, char* resp_buf, size_t resp_cap)
{
    const int MAX_HDRS = 32;
    vela_header_t merged[MAX_HDRS];
    int n = 0;

    merged[n++] = (vela_header_t) { "Content-Type", "application/json" };
    if (extra_headers) {
        for (const vela_header_t* h = extra_headers;
             h->name && n < MAX_HDRS - 1; h++) {
            merged[n++] = *h;
        }
    }
    merged[n] = (vela_header_t) { NULL, NULL };

    size_t body_len = json_body ? strlen(json_body) : 0;
    return vela_https_request_session(session, "POST", path, merged,
        json_body, body_len, resp_buf, resp_cap, NULL);
}

int vela_https_post_json(const char* host, const char* port, const char* path,
    const vela_header_t* extra_headers,
    const char* json_body,
    char* resp_buf, size_t resp_cap)
{
    /* Build a merged header list: Content-Type first, then caller extras */
    const int MAX_HDRS = 32;
    vela_header_t merged[MAX_HDRS];
    int n = 0;

    merged[n++] = (vela_header_t) { "Content-Type", "application/json" };

    if (extra_headers) {
        for (const vela_header_t* h = extra_headers; h->name && n < MAX_HDRS - 1; h++) {
            merged[n++] = *h;
        }
    }
    merged[n] = (vela_header_t) { NULL, NULL };

    size_t body_len = json_body ? strlen(json_body) : 0;
    return vela_https_request(host, port, "POST", path, merged,
        json_body, body_len, resp_buf, resp_cap, NULL);
}

int vela_https_head_date(const char* host, const char* port, const char* path,
    char* date_out, size_t date_cap)
{
    vela_tls_session_t session;
    tls_session_impl_t* impl;
    uint64_t request_start_ms;
    uint64_t total_deadline_ms;
    uint64_t idle_deadline_ms;
    uint32_t request_id;
    size_t application_bytes_written = 0;
    bool first_byte_seen = false;
    int ret = vela_tls_session_init(&session, host, port);

    if (ret != 0) {
        return ret;
    }

    impl = (tls_session_impl_t*)session.impl;
    request_start_ms = tls_monotonic_ms();
    total_deadline_ms = request_start_ms + VELA_TLS_REQUEST_TIMEOUT_MS;
    idle_deadline_ms = tls_min_deadline(total_deadline_ms,
        VELA_TLS_READ_IDLE_TIMEOUT_MS);
    request_id = __atomic_add_fetch(&s_tls_request_id, 1,
        __ATOMIC_RELAXED);
    tls_log_stage(request_id, TLS_STAGE_INIT, request_start_ms, 0);

    ret = tls_ctx_connect(&impl->ctx, impl->host, impl->port,
        total_deadline_ms, request_id, request_start_ms);
    if (ret != 0) {
        tls_session_disconnect(impl, false);
        goto done;
    }
    impl->connected = true;
    impl->healthy = true;

    ret = tls_write_request(&impl->ctx, "HEAD", impl->host,
        path && path[0] ? path : "/", NULL, NULL, 0,
        total_deadline_ms, request_id, request_start_ms,
        &application_bytes_written);
    if (ret != 0) {
        tls_session_disconnect(impl, false);
        goto done;
    }

    /* Read raw response until end of headers (\r\n\r\n) */
    char hdr_buf[2048];
    int total = 0;
    while (total < (int)sizeof(hdr_buf) - 1) {
        ret = tls_read_with_deadline(&impl->ctx,
            (unsigned char*)hdr_buf + total,
            sizeof(hdr_buf) - 1 - total,
            total_deadline_ms, &idle_deadline_ms,
            request_id, request_start_ms, &first_byte_seen);
        if (ret == MBEDTLS_ERR_SSL_WANT_READ
            || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (ret <= 0)
            break;
        total += ret;
        hdr_buf[total] = '\0';
        if (strstr(hdr_buf, "\r\n\r\n"))
            break;
    }
    tls_log_stage(request_id, TLS_STAGE_READ, request_start_ms,
        total > 0 ? 0 : VELA_TLS_ERR_READ);

    if (total <= 0) {
        ret = VELA_TLS_ERR_READ;
        tls_session_disconnect(impl, false);
        goto done;
    }

    /* Find Date: header (case-insensitive prefix search) */
    char* p = strcasestr(hdr_buf, "\r\nDate: ");
    if (!p) {
        ret = VELA_TLS_ERR_READ;
        goto done;
    }
    p += 8; /* skip \r\nDate:  */
    char* eol = strstr(p, "\r\n");
    if (!eol) {
        ret = VELA_TLS_ERR_READ;
        goto done;
    }

    size_t dlen = (size_t)(eol - p);
    if (dlen >= date_cap)
        dlen = date_cap - 1;
    memcpy(date_out, p, dlen);
    date_out[dlen] = '\0';
    ret = 0;

done:
    tls_log_stage(request_id, TLS_STAGE_DONE, request_start_ms, ret);
    vela_tls_session_close(&session);
    return ret;
}

/* ── Plain HTTP (no TLS) POST ─────────────────────────────── */

int vela_http_post_json(const char* host, const char* port, const char* path,
    const vela_header_t* extra_headers,
    const char* json_body,
    char* resp_buf, size_t resp_cap)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int gai = getaddrinfo(host, port, &hints, &res);
    if (gai != 0 || !res) {
        syslog(LOG_INFO, "http: getaddrinfo %s:%s failed: %d", host, port, gai);
        return VELA_TLS_ERR_CONNECT;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        syslog(LOG_INFO, "http: socket() failed: %d", errno);
        return VELA_TLS_ERR_CONNECT;
    }

    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        syslog(LOG_INFO, "http: connect %s:%s failed: %d", host, port, errno);
        close(fd);
        freeaddrinfo(res);
        return VELA_TLS_ERR_CONNECT;
    }
    freeaddrinfo(res);

    /* Set read timeout */
    struct timeval tv = { .tv_sec = AGENT_LLM_SOCKET_TIMEOUT_SEC,
        .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* Build HTTP request */
    size_t body_len = json_body ? strlen(json_body) : 0;
    char hdr[4096];
    int pos = 0;

#define HTTP_APPEND(fmt, ...)                                               \
    pos += snprintf(hdr + pos, (int)sizeof(hdr) - pos, fmt, ##__VA_ARGS__); \
    if (pos >= (int)sizeof(hdr)) {                                          \
        close(fd);                                                          \
        return VELA_TLS_ERR_OVERFLOW;                                       \
    }

    HTTP_APPEND("POST %s HTTP/1.1\r\n", path);
    HTTP_APPEND("Host: %s\r\n", host);
    HTTP_APPEND("Content-Type: application/json\r\n");
    HTTP_APPEND("Connection: close\r\n");
    HTTP_APPEND("User-Agent: agent/1.0\r\n");
    if (body_len > 0) {
        HTTP_APPEND("Content-Length: %zu\r\n", body_len);
    }
    if (extra_headers) {
        for (const vela_header_t* h = extra_headers; h->name; h++) {
            HTTP_APPEND("%s: %s\r\n", h->name, h->value);
        }
    }
    HTTP_APPEND("\r\n");
#undef HTTP_APPEND

    /* Send header + body */
    if (write(fd, hdr, (size_t)pos) != pos) {
        close(fd);
        return VELA_TLS_ERR_WRITE;
    }
    if (json_body && body_len > 0) {
        if (write(fd, json_body, body_len) != (ssize_t)body_len) {
            close(fd);
            return VELA_TLS_ERR_WRITE;
        }
    }

    /* Read response */
    char* raw = (char*)malloc(TLS_RAW_BUF_SIZE);
    if (!raw) {
        close(fd);
        return VELA_TLS_ERR_READ;
    }
    size_t raw_len = 0;
    int eof = 0;

    /* Read until we have the full header */
    while (!eof && raw_len < TLS_RAW_BUF_SIZE - 1) {
        ssize_t n = read(fd, raw + raw_len, TLS_RAW_BUF_SIZE - 1 - raw_len);
        if (n > 0) {
            raw_len += (size_t)n;
            raw[raw_len] = '\0';
            if (memmem(raw, raw_len, "\r\n\r\n", 4))
                break;
        } else {
            eof = 1;
        }
    }
    raw[raw_len] = '\0';

    /* Parse status */
    int http_status = 0;
    if (sscanf(raw, "HTTP/1.%*d %d", &http_status) != 1) {
        syslog(LOG_INFO, "http: bad status: %.80s", raw);
        free(raw);
        close(fd);
        return VELA_TLS_ERR_READ;
    }

    /* Find body */
    char* body_start = (char*)memmem(raw, raw_len, "\r\n\r\n", 4);
    if (!body_start) {
        resp_buf[0] = '\0';
        free(raw);
        close(fd);
        return http_status;
    }
    body_start += 4;

    /* Check content-length / chunked */
    long content_length = -1;
    {
        char* cl = strcasestr(raw, "Content-Length:");
        if (cl && cl < body_start) {
            content_length = strtol(cl + strlen("Content-Length:"), NULL, 10);
            if (content_length < 0 || content_length > 10 * 1024 * 1024) {
                content_length = -1;
            }
        }
    }
    int chunked = 0;
    {
        char* te = strcasestr(raw, "Transfer-Encoding:");
        if (te && te < body_start) {
            chunked = (strcasestr(te, "chunked") != NULL);
        }
    }

    /* Copy initial fragment */
    size_t initial = (size_t)(raw + raw_len - body_start);
    size_t resp_pos = 0;
    size_t copy = initial < resp_cap - 1 ? initial : resp_cap - 1;
    memcpy(resp_buf, body_start, copy);
    resp_pos = copy;

    /* Keep reading body */
    if (!eof) {
        while (resp_pos < resp_cap - 1) {
            if (content_length >= 0 && (long)resp_pos >= content_length)
                break;
            ssize_t n = read(fd, resp_buf + resp_pos, resp_cap - 1 - resp_pos);
            if (n <= 0)
                break;
            resp_pos += (size_t)n;
        }
    }
    resp_buf[resp_pos] = '\0';
    free(raw);
    close(fd);

    /* Chunked decode */
    if (chunked) {
        resp_pos = decode_chunked(resp_buf, resp_pos);
        resp_buf[resp_pos] = '\0';
    }

    return http_status;
}
