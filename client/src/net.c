/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The StreamAnd authors
 *
 * Connection to the StreamAnd server, shared by the app and its service.
 *
 * At home: TLS 1.2 to host:port. No certificate authority: the server's
 * certificate is self-signed and the phone compares the SHA-256 of its
 * public key with the one saved at pairing (the "pin"). Away: a WebSocket
 * over TLS (wss://, checked against the CA bundle) to the server's bridge
 * through a tunnel, carrying the same byte stream (downlink: binary messages
 * of any size, read as one stream; uplink: one masked binary message per
 * protocol message).
 *
 * Every connection then authenticates with AUTH v2: the phone sends its key
 * id, the server a random challenge, the phone
 * HMAC-SHA256(secret, "streamand-auth2" + challenge + pin + key id). The pin
 * in the proof ties it to our server, even through the tunnel.
 *
 * mbedTLS contexts are not thread-safe, so every TLS call runs under
 * g_send_lock. Readers wait for data in select() without the lock and read
 * with a 2 ms timeout, so a send never waits behind a read.
 */
#include <bps/netstatus.h>
#include "net.h"
#include "net_route.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <resolv.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/md.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"

struct conf g_conf;
FILE *g_log;
volatile int g_quit;
volatile int g_remote_mode;
int g_fd = -1;
pthread_mutex_t g_send_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ util */

double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

void logmsg(const char *fmt, ...)
{
    va_list ap;
    time_t t = time(NULL);
    struct tm tm;
    if (!g_log)
        return;
    localtime_r(&t, &tm);
    pthread_mutex_lock(&g_log_lock);
    fprintf(g_log, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
    pthread_mutex_unlock(&g_log_lock);
}

void put_u16(unsigned char *p, uint16_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

void put_u32(unsigned char *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

uint32_t get_u32(const unsigned char *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

uint16_t get_u16(const unsigned char *p)
{
    return p[0] | p[1] << 8;
}

static void hex(const unsigned char *in, size_t n, char *out)
{
    static const char d[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[2 * i] = d[in[i] >> 4];
        out[2 * i + 1] = d[in[i] & 15];
    }
    out[2 * n] = 0;
}

static int unhex(const char *in, unsigned char *out, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(in + 2 * i, "%2x", &v) != 1)
            return -1;
        out[i] = v;
    }
    return 0;
}

static int hmac_sha256(const char *key, size_t keylen, const unsigned char *in, size_t n, unsigned char out[32])
{
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)key, keylen,
                           in, n, out);
}

/* -------------------------------------------------------------- settings */

int read_config(void)
{
    FILE *f = fopen(CONF_PATH, "r");
    char line[400];
    memset(&g_conf, 0, sizeof g_conf);
    g_conf.port = 3970;
    if (!f) {
        write_config(); /* a template: pairing fills it in */
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *v = strchr(line, '=');
        line[strcspn(line, "\r\n")] = 0;
        if (!v)
            continue;
        *v++ = 0;
#define FIELD(name) else if (!strcmp(line, #name)) snprintf(g_conf.name, sizeof g_conf.name, "%s", v)
        if (!strcmp(line, "port"))
            g_conf.port = atoi(v) > 0 ? atoi(v) : 3970;
        else if (!strcmp(line, "ping_remote"))
            g_conf.ping_remote = atoi(v);
        FIELD(host);
        FIELD(remote);
        FIELD(token);
        FIELD(keyid);
        FIELD(hubkey);
        FIELD(pin);
        FIELD(profile);
#undef FIELD
    }
    fclose(f);
    return g_conf.keyid[0] && g_conf.hubkey[0] && strlen(g_conf.pin) == 64 ? 0 : -1;
}

int write_config(void)
{
    FILE *f = fopen(CONF_PATH ".new", "w");
    if (!f)
        return -1;
    fprintf(f, "host=%s\nport=%d\nremote=%s\ntoken=%s\nkeyid=%s\nhubkey=%s\npin=%s\nprofile=%s\n", g_conf.host,
            g_conf.port, g_conf.remote, g_conf.token, g_conf.keyid, g_conf.hubkey, g_conf.pin, g_conf.profile);
    if (g_conf.ping_remote > 0)
        fprintf(f, "ping_remote=%d\n", g_conf.ping_remote);
    if (fclose(f))
        return -1;
    return rename(CONF_PATH ".new", CONF_PATH);
}

/* -------------------------------------------------------------- JSON */

/* the value of "key": "..." in a flat object, unescaped (\uXXXX as UTF-8) */
int json_str(const char *json, const char *key, char *out, size_t outlen)
{
    char pat[80];
    const char *p;
    size_t n = 0;
    snprintf(pat, sizeof pat, "\"%s\"", key);
    if (!(p = strstr(json, pat)))
        return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == ':')
        p++;
    if (*p++ != '"')
        return -1;
    while (*p && *p != '"' && n + 1 < outlen) {
        unsigned c = (unsigned char)*p++;
        if (c == '\\') {
            c = (unsigned char)*p++;
            switch (c) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u': {
                unsigned u = 0;
                if (sscanf(p, "%4x", &u) != 1)
                    return -1;
                p += 4;
                if (u >= 0xD800 && u < 0xDC00 && p[0] == '\\' && p[1] == 'u') { /* a surrogate pair */
                    unsigned lo = 0;
                    if (sscanf(p + 2, "%4x", &lo) == 1 && lo >= 0xDC00 && lo < 0xE000) {
                        u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                if (n + 5 > outlen) /* no room for a whole character (up to 4 bytes) */
                    break;
                if (u < 0x80)
                    out[n++] = u;
                else if (u < 0x800) {
                    out[n++] = 0xC0 | u >> 6;
                    out[n++] = 0x80 | (u & 63);
                } else if (u < 0x10000) {
                    out[n++] = 0xE0 | u >> 12;
                    out[n++] = 0x80 | (u >> 6 & 63);
                    out[n++] = 0x80 | (u & 63);
                } else {
                    out[n++] = 0xF0 | u >> 18;
                    out[n++] = 0x80 | (u >> 12 & 63);
                    out[n++] = 0x80 | (u >> 6 & 63);
                    out[n++] = 0x80 | (u & 63);
                }
                continue;
            }
            default: break; /* \" \\ \/ */
            }
        }
        out[n++] = c;
    }
    out[n] = 0;
    return 0;
}

int json_int(const char *json, const char *key, int dflt)
{
    char pat[80];
    const char *p;
    snprintf(pat, sizeof pat, "\"%s\"", key);
    if (!(p = strstr(json, pat)))
        return dflt;
    p += strlen(pat);
    while (*p == ' ' || *p == ':')
        p++;
    return isdigit((unsigned char)*p) || *p == '-' ? atoi(p) : dflt;
}

/* ------------------------------------------------------------- transport */

static struct {
    int tls, ws;
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    uint64_t ws_left;   /* payload bytes left in the current downlink frame */
    int ws_op;
} cn = { 0, 0, { -1 } };

static mbedtls_entropy_context tls_entropy;
static mbedtls_ctr_drbg_context tls_drbg;
static mbedtls_x509_crt tls_ca;
static int tls_ready, ca_ready;
static uint32_t ws_mask_state = 0x9e3779b9;
static unsigned char g_spki[32]; /* the key of the server we are talking to (TLS at home) */

/* raw bytes out; the caller holds g_send_lock */
static int io_write(const unsigned char *p, size_t n)
{
    while (n) {
        int r;
        if (cn.tls) {
            r = mbedtls_ssl_write(&cn.ssl, p, n);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;
        } else {
            r = send(cn.net.fd, p, n, 0);
            if (r < 0 && errno == EINTR)
                continue;
        }
        if (r <= 0)
            return -1;
        p += r;
        n -= r;
    }
    return 0;
}

/* at least one raw byte in (at most n), or -1 */
static int io_read(unsigned char *p, size_t n)
{
    if (!cn.tls) {
        for (;;) {
            ssize_t r = recv(cn.net.fd, p, n, 0);
            if (r < 0 && errno == EINTR)
                continue;
            if (r > 0)
                return (int)r;
            logmsg("%s\n", r ? strerror(errno) : "closed by the server");
            return -1;
        }
    }
    for (;;) {
        int r;
        if (!mbedtls_ssl_check_pending(&cn.ssl)) {
            fd_set rs;
            struct timeval tv = { 1, 0 };
            FD_ZERO(&rs);
            FD_SET(cn.net.fd, &rs);
            r = select(cn.net.fd + 1, &rs, NULL, NULL, &tv);
            if (r < 0 && errno != EINTR)
                return -1;
            if (r <= 0) {
                if (g_quit)
                    return -1;
                continue;
            }
        }
        pthread_mutex_lock(&g_send_lock);
        r = mbedtls_ssl_read(&cn.ssl, p, n);
        pthread_mutex_unlock(&g_send_lock);
        if (r > 0)
            return r;
        if (r == MBEDTLS_ERR_SSL_TIMEOUT || r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (r < 0 && r != MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            char e[100];
            mbedtls_strerror(r, e, sizeof e);
            logmsg("tls read: %s\n", e);
        }
        return -1;
    }
}

static int io_read_all(unsigned char *p, size_t n)
{
    while (n) {
        int r = io_read(p, n);
        if (r < 0)
            return -1;
        p += r;
        n -= r;
    }
    return 0;
}

/* one masked WebSocket frame; the caller holds g_send_lock. Until 2026-10-24
 * at most 125 bytes: a longer clipboard (or any file) never left the phone
 * through the tunnel. */
static int ws_write_frame(int op, const unsigned char *p, size_t n)
{
    unsigned char small[14 + 125], *f = small;
    size_t h = 2, i;
    int rc;
    if (n > 125 && !(f = malloc(14 + n)))
        return -1;
    ws_mask_state ^= ws_mask_state << 13; /* xorshift: masking is not security */
    ws_mask_state ^= ws_mask_state >> 17;
    ws_mask_state ^= ws_mask_state << 5;
    f[0] = 0x80 | op;
    if (n <= 125)
        f[1] = 0x80 | n;
    else if (n <= 0xFFFF) {
        f[1] = 0x80 | 126;
        f[2] = n >> 8;
        f[3] = n & 0xFF;
        h = 4;
    } else {
        f[1] = 0x80 | 127;
        for (i = 0; i < 8; i++)
            f[2 + i] = i < 4 ? 0 : (unsigned char)(n >> (8 * (7 - i)));
        h = 10;
    }
    put_u32(f + h, ws_mask_state);
    for (i = 0; i < n; i++)
        f[h + 4 + i] = p[i] ^ f[h + (i & 3)];
    rc = io_write(f, h + 4 + n);
    if (f != small)
        free(f);
    return rc;
}

/* payload bytes of the downlink stream (at most n), or -1 */
static int ws_read(unsigned char *p, size_t n)
{
    for (;;) {
        unsigned char h[8];
        uint64_t len;
        if (cn.ws_left && (cn.ws_op == 0 || cn.ws_op == 2)) {
            int r = io_read(p, n < cn.ws_left ? n : (size_t)cn.ws_left);
            if (r > 0)
                cn.ws_left -= r;
            return r;
        }
        if (io_read_all(h, 2))
            return -1;
        if (h[1] & 0x80) { /* servers never mask */
            logmsg("ws: masked frame\n");
            return -1;
        }
        cn.ws_op = h[0] & 0x0f; /* before h is reused for the extended length */
        len = h[1] & 0x7f;
        if (len == 126) {
            if (io_read_all(h, 2))
                return -1;
            len = h[0] << 8 | h[1];
        } else if (len == 127) {
            int i;
            if (io_read_all(h, 8))
                return -1;
            for (len = 0, i = 0; i < 8; i++)
                len = len << 8 | h[i];
        }
        cn.ws_left = len;
        if (cn.ws_op == 0 || cn.ws_op == 2)
            continue;
        if (cn.ws_op == 8 || len > 125) { /* close (or broken control frame) */
            logmsg("ws: closed by the server\n");
            return -1;
        }
        { /* ping / pong / text: read the payload; answer pings */
            unsigned char c[125];
            if (io_read_all(c, (size_t)len))
                return -1;
            cn.ws_left = 0;
            if (cn.ws_op == 9) {
                pthread_mutex_lock(&g_send_lock);
                ws_write_frame(10, c, (size_t)len);
                pthread_mutex_unlock(&g_send_lock);
            }
        }
    }
}

int recv_all(unsigned char *p, size_t n)
{
    while (n) {
        int r = cn.ws ? ws_read(p, n) : io_read(p, n);
        if (r <= 0)
            return -1;
        p += r;
        n -= r;
    }
    return 0;
}

int send_msg(int type, const unsigned char *payload, size_t n)
{
    unsigned char small[64], *buf = small;
    int rc = -1;
    if (n + 5 > sizeof small && !(buf = malloc(n + 5))) /* CLIPBOARD, PAIR */
        return -1;
    put_u32(buf, n + 1);
    buf[4] = type;
    memcpy(buf + 5, payload, n);
    pthread_mutex_lock(&g_send_lock);
    if (g_fd >= 0)
        rc = cn.ws ? ws_write_frame(2, buf, n + 5) : io_write(buf, n + 5);
    pthread_mutex_unlock(&g_send_lock);
    if (buf != small)
        free(buf);
    return rc;
}

/* true when bytes can be read within timeout_ms (-1: forever) */
static int readable(int timeout_ms)
{
    fd_set rs;
    struct timeval tv;
    if (cn.tls && mbedtls_ssl_check_pending(&cn.ssl))
        return 1;
    if (cn.ws && cn.ws_left && (cn.ws_op == 0 || cn.ws_op == 2) && cn.tls && mbedtls_ssl_get_bytes_avail(&cn.ssl))
        return 1;
    FD_ZERO(&rs);
    FD_SET(cn.net.fd, &rs);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = timeout_ms % 1000 * 1000;
    return select(cn.net.fd + 1, &rs, NULL, NULL, timeout_ms < 0 ? NULL : &tv) > 0;
}

int recv_msg(int *type, unsigned char **body, size_t *cap, size_t *len, int timeout_ms)
{
    unsigned char hdr[5];
    uint32_t n;
    if (timeout_ms >= 0 && !readable(timeout_ms))
        return 1;
    if (recv_all(hdr, 5))
        return -1;
    n = get_u32(hdr);
    if (n < 1 || n > 2 * 1024 * 1024) {
        logmsg("bad length %u\n", n);
        return -1;
    }
    if (*cap < n) {
        unsigned char *b = realloc(*body, n * 2);
        if (!b)
            return -1;
        *body = b;
        *cap = n * 2;
    }
    if (recv_all(*body, n - 1))
        return -1;
    (*body)[n - 1] = 0; /* text payloads (JSON) end with a 0 here */
    *type = hdr[4];
    *len = n - 1;
    return 0;
}

/* --------------------------------------------------------------- network */

/* TCP connect with a timeout (a LAN address on mobile data never answers) */
static int tcp_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints, *res, *ai;
    char ps[16];
    int fd = -1, one = 1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; /* BB10 on mobile data: no usable IPv6 */
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &res)) {
        res_init(); /* the resolver keeps the DNS servers of the old network */
        if (getaddrinfo(host, ps, &hints, &res))
            return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        int fl, err = 0;
        socklen_t el = sizeof err;
        fd_set ws;
        struct timeval tv = { timeout_ms / 1000, timeout_ms % 1000 * 1000 };
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) && errno != EINPROGRESS)
            err = errno;
        else {
            FD_ZERO(&ws);
            FD_SET(fd, &ws);
            if (select(fd + 1, NULL, &ws, NULL, &tv) != 1)
                err = ETIMEDOUT;
            else
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
        }
        if (!err) {
            fcntl(fd, F_SETFL, fl);
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) {
        int rcv = 256 * 1024;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    }
    return fd;
}

void conn_close(void)
{
    pthread_mutex_lock(&g_send_lock);
    g_fd = -1;
    pthread_mutex_unlock(&g_send_lock);
    if (cn.tls) {
        mbedtls_ssl_free(&cn.ssl);
        mbedtls_ssl_config_free(&cn.conf);
    }
    if (cn.net.fd >= 0)
        close(cn.net.fd);
    cn.net.fd = -1;
    cn.tls = cn.ws = 0;
}

static int tls_init(int need_ca)
{
    if (!tls_ready) {
        mbedtls_entropy_init(&tls_entropy);
        mbedtls_ctr_drbg_init(&tls_drbg);
        if (mbedtls_ctr_drbg_seed(&tls_drbg, mbedtls_entropy_func, &tls_entropy,
                                  (const unsigned char *)"streamand", 9)) {
            logmsg("tls init failed\n");
            return -1;
        }
        tls_ready = 1;
    }
    if (need_ca && !ca_ready) { /* only for the tunnel: ~200 KB of certificates */
        mbedtls_x509_crt_init(&tls_ca);
        if (mbedtls_x509_crt_parse_file(&tls_ca, "app/native/assets/cacert.pem") < 0) {
            logmsg("CA bundle not loaded\n");
            return -1;
        }
        ca_ready = 1;
    }
    return 0;
}

/* SHA-256 of the peer's SubjectPublicKeyInfo (what the server's
 * `streamand cert` shows and what pairing saves) */
static int peer_spki(unsigned char out[32])
{
    const mbedtls_x509_crt *crt = mbedtls_ssl_get_peer_cert(&cn.ssl);
    unsigned char der[800];
    int n;
    if (!crt || (n = mbedtls_pk_write_pubkey_der((mbedtls_pk_context *)&crt->pk, der, sizeof der)) <= 0)
        return -1;
    return mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), der + sizeof der - n, n, out);
}

/* TLS over the TCP socket in cn.net.fd. hostname: check the certificate
 * against the CA bundle and that name (the tunnel); NULL: no CA, the caller
 * checks the key (home). */
static int tls_handshake(const char *hostname)
{
    int r;
    if (tls_init(hostname != NULL))
        return -1;
    cn.tls = 1;
    mbedtls_ssl_init(&cn.ssl);
    mbedtls_ssl_config_init(&cn.conf);
    if (mbedtls_ssl_config_defaults(&cn.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT))
        return -1;
    if (hostname) {
        mbedtls_ssl_conf_authmode(&cn.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&cn.conf, &tls_ca, NULL);
    } else
        mbedtls_ssl_conf_authmode(&cn.conf, MBEDTLS_SSL_VERIFY_NONE); /* the pin decides, below */
    mbedtls_ssl_conf_rng(&cn.conf, mbedtls_ctr_drbg_random, &tls_drbg);
    mbedtls_ssl_conf_read_timeout(&cn.conf, 8000); /* handshake and upgrade */
    if (mbedtls_ssl_setup(&cn.ssl, &cn.conf) || (hostname && mbedtls_ssl_set_hostname(&cn.ssl, hostname)))
        return -1;
    mbedtls_ssl_set_bio(&cn.ssl, &cn.net, mbedtls_net_send, NULL, mbedtls_net_recv_timeout);
    while ((r = mbedtls_ssl_handshake(&cn.ssl))) {
        char e[100];
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        mbedtls_strerror(r, e, sizeof e);
        logmsg("TLS handshake: %s\n", e);
        return -1;
    }
    return 0;
}

/* the server at home: TLS, and its key must be the pinned one */
static int connect_lan(const char *host, int port, int timeout_ms, int check_pin)
{
    char hp[65];
    cn.net.fd = tcp_connect(host, port, timeout_ms);
    if (cn.net.fd < 0)
        return -1;
    if (tls_handshake(NULL) || peer_spki(g_spki))
        goto fail;
    if (check_pin) {
        hex(g_spki, 32, hp);
        if (strcmp(hp, g_conf.pin)) {
            logmsg("%s:%d: NOT our server (its key changed?): pair again\n", host, port);
            goto fail;
        }
    }
    mbedtls_ssl_conf_read_timeout(&cn.conf, 2); /* see the comment on top */
    logmsg("%s:%d: TLS %s %s\n", host, port, mbedtls_ssl_get_version(&cn.ssl),
           mbedtls_ssl_get_ciphersuite(&cn.ssl));
    return 0;
fail:
    conn_close();
    return -1;
}

/* wss://host[:port]/path: TLS handshake, then the WebSocket upgrade */
static int connect_remote(void)
{
    char host[200], path[200] = "/", req[800], resp[2048], key[32];
    unsigned char nonce[16];
    const char *h = g_conf.remote + 6, *slash;
    int port = 443;
    size_t hl, kl, n = 0;

    if (strncmp(g_conf.remote, "wss://", 6))
        return -1;
    slash = strchr(h, '/');
    hl = slash ? (size_t)(slash - h) : strlen(h);
    if (hl >= sizeof host)
        return -1;
    memcpy(host, h, hl);
    host[hl] = 0;
    if (slash)
        snprintf(path, sizeof path, "%s", slash);
    if (strchr(host, ':')) {
        port = atoi(strchr(host, ':') + 1);
        *strchr(host, ':') = 0;
    }
    cn.net.fd = tcp_connect(host, port, 8000);
    if (cn.net.fd < 0) {
        logmsg("remote %s:%d: no TCP connection\n", host, port);
        return -1;
    }
    if (tls_handshake(host))
        goto fail;
    mbedtls_ctr_drbg_random(&tls_drbg, nonce, sizeof nonce);
    mbedtls_base64_encode((unsigned char *)key, sizeof key, &kl, nonce, sizeof nonce);
    snprintf(req, sizeof req,
             "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nAuthorization: Bearer %s\r\n"
             "User-Agent: StreamAnd-bb10\r\n\r\n",
             path, host, key, g_conf.token);
    if (io_write((const unsigned char *)req, strlen(req)))
        goto fail;
    /* byte by byte: the server's first messages may follow the headers at once */
    while (n < sizeof resp - 1) {
        if (io_read((unsigned char *)resp + n, 1) < 0)
            goto fail;
        n++;
        if (n >= 4 && !memcmp(resp + n - 4, "\r\n\r\n", 4))
            break;
    }
    resp[n] = 0;
    if (strncmp(resp, "HTTP/1.1 101", 12)) {
        resp[strcspn(resp, "\r\n")] = 0;
        logmsg("remote %s: upgrade refused: %s\n", host, resp);
        goto fail;
    }
    mbedtls_ssl_conf_read_timeout(&cn.conf, 2); /* see the comment on top */
    cn.ws = 1;
    cn.ws_left = 0;
    cn.ws_op = 2;
    logmsg("remote %s: TLS %s %s\n", host, mbedtls_ssl_get_version(&cn.ssl), mbedtls_ssl_get_ciphersuite(&cn.ssl));
    return 0;
fail:
    conn_close();
    return -1;
}

/* AUTH v2: key id, the server's challenge, the proof. 0 ok, -2 refused */
static int auth2(void)
{
    unsigned char m[2 + sizeof g_conf.keyid], in[15 + 32 + 32 + sizeof g_conf.keyid], mac[32], *body = NULL;
    unsigned char pin[32];
    size_t n = strlen(g_conf.keyid), cap = 0, len;
    int type, rc = -2;
    m[0] = 2;
    m[1] = n;
    memcpy(m + 2, g_conf.keyid, n);
    if (unhex(g_conf.pin, pin, 32) || send_msg(MSG_AUTH2, m, 2 + n))
        return -1;
    if (recv_msg(&type, &body, &cap, &len, 10000))
        rc = -1;
    else if (type != MSG_CHALLENGE || len != 32)
        logmsg("auth refused by the server\n"); /* it sent a notice instead */
    else {
        memcpy(in, "streamand-auth2", 15);
        memcpy(in + 15, body, 32);
        memcpy(in + 47, pin, 32);
        memcpy(in + 79, g_conf.keyid, n);
        hmac_sha256(g_conf.hubkey, strlen(g_conf.hubkey), in, 79 + n, mac);
        rc = send_msg(MSG_PROOF, mac, 32) ? -1 : 0;
    }
    free(body);
    return rc;
}

static char g_last_net_key[128];
static int g_last_remote = -1;

static void current_net_info(char *key, size_t keylen, int *is_cellular)
{
    netstatus_interface_details_t *d = NULL;
    netstatus_interface_type_t t;
    const char *name, *ip, *gw;
    key[0] = 0;
    *is_cellular = 0;
    if (netstatus_get_interface_details(NULL, &d) != BPS_SUCCESS || !d)
        return;
    t = netstatus_interface_get_type(d);
    *is_cellular = (t == NETSTATUS_INTERFACE_TYPE_CELLULAR || t == NETSTATUS_INTERFACE_TYPE_BLUETOOTH_DUN);
    name = netstatus_interface_get_name(d);
    ip = netstatus_interface_get_num_ip_addresses(d) > 0 ? netstatus_interface_get_ip_address(d, 0) : "";
    gw = netstatus_interface_get_num_ip_gateways(d) > 0 ? netstatus_interface_get_ip_gateway(d, 0) : "";
    snprintf(key, keylen, "%s|%s|%s", name ? name : "", ip ? ip : "", gw ? gw : "");
    netstatus_free_interface_details(&d);
}

int connect_server(const char *route)
{
    char net_key[128];
    int is_cellular = 0, prefer_remote, rc;
    memset(&cn, 0, sizeof cn);
    cn.net.fd = -1;
    current_net_info(net_key, sizeof net_key, &is_cellular);
    prefer_remote = streamand_prefer_remote(g_conf.host, g_conf.remote, is_cellular,
                                            net_key, g_last_net_key, g_last_remote);
    if (prefer_remote) {
        if (connect_remote() == 0)
            g_remote_mode = 1;
        else if (g_conf.host[0] && connect_lan(g_conf.host, g_conf.port, 800, 1) == 0)
            g_remote_mode = 0;
        else
            return -1;
    } else {
        if (g_conf.host[0] && connect_lan(g_conf.host, g_conf.port, 800, 1) == 0)
            g_remote_mode = 0;
        else if (g_conf.remote[0] && connect_remote() == 0)
            g_remote_mode = 1;
        else
            return -1;
    }
    pthread_mutex_lock(&g_send_lock);
    g_fd = cn.net.fd;
    pthread_mutex_unlock(&g_send_lock);
    if ((rc = auth2())) {
        conn_close();
        return rc;
    }
    snprintf(g_last_net_key, sizeof g_last_net_key, "%s", net_key);
    g_last_remote = g_remote_mode;
    send_msg(MSG_ROUTE, (const unsigned char *)route, strlen(route));
    logmsg("connected to %s, route %s\n", g_remote_mode ? "the tunnel" : g_conf.host, route);
    return 0;
}

/* ---------------------------------------------------------------- pairing */

int pair_with(const char *host, const char *code, const char *name, char *err, size_t errlen,
              char *fp, size_t fplen)
{
    char h[128], c[32], json[1024], pin[65];
    unsigned char msg[1 + 16 + 32 + 64], in[15 + 32 + 16 + 64], *body = NULL;
    size_t cn_len = 0, nl = strlen(name) < 64 ? strlen(name) : 63, cap = 0, len, i;
    int port = 3970, type, rc = -1;

    snprintf(h, sizeof h, "%s", host);
    if (strchr(h, ':')) {
        port = atoi(strchr(h, ':') + 1);
        *strchr(h, ':') = 0;
    }
    for (i = 0; code[i] && cn_len + 1 < sizeof c; i++) /* "abcd-efgh-jkm" -> "ABCDEFGHJKM" */
        if (isalnum((unsigned char)code[i]))
            c[cn_len++] = toupper((unsigned char)code[i]);
    c[cn_len] = 0;
    memset(&cn, 0, sizeof cn);
    cn.net.fd = -1;
    if (connect_lan(h, port, 4000, 0)) {
        snprintf(err, errlen, "Server %s:%d not reachable.", h, port);
        return -1;
    }
    pthread_mutex_lock(&g_send_lock);
    g_fd = cn.net.fd;
    pthread_mutex_unlock(&g_send_lock);
    msg[0] = 1;
    mbedtls_ctr_drbg_random(&tls_drbg, msg + 1, 16);
    memcpy(in, "streamand-pair1", 15);
    memcpy(in + 15, g_spki, 32);
    memcpy(in + 47, msg + 1, 16);
    memcpy(in + 63, name, nl);
    hmac_sha256(c, cn_len, in, 63 + nl, msg + 17);
    memcpy(msg + 49, name, nl);
    logmsg("pairing as \"%s\"\n", name);
    if (send_msg(MSG_PAIR, msg, 49 + nl)) {
        snprintf(err, errlen, "Connection lost (sending).");
        goto out;
    }
    rc = recv_msg(&type, &body, &cap, &len, 10000);
    if (rc) {
        logmsg("pairing: no answer (%d)\n", rc);
        snprintf(err, errlen, "Connection lost (no answer).");
        rc = -1;
        goto out;
    }
    rc = -1;
    logmsg("pairing: answer type %d, %u bytes, status %d\n", type, (unsigned)len, len ? body[0] : -1);
    if (type != MSG_PAIRED || len < 2 || body[0] != 0) {
        snprintf(err, errlen, "Wrong or expired code: make a new one with streamand pair.");
        goto out;
    }
    snprintf(json, sizeof json, "%s", (char *)body + 1);
    hex(g_spki, 32, pin);
    {
        char got[65] = "";
        json_str(json, "pin", got, sizeof got);
        if (strcmp(got, pin)) { /* what the server says its key is must be what we saw */
            logmsg("pairing: server says pin %s, we saw %s\n", got, pin);
            snprintf(err, errlen, "The server's key does not match: pairing cancelled.");
            goto out;
        }
    }
    snprintf(g_conf.host, sizeof g_conf.host, "%s", h);
    g_conf.port = json_int(json, "port", port);
    snprintf(g_conf.pin, sizeof g_conf.pin, "%s", pin);
    if (json_str(json, "keyid", g_conf.keyid, sizeof g_conf.keyid) ||
        json_str(json, "hubkey", g_conf.hubkey, sizeof g_conf.hubkey)) {
        snprintf(err, errlen, "Invalid answer from the server.");
        goto out;
    }
    json_str(json, "remote", g_conf.remote, sizeof g_conf.remote);
    json_str(json, "token", g_conf.token, sizeof g_conf.token);
    if (write_config()) {
        logmsg("pairing: settings not saved: %s\n", strerror(errno));
        snprintf(err, errlen, "Settings could not be saved.");
        goto out;
    }
    for (i = 0; i < 8 && fplen > 40; i++) /* as `streamand cert`: AAAA:BBBB:... */
        snprintf(fp + i * 5, fplen - i * 5, "%.4s%s", pin + 4 * i, i < 7 ? ":" : "");
    for (i = 0; fp[i]; i++)
        fp[i] = toupper((unsigned char)fp[i]);
    logmsg("paired as %s with %s:%d\n", g_conf.keyid, h, g_conf.port);
    rc = 0;
out:
    free(body);
    conn_close();
    return rc;
}
