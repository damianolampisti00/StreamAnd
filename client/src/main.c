/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The StreamAnd authors
 *
 * StreamAnd client for BlackBerry 10: shows an Android app that runs on a
 * real device at home, streamed by the StreamAnd server (protocol:
 * docs/protocol.md).
 *
 * Threads:
 *  - main: BPS events (keyboard, touch, navigator), GL upload + YUV->RGB
 *    shader, draws only when something changed; sends INPUT when the touch
 *    changes (and a keepalive every 2 s).
 *  - network: (re)connects, receives FRAME (latest wins, ACKed on arrival)
 *    and AUDIO / AUDIO_OPUS (into the audio ring).
 *  - decode: JPEG straight to Y/U/V planes (libjpeg-turbo NEON), regions
 *    pasted on the last whole picture.
 *  - audio: QSA playback at the server's rate with a short buffer; trims the
 *    ring when it grows (clock drift, bursts), plays silence when it runs dry.
 *
 * Keys: the keyboard types into the app (symbols as the phone produces them,
 * Alt included); Alt+Backspace = Android BACK, Alt+Space = bring the app back
 * to the front. Touch works on the whole picture.
 *
 * Settings: data/streamand.conf (written with empty values on first start):
 *   host=, port=     the server at home (LAN, plain TCP; port 3970)
 *   remote=, token=  away from home: wss://host/path and its bearer token
 *   hubkey=          this app's secret (the server's hub_keys line)
 *   keyid=           that line's id (default "android")
 *   profile=         the server's app profile (default: the server's default)
 * Each connection tries the home server first (short timeout), then the
 * remote one, and opens with AUTH signed with the hubkey.
 * Log: data/client.log.
 */
#include <bps/bps.h>
#include <bps/event.h>
#include <bps/navigator.h>
#include <bps/screen.h>
#include <screen/screen.h>
#include <sys/keycodes.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <sys/asoundlib.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <resolv.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <clipboard/clipboard.h>
#include <opus/opus.h> /* third_party/build_opus.sh: libopus 1.5.2, fixed point */
#include "jpeglib.h"
#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/md.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"

/* ------------------------------------------------------------------ util */

static FILE *g_log;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void logmsg(const char *fmt, ...)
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

static void put_u16(unsigned char *p, uint16_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static void put_u32(unsigned char *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static uint32_t get_u32(const unsigned char *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t get_u16(const unsigned char *p)
{
    return p[0] | p[1] << 8;
}

/* ---------------------------------------------------------------- shared */

static char g_host[128];              /* LAN server, or empty */
static int g_port = 3970;
static char g_remote[256];            /* wss://host[:port]/path, or empty */
static char g_token[128];
static char g_hubkey[128];            /* signs AUTH; never sent itself */
static char g_keyid[64] = "android";  /* the hubkey's id on the server */
static char g_route[80] = "android";  /* ROUTE: "android" or "android:<profile>" */
static volatile int g_remote_mode;    /* current connection goes through it */

static volatile int g_quit;
static volatile int g_active = 1;     /* app in foreground: stay connected */
/* Threads idle in the background wait here instead of polling every 100 ms
 * (standbymon, 2026-10-14: the minimised app woke the phone ~600 times a
 * minute). set_active() and quit_all() wake them. */
static pthread_mutex_t g_act_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_act_c = PTHREAD_COND_INITIALIZER;

static unsigned g_act_gen; /* bumps on every change of g_active */
static double g_last_input; /* now_ms() of the last touch or key sent */

static void set_active(int a)
{
    pthread_mutex_lock(&g_act_m);
    if (g_active != a)
        g_act_gen++;
    g_active = a;
    pthread_cond_broadcast(&g_act_c);
    pthread_mutex_unlock(&g_act_m);
}

/*
 * Waits until g_active has stayed 1 for ms milliseconds; returns 0 then,
 * -1 if it went to 0 (or quit). At launch the navigator reports thumbnail
 * and then full screen within the same second: the app connected, dropped
 * and connected again, and the server started the tablet session twice.
 */
static int settle_active(int ms)
{
    struct timespec ts;
    unsigned gen;
    int rc = 0;
    pthread_mutex_lock(&g_act_m);
    for (;;) {
        gen = g_act_gen;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += ms % 1000 * 1000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        while (g_active && !g_quit && gen == g_act_gen)
            if (pthread_cond_timedwait(&g_act_c, &g_act_m, &ts) == ETIMEDOUT)
                break;
        if (!g_active || g_quit) {
            rc = -1;
            break;
        }
        if (gen == g_act_gen)
            break; /* stable for the whole time */
    }
    pthread_mutex_unlock(&g_act_m);
    return rc;
}

static void wait_active(void)
{
    pthread_mutex_lock(&g_act_m);
    while (!g_active && !g_quit)
        pthread_cond_wait(&g_act_c, &g_act_m);
    pthread_mutex_unlock(&g_act_m);
}
static volatile int g_connected;
static volatile int g_redraw = 1;     /* main loop: draw on the next tick */
static char g_title[160];             /* app title from HELLO */
static volatile int g_audio_rate;     /* from HELLO; 0 until known */

static int g_fd = -1;
static pthread_mutex_t g_send_lock = PTHREAD_MUTEX_INITIALIZER;

/* frame mailbox: network -> decode thread (latest wins, except regions:
 * screen 3 covers only part of the picture, so it is never replaced) */
static struct {
    pthread_mutex_t m;
    pthread_cond_t c;      /* a frame arrived, or the slot became free */
    unsigned char *data;   /* JPEG */
    size_t len, cap;
    int screen, full;
    int fw, fh, rx, ry;    /* screen 3: whole picture size, region position */
} fbox = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, 0, 0, 0, 0 };

#define CAP_REGIONS 1      /* CAPS (type 21): this client understands FRAME screen 3 */
#define CAP_HALF 2         /* ... and screen 4 (a region at half size, scaled up here) */
#define CAP_COMPOSITE 4    /* ... and screen 5 (a row move plus several regions: scrolling) */
#define CAP_ODD_MOVE 8     /* ... whose move may be by an odd number of rows */
#define CAP_OPUS 16        /* AUDIO_OPUS (type 23) instead of PCM: ~150 kbit/s, not 1.5 Mbit/s */

static OpusDecoder *g_opus;
static opus_int16 g_opus_pcm[5760 * 2]; /* the longest Opus packet: 120 ms */
#define IS_REGION(s) ((s) >= 3 && (s) <= 5) /* partial updates: never replaced */
#define HAS_XY(s) ((s) == 3 || (s) == 4)

/* audio ring: network -> audio thread, interleaved s16 stereo */
#define RING_BYTES (32768 * 4) /* 1 s at 32 kHz */
static struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    unsigned char buf[RING_BYTES];
    size_t rd, fill;
} ring = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };

static struct {
    volatile unsigned frames_rx, frames_decoded, frames_shown, frames_replaced, audio_pkts, underruns, trims;
    volatile double ratio_sum;
    volatile unsigned ratio_n;
    volatile double decode_ms;
} st;

/* ------------------------------------------------------------- transport */

/*
 * At home: plain TCP to host:port. Away: a WebSocket over TLS (wss://) to
 * the server's bridge through a tunnel, carrying the same byte stream
 * (downlink: binary messages of any size, read as one stream; uplink: one
 * masked binary message per protocol message).
 *
 * mbedTLS contexts are not thread-safe, so every TLS call runs under
 * g_send_lock. The network thread waits for data in select() without the
 * lock and reads with a 2 ms timeout, so INPUT from the main thread never
 * waits behind a read.
 */
static struct {
    int tls, ws;
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    uint64_t ws_left;   /* payload bytes left in the current downlink frame */
    int ws_op;
} cn;

static mbedtls_entropy_context tls_entropy;
static mbedtls_ctr_drbg_context tls_drbg;
static mbedtls_x509_crt tls_ca;
static int tls_ready;
static uint32_t ws_mask_state = 0x9e3779b9;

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

/* one masked WebSocket frame; the caller holds g_send_lock */
static int ws_write_frame(int op, const unsigned char *p, size_t n)
{
    unsigned char f[8 + 125];
    size_t i;
    if (n > 125)
        return -1;
    ws_mask_state ^= ws_mask_state << 13; /* xorshift: masking is not security */
    ws_mask_state ^= ws_mask_state >> 17;
    ws_mask_state ^= ws_mask_state << 5;
    f[0] = 0x80 | op;
    f[1] = 0x80 | n;
    put_u32(f + 2, ws_mask_state);
    for (i = 0; i < n; i++)
        f[6 + i] = p[i] ^ f[2 + (i & 3)];
    return io_write(f, 6 + n);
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

static int recv_all(unsigned char *p, size_t n)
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

static int send_msg(int type, const unsigned char *payload, size_t n)
{
    unsigned char small[64], *buf = small;
    int rc = -1;
    if (n + 5 > sizeof small && !(buf = malloc(n + 5))) /* CLIPBOARD, AUTH */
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

/*
 * AUTH (type 20), the first message of every connection: u8 version 1 ·
 * u8 n · key id · u64 unix time · 16-byte nonce · HMAC-SHA256(hubkey,
 * "s3ds-auth1" + all of the above). The hub refuses old times and reused
 * nonces, so a recorded AUTH can't be played back. (The magic string is part
 * of protocol v1 and keeps its historical name.)
 */
static int send_auth(void)
{
    static const char magic[] = "s3ds-auth1";
    unsigned char m[2 + sizeof g_keyid + 8 + 16 + 32], in[sizeof magic - 1 + sizeof m - 32];
    size_t n = strlen(g_keyid), body = 2 + n + 8 + 16;
    uint64_t t = (uint64_t)time(NULL);
    int fd, i;
    if (!g_hubkey[0]) {
        logmsg("no hubkey= in streamand.conf: the hub will refuse us\n");
        return -1;
    }
    m[0] = 1;
    m[1] = n;
    memcpy(m + 2, g_keyid, n);
    for (i = 0; i < 8; i++)
        m[2 + n + i] = t >> (8 * i);
    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, m + 10 + n, 16) != 16) { /* time + clock still make it unique */
        double c = now_ms();
        memcpy(m + 10 + n, &c, sizeof c);
        memcpy(m + 18 + n, &t, sizeof t);
    }
    if (fd >= 0)
        close(fd);
    memcpy(in, magic, sizeof magic - 1);
    memcpy(in + sizeof magic - 1, m, body);
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)g_hubkey,
                        strlen(g_hubkey), in, sizeof magic - 1 + body, m + body))
        return -1;
    return send_msg(20, m, body + 32);
}

static void send_route(void)
{
    send_msg(17, (const unsigned char *)g_route, strlen(g_route)); /* ROUTE: right after AUTH */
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

static void conn_close(void)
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

/* wss://host[:port]/path: TLS handshake, then the WebSocket upgrade */
static int connect_remote(void)
{
    char host[200], path[200] = "/", req[800], resp[2048], key[32];
    unsigned char nonce[16];
    const char *h = g_remote + 6, *slash;
    int port = 443, r;
    size_t hl, kl, n = 0;

    if (strncmp(g_remote, "wss://", 6))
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

    if (!tls_ready) {
        mbedtls_entropy_init(&tls_entropy);
        mbedtls_ctr_drbg_init(&tls_drbg);
        mbedtls_x509_crt_init(&tls_ca);
        if (mbedtls_ctr_drbg_seed(&tls_drbg, mbedtls_entropy_func, &tls_entropy,
                                  (const unsigned char *)"streamand", 9)
            || mbedtls_x509_crt_parse_file(&tls_ca, "app/native/assets/cacert.pem") < 0) {
            logmsg("tls init failed\n");
            return -1;
        }
        tls_ready = 1;
    }

    cn.net.fd = tcp_connect(host, port, 8000);
    if (cn.net.fd < 0) {
        logmsg("remote %s:%d: no TCP connection\n", host, port);
        return -1;
    }
    cn.tls = 1;
    mbedtls_ssl_init(&cn.ssl);
    mbedtls_ssl_config_init(&cn.conf);
    if (mbedtls_ssl_config_defaults(&cn.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT))
        goto fail;
    mbedtls_ssl_conf_authmode(&cn.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&cn.conf, &tls_ca, NULL);
    mbedtls_ssl_conf_rng(&cn.conf, mbedtls_ctr_drbg_random, &tls_drbg);
    mbedtls_ssl_conf_read_timeout(&cn.conf, 8000); /* handshake and upgrade */
    if (mbedtls_ssl_setup(&cn.ssl, &cn.conf) || mbedtls_ssl_set_hostname(&cn.ssl, host))
        goto fail;
    mbedtls_ssl_set_bio(&cn.ssl, &cn.net, mbedtls_net_send, NULL, mbedtls_net_recv_timeout);
    while ((r = mbedtls_ssl_handshake(&cn.ssl))) {
        char e[100];
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        mbedtls_strerror(r, e, sizeof e);
        logmsg("remote %s: TLS handshake: %s\n", host, e);
        goto fail;
    }

    mbedtls_ctr_drbg_random(&tls_drbg, nonce, sizeof nonce);
    mbedtls_base64_encode((unsigned char *)key, sizeof key, &kl, nonce, sizeof nonce);
    snprintf(req, sizeof req,
             "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nAuthorization: Bearer %s\r\n"
             "User-Agent: StreamAnd-bb10\r\n\r\n",
             path, host, key, g_token);
    if (io_write((const unsigned char *)req, strlen(req)))
        goto fail;
    /* byte by byte: the hub's first messages follow the headers at once */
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
    logmsg("remote %s: TLS %s %s\n", host, mbedtls_ssl_get_version(&cn.ssl),
           mbedtls_ssl_get_ciphersuite(&cn.ssl));
    return 0;
fail:
    conn_close();
    return -1;
}

/* home server first (quick timeout), then the remote one if configured */
static int connect_server(void)
{
    memset(&cn, 0, sizeof cn);
    cn.net.fd = g_host[0] ? tcp_connect(g_host, g_port, 800) : -1;
    if (cn.net.fd >= 0) {
        g_remote_mode = 0;
        return 0;
    }
    if (g_remote[0] && connect_remote() == 0) {
        g_remote_mode = 1;
        return 0;
    }
    cn.net.fd = -1;
    return -1;
}

static void ring_put(const unsigned char *p, size_t n)
{
    pthread_mutex_lock(&ring.m);
    if (n > RING_BYTES - ring.fill) { /* full: drop the oldest */
        size_t drop = n - (RING_BYTES - ring.fill);
        ring.rd = (ring.rd + drop) % RING_BYTES;
        ring.fill -= drop;
    }
    while (n) {
        size_t wr = (ring.rd + ring.fill) % RING_BYTES;
        size_t chunk = RING_BYTES - wr < n ? RING_BYTES - wr : n;
        memcpy(ring.buf + wr, p, chunk);
        ring.fill += chunk;
        p += chunk;
        n -= chunk;
    }
    pthread_cond_signal(&ring.c);
    pthread_mutex_unlock(&ring.m);
}

/*
 * CLIPBOARD (type 19): the phone's clipboard text goes to the device's on
 * every connection, i.e. each time the app comes to the front (it
 * disconnects in the background). In the app: long press, Paste. No polling;
 * the text itself is never logged.
 */
static void send_clipboard(void)
{
    char *data = NULL;
    unsigned int n = get_clipboard_data("text/plain", &data);
    if (data && n > 0 && n != (unsigned int)-1) {
        while (n > 0 && data[n - 1] == 0)
            n--;
        if (n > 0 && n <= 4000) {
            send_msg(19, (const unsigned char *)data, n);
            logmsg("clipboard sent (%u bytes)\n", n);
        }
    }
    free(data);
}

static void *net_thread(void *arg)
{
    unsigned char hdr[5], *body = NULL;
    size_t cap = 0;
    (void)arg;
    while (!g_quit) {
        if (!g_active) {
            wait_active();
            continue;
        }
        if (settle_active(250))
            continue;
        if (connect_server() < 0) {
            logmsg("connect %s:%d%s failed\n", g_host, g_port, g_remote[0] ? " and remote" : "");
            sleep(1);
            continue;
        }
        logmsg("connected to %s\n", g_remote_mode ? g_remote : g_host);
        pthread_mutex_lock(&g_send_lock);
        g_fd = cn.net.fd;
        pthread_mutex_unlock(&g_send_lock);
        g_connected = 1;
        send_auth();
        send_route();
        {
            unsigned char caps[4];
            put_u32(caps, CAP_REGIONS | CAP_HALF | CAP_COMPOSITE | CAP_ODD_MOVE | CAP_OPUS);
            send_msg(21, caps, 4); /* CAPS: the server may send regions */
        }
        send_clipboard();
        while (!g_quit && g_active) {
            uint32_t len;
            if (recv_all(hdr, 5))
                break;
            len = get_u32(hdr);
            if (len < 1 || len > 2 * 1024 * 1024) {
                logmsg("bad length %u\n", len);
                break;
            }
            if (cap < len) {
                cap = len * 2;
                body = realloc(body, cap);
            }
            if (recv_all(body, len - 1))
                break;
            switch (hdr[4]) {
            case 1: /* HELLO, optionally followed by the app's title */
                if (len - 1 >= 8) {
                    size_t tl = len - 1 - 8 < sizeof g_title - 1 ? len - 1 - 8 : sizeof g_title - 1;
                    pthread_mutex_lock(&ring.m);
                    g_audio_rate = get_u32(body + 2);
                    pthread_cond_signal(&ring.c); /* the audio thread may be waiting for a rate */
                    pthread_mutex_unlock(&ring.m);
                    if (g_opus) /* a new stream: no history from the last one */
                        opus_decoder_ctl(g_opus, OPUS_RESET_STATE);
                    memcpy(g_title, body + 8, tl);
                    g_title[tl] = 0;
                    logmsg("HELLO v%u, audio %d Hz, %s\n", get_u16(body), g_audio_rate, g_title);
                }
                break;
            case 2: /* FRAME: ack at once, the newest one wins */
                if (len - 1 > 9 && (!HAS_XY(body[4]) || len - 1 > 13)) {
                    unsigned char ack[4];
                    size_t hl = HAS_XY(body[4]) ? 13 : 9; /* regions: + u16 x, u16 y */
                    memcpy(ack, body, 4);
                    send_msg(11, ack, 4);
                    st.frames_rx++;
                    pthread_mutex_lock(&fbox.m);
                    /* a region waiting would be lost: wait for the decoder */
                    while (fbox.full && (IS_REGION(fbox.screen) || IS_REGION(body[4])) && !g_quit)
                        pthread_cond_wait(&fbox.c, &fbox.m);
                    if (fbox.full)
                        st.frames_replaced++;
                    if (fbox.cap < len) {
                        fbox.cap = len * 2;
                        fbox.data = realloc(fbox.data, fbox.cap);
                    }
                    fbox.len = len - 1 - hl;
                    memcpy(fbox.data, body + hl, fbox.len);
                    fbox.screen = body[4];
                    fbox.fw = get_u16(body + 5);
                    fbox.fh = get_u16(body + 7);
                    if (hl == 13) {
                        fbox.rx = get_u16(body + 9);
                        fbox.ry = get_u16(body + 11);
                    }
                    fbox.full = 1;
                    pthread_cond_broadcast(&fbox.c);
                    pthread_mutex_unlock(&fbox.m);
                }
                break;
            case 4: /* MODE: 1 = an Android app (the keyboard always types text here) */
                if (len - 1 >= 1)
                    logmsg("mode %d\n", body[0]);
                break;
            case 3: /* AUDIO */
                if (len - 1 >= 6) {
                    size_t n = get_u16(body + 4) * 4;
                    if (n <= len - 1 - 6)
                        ring_put(body + 6, n);
                    st.audio_pkts++;
                }
                break;
            case 23: /* AUDIO_OPUS: u32 seq, one packet at 48 kHz stereo */
                if (len - 1 > 4) {
                    int err, n;
                    if (!g_opus && !(g_opus = opus_decoder_create(48000, 2, &err)))
                        logmsg("opus decoder: %d\n", err);
                    if (g_opus) {
                        n = opus_decode(g_opus, body + 4, len - 1 - 4, g_opus_pcm, 5760, 0);
                        if (n > 0)
                            ring_put((const unsigned char *)g_opus_pcm, n * 4);
                    }
                    st.audio_pkts++;
                }
                break;
            }
        }
        logmsg("disconnected\n");
        g_connected = 0;
        conn_close();
        if (!g_quit && g_active)
            sleep(1);
    }
    return NULL;
}

/* ----------------------------------------------------------------- audio */

static void *audio_thread(void *arg)
{
    snd_pcm_t *h = NULL;
    int rate = 0, frag = 0, buffering = 1, target = 5, trim_at = 20;
    size_t n_in = 0, n_out;
    double acc = 0, dry_since = 0, max_dev = 0.005;
    unsigned char *buf = NULL, *inb = NULL;
    (void)arg;
    while (!g_quit) {
        size_t got;
        if (!g_active) { /* in the background: no silence to play, free the device */
            if (h) {
                snd_pcm_close(h);
                h = NULL;
                logmsg("audio closed (background)\n");
            }
            pthread_mutex_lock(&ring.m); /* stale audio would add latency later */
            ring.rd = ring.fill = 0;
            pthread_mutex_unlock(&ring.m);
            buffering = 1;
            wait_active();
            continue;
        }
        if (!h) {
            snd_pcm_channel_params_t pp;
            snd_pcm_channel_setup_t su;
            int card, dev, rc;
            /* no sound from this server (e.g. an Android app without audio):
             * sleep until a HELLO brings a rate (it signals ring.c); until
             * 2026-10-18 this polled 20 times a second */
            pthread_mutex_lock(&ring.m);
            while (!g_audio_rate && !g_quit)
                pthread_cond_wait(&ring.c, &ring.m);
            pthread_mutex_unlock(&ring.m);
            if (g_quit)
                break;
            if (!g_active)
                continue;
            rate = g_audio_rate;
            if ((rc = snd_pcm_open_preferred(&h, &card, &dev, SND_PCM_OPEN_PLAYBACK)) < 0) {
                logmsg("audio open: %s\n", snd_strerror(rc));
                h = NULL;
                sleep(2);
                continue;
            }
            memset(&pp, 0, sizeof pp);
            pp.mode = SND_PCM_MODE_BLOCK;
            pp.channel = SND_PCM_CHANNEL_PLAYBACK;
            pp.start_mode = SND_PCM_START_FULL;
            pp.stop_mode = SND_PCM_STOP_STOP;
            pp.buf.block.frag_size = 2048;
            pp.buf.block.frags_min = 1;
            pp.buf.block.frags_max = 2;      /* measured: 3 frags of 21.3 ms */
            pp.format.interleave = 1;
            pp.format.rate = rate;
            pp.format.voices = 2;
            pp.format.format = SND_PCM_SFMT_S16_LE;
            if ((rc = snd_pcm_plugin_params(h, &pp)) < 0) {
                logmsg("audio params: %s (%u)\n", snd_strerror(rc), pp.why_failed);
                snd_pcm_close(h);
                h = NULL;
                sleep(2);
                continue;
            }
            snd_pcm_plugin_prepare(h, SND_PCM_CHANNEL_PLAYBACK);
            memset(&su, 0, sizeof su);
            su.channel = SND_PCM_CHANNEL_PLAYBACK;
            snd_pcm_plugin_setup(h, &su);
            frag = su.buf.block.frag_size;
            buf = realloc(buf, frag);
            inb = realloc(inb, frag * 2 + 8);
            logmsg("audio %d Hz, frag %d x %d\n", su.format.rate, frag, su.buf.block.frags);
        }

        /*
         * Fill one output fragment from the ring. Wi-Fi delivers audio in
         * bursts (2026-10-13 on the Q5):
         *  - a 1-3 fragment ring gave a gap and then a trim on every late
         *    burst (1081 gaps in ~29 min);
         *  - hard trims at 10 fragments were still audible (~2/min);
         *  - 2% catch-up by dropping samples, switched on/off around a
         *    threshold, was audibly off-pitch (the ring sits right there).
         * Now, as RetroArch does: the playback speed follows the ring level
         * continuously, at most +-0.5% (inaudible), with linear
         * interpolation, aiming at 5 fragments (107 ms; 10 over the internet). After running dry,
         * silence until 3 fragments are queued; hard trim only past 20.
         */
        n_out = frag / 4;
        /* Video with sound (a browser): lip sync matters more than a rare
         * gap. With a 5-fragment target and +-0.5% the ring sat at 190-280 ms
         * for long stretches: after each Wi-Fi burst it took tens of seconds
         * to drain, and trims only came past 4 x target. */
        target = g_remote_mode ? 8 : 4;
        trim_at = target * 2;
        max_dev = 0.01;
        pthread_mutex_lock(&ring.m);
        if (ring.fill > (size_t)frag * trim_at) {
            size_t drop = ring.fill - frag * target;
            drop -= drop % 4;
            ring.rd = (ring.rd + drop) % RING_BYTES;
            ring.fill -= drop;
            st.trims++;
        }
        if (buffering && ring.fill >= (size_t)frag * (target * 3 / 5)) {
            buffering = 0;
            acc = 0;
        }
        got = 0;
        if (!buffering) {
            double lvl = (double)ring.fill / frag, r = 1.0 + max_dev * (lvl - target) / (target * 0.6);
            if (r > 1 + max_dev)
                r = 1 + max_dev;
            if (r < 1 - max_dev)
                r = 1 - max_dev;
            acc += n_out * r;
            n_in = (size_t)acc;
            acc -= n_in;
            st.ratio_sum += r;
            st.ratio_n++;
            /* n_in frames, plus one more to interpolate towards (not consumed) */
            if (ring.fill < (n_in + 1) * 4) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 30000000; /* QSA still holds ~2 fragments (42 ms) */
                if (ts.tv_nsec >= 1000000000) {
                    ts.tv_sec++;
                    ts.tv_nsec -= 1000000000;
                }
                pthread_cond_timedwait(&ring.c, &ring.m, &ts);
            }
            got = ring.fill < (n_in + 1) * 4 ? ring.fill - ring.fill % 4 : (n_in + 1) * 4;
            {
                size_t i = 0, rd = ring.rd;
                while (i < got) {
                    size_t chunk = RING_BYTES - rd < got - i ? RING_BYTES - rd : got - i;
                    memcpy(inb + i, ring.buf + rd, chunk);
                    rd = (rd + chunk) % RING_BYTES;
                    i += chunk;
                }
            }
            if (got == (n_in + 1) * 4) { /* enough: consume n_in frames */
                ring.rd = (ring.rd + n_in * 4) % RING_BYTES;
                ring.fill -= n_in * 4;
            } else { /* ran dry: play what there is, then rebuffer */
                ring.rd = (ring.rd + got) % RING_BYTES;
                ring.fill -= got;
            }
        }
        pthread_mutex_unlock(&ring.m);

        if (!buffering && got == (n_in + 1) * 4) {
            const int16_t *in = (const int16_t *)inb;
            int16_t *out = (int16_t *)buf;
            size_t k;
            for (k = 0; k < n_out; k++) {
                double x = (double)k * n_in / n_out, f;
                size_t i = (size_t)x;
                f = x - i;
                out[2 * k] = (int16_t)(in[2 * i] + (in[2 * i + 2] - in[2 * i]) * f);
                out[2 * k + 1] = (int16_t)(in[2 * i + 1] + (in[2 * i + 3] - in[2 * i + 1]) * f);
            }
        } else {
            if (got > (size_t)frag)
                got = frag;
            memcpy(buf, inb, got);
            memset(buf + got, 0, frag - got);
            if (!buffering && g_connected)
                st.underruns++; /* counts gaps, not silent fragments */
            buffering = 1;
        }

        if (snd_pcm_plugin_write(h, buf, frag) < frag) {
            snd_pcm_channel_status_t s;
            memset(&s, 0, sizeof s);
            s.channel = SND_PCM_CHANNEL_PLAYBACK;
            snd_pcm_plugin_status(h, &s);
            if (s.status == SND_PCM_STATUS_UNDERRUN || s.status == SND_PCM_STATUS_READY)
                snd_pcm_plugin_prepare(h, SND_PCM_CHANNEL_PLAYBACK);
        }
        if (g_audio_rate != rate) { /* server changed: reopen */
            snd_pcm_close(h);
            h = NULL;
            dry_since = 0;
        } else if (buffering && !got) {
            /* Nothing to play: the server sends no AUDIO while the app is
             * silent. After 2 s close the
             * device instead of writing silence every fragment, and sleep
             * until audio arrives (ring_put signals ring.c). */
            double now = now_ms();
            if (!dry_since)
                dry_since = now;
            else if (now - dry_since > 2000) {
                snd_pcm_close(h);
                h = NULL;
                dry_since = 0;
                logmsg("audio idle: device closed\n");
                pthread_mutex_lock(&ring.m);
                while (!ring.fill && g_active && !g_quit && g_audio_rate == rate)
                    pthread_cond_wait(&ring.c, &ring.m);
                pthread_mutex_unlock(&ring.m);
            }
        } else
            dry_since = 0;
    }
    if (h)
        snd_pcm_close(h);
    return NULL;
}

/* ------------------------------------------------------------------ JPEG */

struct jerr {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
};

static void jerr_exit(j_common_ptr c)
{
    longjmp(((struct jerr *)c->err)->jb, 1);
}

typedef struct {
    int w, h;      /* image */
    int pw, ph;    /* Y plane (whole MCUs) */
    int cw, ch;    /* chroma planes */
    unsigned char *y, *u, *v;
} yuv_t;

/* 4:2:0 JPEG -> Y/U/V planes, no colour conversion or upsampling */
static int decode_yuv(const unsigned char *jpg, size_t len, yuv_t *out)
{
    struct jpeg_decompress_struct ci;
    struct jerr je;
    JSAMPROW yr[16], ur[8], vr[8];
    JSAMPARRAY planes[3];
    int i, pw, ph, cw, ch;

    ci.err = jpeg_std_error(&je.pub);
    je.pub.error_exit = jerr_exit;
    if (setjmp(je.jb)) {
        jpeg_destroy_decompress(&ci);
        return -1;
    }
    jpeg_create_decompress(&ci);
    jpeg_mem_src(&ci, (unsigned char *)jpg, len);
    jpeg_read_header(&ci, TRUE);
    if (ci.num_components != 3 || ci.comp_info[0].h_samp_factor != 2 || ci.comp_info[0].v_samp_factor != 2) {
        jpeg_destroy_decompress(&ci);
        return -2;
    }
    ci.raw_data_out = TRUE;
    ci.do_fancy_upsampling = FALSE;
    ci.dct_method = JDCT_ISLOW;
    jpeg_start_decompress(&ci);
    pw = ci.comp_info[0].width_in_blocks * 8;
    ph = ci.comp_info[0].height_in_blocks * 8;
    cw = ci.comp_info[1].width_in_blocks * 8;
    ch = ci.comp_info[1].height_in_blocks * 8;
    if (pw != out->pw || ph != out->ph) {
        free(out->y);
        free(out->u);
        free(out->v);
        out->pw = pw;
        out->ph = ph;
        out->cw = cw;
        out->ch = ch;
        /* raw output always writes whole MCU rows: room for 16 extra lines */
        out->y = malloc(pw * (ph + 16));
        out->u = malloc(cw * (ch + 8));
        out->v = malloc(cw * (ch + 8));
    }
    out->w = ci.output_width;
    out->h = ci.output_height;
    planes[0] = yr;
    planes[1] = ur;
    planes[2] = vr;
    while (ci.output_scanline < ci.output_height) {
        int line = ci.output_scanline;
        for (i = 0; i < 16; i++)
            yr[i] = out->y + (line + i) * pw;
        for (i = 0; i < 8; i++) {
            ur[i] = out->u + (line / 2 + i) * cw;
            vr[i] = out->v + (line / 2 + i) * cw;
        }
        jpeg_read_raw_data(&ci, planes, 16);
    }
    jpeg_finish_decompress(&ci);
    jpeg_destroy_decompress(&ci);
    return 0;
}

/*
 * Decoded frames: decode thread -> main (latest wins). Decoding runs on the
 * second core: a 720x720 frame takes 12-17 ms on a Q5, and decoding in the
 * main loop capped the picture at ~14 fps with many frames replaced. Three
 * buffers: the decoder never writes the one waiting
 * (ready) or the one being uploaded (busy).
 */
static struct {
    pthread_mutex_t m;
    yuv_t buf[3];
    int screen[3];
    int ready, busy;
} dbox = { PTHREAD_MUTEX_INITIALIZER };

/* dst becomes a copy of src (planes reallocated when the size changes) */
static void yuv_copy(yuv_t *dst, const yuv_t *src)
{
    if (dst->pw != src->pw || dst->ph != src->ph) {
        free(dst->y);
        free(dst->u);
        free(dst->v);
        dst->pw = src->pw;
        dst->ph = src->ph;
        dst->cw = src->cw;
        dst->ch = src->ch;
        dst->y = malloc(src->pw * (src->ph + 16));
        dst->u = malloc(src->cw * (src->ch + 8));
        dst->v = malloc(src->cw * (src->ch + 8));
    }
    dst->w = src->w;
    dst->h = src->h;
    memcpy(dst->y, src->y, src->pw * src->ph);
    memcpy(dst->u, src->u, src->cw * src->ch);
    memcpy(dst->v, src->v, src->cw * src->ch);
}

/* a region (16-pixel aligned, from FRAME screen 3) into the whole picture */
static int yuv_paste(yuv_t *dst, const yuv_t *part, int x, int y)
{
    int r;
    if (x % 16 || y % 16 || part->w % 16 || part->h % 16 || x + part->w > dst->w || y + part->h > dst->h)
        return -1;
    for (r = 0; r < part->h; r++)
        memcpy(dst->y + (y + r) * dst->pw + x, part->y + r * part->pw, part->w);
    for (r = 0; r < part->h / 2; r++) {
        memcpy(dst->u + (y / 2 + r) * dst->cw + x / 2, part->u + r * part->cw, part->w / 2);
        memcpy(dst->v + (y / 2 + r) * dst->cw + x / 2, part->v + r * part->cw, part->w / 2);
    }
    return 0;
}

/* scrolling: rows y0..y1 of the picture move dy rows down (up if negative).
 * The destination rows are even; dy may be odd (Fennec scrolls by 17 px),
 * then the chroma rows move by dy / 2 rounded towards zero (half a chroma
 * row off at most, invisible on text). */
static int yuv_move(yuv_t *dst, int y0, int y1, int dy)
{
    int d0 = y0 + dy, d1 = y1 + dy, cdy = dy / 2, cn = (d1 - d0) / 2;
    if (!dy)
        return 0;
    if (d0 % 2 || d1 % 2 || d0 >= d1 || y0 < 0 || d0 < 0 || y1 > dst->h || d1 > dst->h ||
        d0 / 2 - cdy < 0 || d0 / 2 - cdy + cn > dst->ch)
        return -1;
    memmove(dst->y + d0 * dst->pw, dst->y + y0 * dst->pw, (d1 - d0) * dst->pw);
    memmove(dst->u + d0 / 2 * dst->cw, dst->u + (d0 / 2 - cdy) * dst->cw, cn * dst->cw);
    memmove(dst->v + d0 / 2 * dst->cw, dst->v + (d0 / 2 - cdy) * dst->cw, cn * dst->cw);
    return 0;
}

static int yuv_paste2x(yuv_t *dst, const yuv_t *part, int x, int y);

/* FRAME screen 5: i16 dy, u16 y0, u16 y1, u8 n, then n x (u16 x, u16 y,
 * u8 scale, u32 len, JPEG) */
static int apply_composite(yuv_t *canvas, yuv_t *part, const unsigned char *p, size_t len)
{
    const unsigned char *end = p + len;
    int n, k, rc;
    if (len < 7)
        return -1;
    rc = yuv_move(canvas, get_u16(p + 2), get_u16(p + 4), (int16_t)get_u16(p));
    n = p[6];
    p += 7;
    for (k = 0; k < n && rc == 0; k++) {
        int x, y, scale;
        uint32_t pl;
        if (end - p < 9)
            return -1;
        x = get_u16(p);
        y = get_u16(p + 2);
        scale = p[4];
        pl = get_u32(p + 5);
        p += 9;
        if ((uint32_t)(end - p) < pl || decode_yuv(p, pl, part))
            return -1;
        rc = scale == 2 ? yuv_paste2x(canvas, part, x, y) : yuv_paste(canvas, part, x, y);
        p += pl;
    }
    return rc;
}

/* one plane, w x h -> 2w x 2h with bilinear in-between samples */
static void up2_plane(unsigned char *dst, int dstride, const unsigned char *src, int sstride, int w, int h)
{
    int r, i;
    for (r = 0; r < h; r++) {
        const unsigned char *a = src + r * sstride, *b = src + (r + 1 < h ? r + 1 : r) * sstride;
        unsigned char *d0 = dst + 2 * r * dstride, *d1 = d0 + dstride;
        for (i = 0; i < w; i++) {
            int j = i + 1 < w ? i + 1 : i, p = a[i], q = a[j], s = b[i], t = b[j];
            d0[2 * i] = p;
            d0[2 * i + 1] = (p + q + 1) >> 1;
            d1[2 * i] = (p + s + 1) >> 1;
            d1[2 * i + 1] = (p + q + s + t + 2) >> 2;
        }
    }
}

/* a half-size region (FRAME screen 4, a video) into the picture at 2x */
static int yuv_paste2x(yuv_t *dst, const yuv_t *part, int x, int y)
{
    if (x % 16 || y % 16 || part->w % 2 || part->h % 2 || x + 2 * part->w > dst->w || y + 2 * part->h > dst->h)
        return -1;
    up2_plane(dst->y + y * dst->pw + x, dst->pw, part->y, part->pw, part->w, part->h);
    up2_plane(dst->u + y / 2 * dst->cw + x / 2, dst->cw, part->u, part->cw, part->w / 2, part->h / 2);
    up2_plane(dst->v + y / 2 * dst->cw + x / 2, dst->cw, part->v, part->cw, part->w / 2, part->h / 2);
    return 0;
}

static void *decode_thread(void *arg)
{
    unsigned char *jpg = NULL;
    size_t cap = 0;
    yuv_t canvas, part; /* the last whole picture, and a region before pasting */
    int have_canvas = 0;
    (void)arg;
    memset(&canvas, 0, sizeof canvas);
    memset(&part, 0, sizeof part);
    while (!g_quit) {
        size_t len;
        int scr, w, fw, fh, rx, ry, rc;
        double t0;
        pthread_mutex_lock(&fbox.m);
        while (!fbox.full && !g_quit)
            pthread_cond_wait(&fbox.c, &fbox.m); /* signalled per frame, and by quit_all() */
        { /* swap buffers instead of copying */
            unsigned char *t = jpg;
            size_t tc = cap;
            jpg = fbox.data;
            cap = fbox.cap;
            fbox.data = t;
            fbox.cap = tc;
        }
        len = fbox.len;
        scr = fbox.screen;
        fw = fbox.fw;
        fh = fbox.fh;
        rx = fbox.rx;
        ry = fbox.ry;
        fbox.full = 0;
        pthread_cond_broadcast(&fbox.c); /* the network may be waiting to queue a region */
        pthread_mutex_unlock(&fbox.m);
        if (!g_active)
            have_canvas = 0; /* disconnected: the server starts again with a whole frame */
        if (g_quit || !len || !g_active)
            continue;

        pthread_mutex_lock(&dbox.m);
        for (w = 0; w == dbox.ready || w == dbox.busy; w++)
            ;
        pthread_mutex_unlock(&dbox.m);
        t0 = now_ms();
        if (IS_REGION(scr)) {
            rc = -1;
            if (!have_canvas || canvas.w != fw || canvas.h != fh)
                ;
            else if (scr == 5)
                rc = apply_composite(&canvas, &part, jpg, len);
            else if (decode_yuv(jpg, len, &part) == 0)
                rc = scr == 4 ? yuv_paste2x(&canvas, &part, rx, ry) : yuv_paste(&canvas, &part, rx, ry);
            if (rc) {
                /* the picture no longer matches the server's idea of it:
                 * REFRESH asks for a whole frame */
                logmsg("partial frame (screen %d) dropped%s\n", scr, have_canvas ? ": refresh" : "");
                if (have_canvas) /* once, until the whole frame comes */
                    send_msg(22, (const unsigned char *)"", 0);
                have_canvas = 0;
                continue;
            }
            yuv_copy(&dbox.buf[w], &canvas);
            scr = 2;
        } else {
            rc = decode_yuv(jpg, len, &dbox.buf[w]);
            if (rc == 0 && scr == 2) { /* regions may follow */
                yuv_copy(&canvas, &dbox.buf[w]);
                have_canvas = 1;
            }
        }
        if (rc == 0) {
            st.decode_ms += now_ms() - t0;
            st.frames_decoded++;
            pthread_mutex_lock(&dbox.m);
            if (dbox.ready >= 0)
                st.frames_replaced++;
            dbox.ready = w;
            dbox.screen[w] = scr;
            pthread_mutex_unlock(&dbox.m);
        }
    }
    return NULL;
}

/* -------------------------------------------------------------------- GL */

static screen_context_t g_sctx;
static screen_window_t g_win;
static EGLDisplay g_dpy;
static EGLSurface g_surf;
static EGLContext g_ctx;
static int g_sw, g_sh;
static GLuint g_prog, g_tex[3];
static int g_tex_w, g_tex_h;

static int gl_init(void)
{
    int usage = SCREEN_USAGE_OPENGL_ES2, fmt = SCREEN_FORMAT_RGBX8888, size[2];
    int idle = SCREEN_IDLE_MODE_KEEP_AWAKE;
    EGLint n, cfg_attr[] = { EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                             EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                             EGL_NONE };
    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLConfig cfg;

    if (screen_create_context(&g_sctx, 0) || screen_create_window(&g_win, g_sctx))
        return -1;
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_USAGE, &usage);
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_FORMAT, &fmt);
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_IDLE_MODE, &idle);
    if (screen_create_window_buffers(g_win, 2))
        return -2;
    screen_get_window_property_iv(g_win, SCREEN_PROPERTY_BUFFER_SIZE, size);
    g_sw = size[0];
    g_sh = size[1];
    screen_request_events(g_sctx);

    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g_dpy, NULL, NULL))
        return -3;
    eglBindAPI(EGL_OPENGL_ES_API);
    if (!eglChooseConfig(g_dpy, cfg_attr, &cfg, 1, &n) || n < 1)
        return -4;
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    g_surf = eglCreateWindowSurface(g_dpy, cfg, (EGLNativeWindowType)g_win, NULL);
    if (g_ctx == EGL_NO_CONTEXT || g_surf == EGL_NO_SURFACE)
        return -5;
    if (!eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx))
        return -6;
    eglSwapInterval(g_dpy, 1);
    return 0;
}

static const char *VS =
    "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;\n"
    "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
/* JPEG YCbCr is full-range BT.601 */
static const char *FS =
    "precision mediump float; varying vec2 v_uv;\n"
    "uniform sampler2D t_y, t_u, t_v;\n"
    "void main() {\n"
    "  float y = texture2D(t_y, v_uv).r;\n"
    "  float u = texture2D(t_u, v_uv).r - 0.5;\n"
    "  float v = texture2D(t_v, v_uv).r - 0.5;\n"
    "  gl_FragColor = vec4(y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u, 1.0);\n"
    "}\n";

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        logmsg("shader: %s\n", log);
    }
    return s;
}

static void yuv_setup(void)
{
    int i;
    g_prog = glCreateProgram();
    glAttachShader(g_prog, compile(GL_VERTEX_SHADER, VS));
    glAttachShader(g_prog, compile(GL_FRAGMENT_SHADER, FS));
    glBindAttribLocation(g_prog, 0, "a_pos");
    glBindAttribLocation(g_prog, 1, "a_uv");
    glLinkProgram(g_prog);
    glUseProgram(g_prog);
    glUniform1i(glGetUniformLocation(g_prog, "t_y"), 0);
    glUniform1i(glGetUniformLocation(g_prog, "t_u"), 1);
    glUniform1i(glGetUniformLocation(g_prog, "t_v"), 2);
    glGenTextures(3, g_tex);
    for (i = 0; i < 3; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, g_tex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
}

static void yuv_upload(const yuv_t *f)
{
    if (f->pw != g_tex_w || f->ph != g_tex_h) {
        glActiveTexture(GL_TEXTURE0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->pw, f->ph, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->y);
        glActiveTexture(GL_TEXTURE1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->cw, f->ch, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->u);
        glActiveTexture(GL_TEXTURE2);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->cw, f->ch, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->v);
        g_tex_w = f->pw;
        g_tex_h = f->ph;
        return;
    }
    glActiveTexture(GL_TEXTURE0);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->pw, f->ph, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->y);
    glActiveTexture(GL_TEXTURE1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->cw, f->ch, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->u);
    glActiveTexture(GL_TEXTURE2);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->cw, f->ch, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->v);
}

/* where the picture sits on screen, in window pixels (top-left origin) */
static int g_view_x, g_view_y, g_view_w, g_view_h;

static void draw(const yuv_t *f, int have_frame)
{
    glViewport(0, 0, g_sw, g_sh);
    if (g_connected)
        glClearColor(0, 0, 0, 1);
    else
        glClearColor(0.25f, 0.05f, 0.05f, 1); /* dark red: not connected */
    glClear(GL_COLOR_BUFFER_BIT);
    if (!have_frame)
        return;
    {
        /* as large as fits, centred */
        float s = (float)g_sw / f->w < (float)g_sh / f->h ? (float)g_sw / f->w : (float)g_sh / f->h;
        float hw, hh, us = (float)f->w / f->pw, vs = (float)f->h / f->ph;
        GLfloat quad[16];
        g_view_w = (int)(f->w * s);
        g_view_h = (int)(f->h * s);
        g_view_x = (g_sw - g_view_w) / 2;
        g_view_y = (g_sh - g_view_h) / 2;
        hw = (float)g_view_w / g_sw;
        hh = (float)g_view_h / g_sh;
        quad[0] = -hw; quad[1] = -hh; quad[2] = 0;  quad[3] = vs;
        quad[4] = hw;  quad[5] = -hh; quad[6] = us; quad[7] = vs;
        quad[8] = -hw; quad[9] = hh;  quad[10] = 0; quad[11] = 0;
        quad[12] = hw; quad[13] = hh; quad[14] = us; quad[15] = 0;
        glUseProgram(g_prog);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

/* ----------------------------------------------------------------- input */

static int g_touch, g_tx, g_ty, g_shown_screen = -1, g_shown_w, g_shown_h;

/* touch in pixels of the frame on screen */
static void touch_at(int x, int y, int down)
{
    if (!down || g_shown_screen < 0 || !g_view_w) {
        g_touch = 0;
        return;
    }
    x = (x - g_view_x) * g_shown_w / g_view_w;
    y = (y - g_view_y) * g_shown_h / g_view_h;
    if (x < 0 || x >= g_shown_w || y < 0 || y >= g_shown_h) {
        g_touch = 0;
        return;
    }
    g_touch = 1;
    g_tx = x;
    g_ty = y;
}

/* KEY (sym as the phone produced it) and NAV to the Android app */
static void android_key(int flags, int cap, int sym, int mods)
{
    unsigned char m[8];
    if (!(flags & KEY_DOWN))
        return;
    if (mods & KEYMOD_ALT) {
        if (cap == KEYCODE_RETURN || cap == KEYCODE_BACKSPACE || cap == KEYCODE_SPACE || (cap & 0xff) == ' ') {
            if ((flags & KEY_REPEAT) || cap == KEYCODE_RETURN)
                return;
            m[0] = cap == KEYCODE_BACKSPACE ? 1 : 3; /* NAV: 1 = BACK, 3 = the app */
            send_msg(16, m, 1);
            g_last_input = now_ms();
            return;
        }
    }
    if (!(flags & KEY_SYM_VALID))
        return; /* the modifier keys themselves (the server ignores them anyway) */
    if ((flags & KEY_REPEAT) && sym < 0xF000)
        return; /* holding a letter does not type it again; Backspace repeats */
    put_u32(m, sym);
    put_u32(m + 4, mods);
    send_msg(15, m, 8);
    g_last_input = now_ms();
}

static void handle_screen_event(bps_event_t *ev)
{
    screen_event_t se = screen_event_get_event(ev);
    int type, pos[2];
    screen_get_event_property_iv(se, SCREEN_PROPERTY_TYPE, &type);
    switch (type) {
    case SCREEN_EVENT_KEYBOARD: {
        int flags, cap, sym = 0, mods = 0;
        screen_get_event_property_iv(se, SCREEN_PROPERTY_KEY_FLAGS, &flags);
        screen_get_event_property_iv(se, SCREEN_PROPERTY_KEY_CAP, &cap);
        screen_get_event_property_iv(se, SCREEN_PROPERTY_KEY_SYM, &sym);
        screen_get_event_property_iv(se, SCREEN_PROPERTY_KEY_MODIFIERS, &mods);
        android_key(flags, cap, sym, mods);
        break;
    }
    case SCREEN_EVENT_MTOUCH_TOUCH:
    case SCREEN_EVENT_MTOUCH_MOVE:
    case SCREEN_EVENT_MTOUCH_RELEASE: {
        int id = 0;
        screen_get_event_property_iv(se, SCREEN_PROPERTY_TOUCH_ID, &id);
        if (id != 0)
            break;
        screen_get_event_property_iv(se, SCREEN_PROPERTY_SOURCE_POSITION, pos);
        touch_at(pos[0], pos[1], type != SCREEN_EVENT_MTOUCH_RELEASE);
        break;
    }
    }
}

/*
 * Active Frame: a fixed picture (assets/cover.png), never the last screen,
 * which may show private data such as a balance.
 */
static void update_cover(void)
{
    navigator_window_cover_attribute_t *a;
    char path[PATH_MAX];
    if (!getcwd(path, sizeof path - 32) || navigator_window_cover_attribute_create(&a) != BPS_SUCCESS)
        return;
    strcat(path, "/app/native/assets/cover.png");
    navigator_window_cover_attribute_set_file(a, path);
    navigator_window_cover_attribute_set_transition(a, NAVIGATOR_WINDOW_COVER_TRANSITION_FADE);
    if (navigator_window_cover_update(a) != BPS_SUCCESS)
        logmsg("cover update failed: %s\n", strerror(errno));
    navigator_window_cover_attribute_destroy(a);
}

/* Ends the threads' waits too (wait_active, the decode thread's frame wait). */
static void quit_all(void)
{
    g_quit = 1;
    pthread_mutex_lock(&g_act_m);
    pthread_cond_broadcast(&g_act_c);
    pthread_mutex_unlock(&g_act_m);
    pthread_mutex_lock(&fbox.m);
    pthread_cond_broadcast(&fbox.c);
    pthread_mutex_unlock(&fbox.m);
}

/* Connected only while full screen and not locked (see the events below). */
static int g_win_fullscreen = 1, g_win_unlocked = 1;

static void apply_window(const char *why, int value)
{
    set_active(g_win_fullscreen && g_win_unlocked);
    if (!g_active)
        update_cover();
    logmsg("%s %d -> active %d\n", why, value, g_active);
    g_redraw = 1;
    if (!g_active) {
        pthread_mutex_lock(&g_send_lock);
        if (g_fd >= 0)
            shutdown(g_fd, SHUT_RDWR);
        pthread_mutex_unlock(&g_send_lock);
    }
}

static void handle_navigator_event(bps_event_t *ev)
{
    switch (bps_event_get_code(ev)) {
    case NAVIGATOR_EXIT:
        logmsg("exit\n");
        quit_all();
        break;
    case NAVIGATOR_WINDOW_COVER_ENTER:
        update_cover();
        break;
    case NAVIGATOR_WINDOW_STATE:
        /* minimised to an Active Frame or covered: disconnect, so nothing is
         * streamed (as a thumbnail it would keep playing, sound included) */
        g_win_fullscreen = navigator_event_get_window_state(ev) == NAVIGATOR_WINDOW_FULLSCREEN;
        if (g_win_fullscreen)
            g_win_unlocked = 1; /* back in front: certainly not locked */
        apply_window("window state", navigator_event_get_window_state(ev));
        break;
    case NAVIGATOR_WINDOW_ACTIVE:
        g_win_unlocked = 1;
        apply_window("window active", 1);
        break;
    case NAVIGATOR_WINDOW_INACTIVE:
        /* screen locked or turned off while the app is in front: the window
         * stays FULLSCREEN, and it would keep streaming in the dark */
        g_win_unlocked = 0;
        apply_window("window inactive", 0);
        break;
    }
}

/* ------------------------------------------------------------------ main */

#define CONF "data/streamand.conf"

static void read_config(void)
{
    FILE *f = fopen(CONF, "r");
    char line[384];
    if (!f) { /* first start: a template to fill in (pairing comes later) */
        f = fopen(CONF, "w");
        if (f) {
            fprintf(f, "host=\nport=%d\nhubkey=\nkeyid=%s\nprofile=\nremote=\ntoken=\n", g_port, g_keyid);
            fclose(f);
        }
        logmsg("%s written: fill in host= and hubkey=\n", CONF);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "host=", 5))
            snprintf(g_host, sizeof g_host, "%s", line + 5);
        else if (!strncmp(line, "port=", 5))
            g_port = atoi(line + 5);
        else if (!strncmp(line, "remote=", 7))
            snprintf(g_remote, sizeof g_remote, "%s", line + 7);
        else if (!strncmp(line, "token=", 6))
            snprintf(g_token, sizeof g_token, "%s", line + 6);
        else if (!strncmp(line, "hubkey=", 7))
            snprintf(g_hubkey, sizeof g_hubkey, "%s", line + 7);
        else if (!strncmp(line, "keyid=", 6) && line[6])
            snprintf(g_keyid, sizeof g_keyid, "%s", line + 6);
        else if (!strncmp(line, "profile=", 8) && line[8])
            snprintf(g_route, sizeof g_route, "android:%s", line + 8);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    pthread_t th_net, th_audio, th_decode;
    yuv_t frame; /* geometry of the picture on screen (its planes are not used) */
    uint32_t input_seq = 0;
    int have_frame = 0, rc, drawn_look = -1;
    int up_touch = 0, up_tx = 0, up_ty = 0; /* the last INPUT sent */
    double up_sent = 0;
    double t_stats, t_tick;
    (void)argc;
    (void)argv;

    rename("data/client.log", "data/client.log.1"); /* the last run's log survives a crash */
    g_log = fopen("data/client.log", "w");
    read_config();
    logmsg("StreamAnd client, server %s:%d, route %s\n", g_host[0] ? g_host : "(none)", g_port, g_route);
    memset(&frame, 0, sizeof frame);

    bps_initialize();
    navigator_request_events(0);
    rc = gl_init();
    if (rc) {
        logmsg("gl_init failed %d\n", rc);
        return 1;
    }
    yuv_setup();

    dbox.ready = dbox.busy = -1;
    pthread_create(&th_net, NULL, net_thread, NULL);
    pthread_create(&th_audio, NULL, audio_thread, NULL);
    pthread_create(&th_decode, NULL, decode_thread, NULL);

    t_stats = t_tick = now_ms();
    while (!g_quit) {
        bps_event_t *ev = NULL;
        int r, look, wait;
        unsigned char in[11];
        double t = now_ms();

        /*
         * Battery (2026-10-13): no redraw at a fixed 60 Hz any more. The loop
         * ticks at 60 Hz for the input snapshot, sleeping in bps_get_event
         * (keys and touch still wake it at once), and draws only when
         * something changed: a new frame or the connection colour. In the
         * background it neither draws nor sends.
         */
        t_tick += 1000.0 / 60;
        if (!g_active || t_tick < t - 50)
            t_tick = t; /* in the background or after a stall */
        /* background: sleep until an event (a wait of 0 here would spin at
         * 100% CPU while minimised or locked) */
        if (g_active) {
            wait = (int)(t_tick - t);
            if (wait < 0)
                wait = 0;
        } else
            wait = -1;
        if (bps_get_event(&ev, wait) == BPS_SUCCESS)
            while (ev) {
                if (bps_event_get_domain(ev) == screen_get_domain())
                    handle_screen_event(ev);
                else if (bps_event_get_domain(ev) == navigator_get_domain())
                    handle_navigator_event(ev);
                if (bps_get_event(&ev, 0) != BPS_SUCCESS)
                    break;
            }

        /*
         * uplink: the touch when it changes; 10 times a second for 3 s after
         * the last touch or key, so the Wi-Fi is awake when the app's answer
         * comes back (Wi-Fi power save adds up to ~490 ms when idle);
         * otherwise a keepalive every 2 s, which also lets the server
         * notice a phone that vanished.
         */
        if (g_connected && g_active) {
            double now = now_ms();
            int changed = g_touch != up_touch || (g_touch && (g_tx != up_tx || g_ty != up_ty));
            if (changed)
                g_last_input = now;
            if (changed || (now - g_last_input < 3000 && now - up_sent >= 100) || now - up_sent >= 2000) {
                up_touch = g_touch;
                up_tx = g_tx;
                up_ty = g_ty;
                up_sent = now;
                put_u32(in, input_seq++);
                put_u16(in + 4, 0); /* buttons: unused by Android apps */
                put_u16(in + 6, g_tx);
                put_u16(in + 8, g_ty);
                in[10] = g_touch;
                send_msg(10, in, sizeof in);
            }
        }

        pthread_mutex_lock(&dbox.m);
        r = dbox.ready;
        if (r >= 0) {
            dbox.ready = -1;
            dbox.busy = r;
        }
        pthread_mutex_unlock(&dbox.m);
        if (r >= 0) {
            if (g_active) {
                yuv_upload(&dbox.buf[r]); /* GL copies the planes here */
                frame = dbox.buf[r];
                have_frame = 1;
                g_shown_screen = dbox.screen[r];
                g_shown_w = frame.w;
                g_shown_h = frame.h;
                st.frames_shown++;
                g_redraw = 1;
            }
            pthread_mutex_lock(&dbox.m);
            dbox.busy = -1;
            pthread_mutex_unlock(&dbox.m);
        }
        if (g_shown_screen < 0)
            g_touch = 0;
        look = g_connected | have_frame << 1;
        if (g_active && (g_redraw || look != drawn_look)) {
            draw(&frame, have_frame);
            eglSwapBuffers(g_dpy, g_surf);
            g_redraw = 0;
            drawn_look = look;
        }

        if (now_ms() - t_stats >= 10000) {
            double s = (now_ms() - t_stats) / 1000;
            pthread_mutex_lock(&ring.m);
            logmsg("rx %.1f/s shown %.1f/s replaced %u | decode %.2f ms | audio %.1f pkt/s ring %u B "
                   "gaps %u trims %u speed %+.2f%%\n",
                   st.frames_rx / s, st.frames_shown / s, st.frames_replaced,
                   st.frames_decoded ? st.decode_ms / st.frames_decoded : 0, st.audio_pkts / s,
                   (unsigned)ring.fill, st.underruns, st.trims, st.ratio_n ? (st.ratio_sum / st.ratio_n - 1) * 100 : 0.0);
            pthread_mutex_unlock(&ring.m);
            st.frames_rx = st.frames_decoded = st.frames_shown = st.frames_replaced = st.audio_pkts = 0;
            st.underruns = st.trims = st.ratio_n = 0;
            st.ratio_sum = 0;
            st.decode_ms = 0;
            t_stats = now_ms();
        }
    }

    /*
     * Closed (from the Active Frame): QUIT tells the server to end the
     * device session now instead of after its idle time. Minimised, the app
     * is already disconnected, so this usually needs a short connection of
     * its own (ROUTE, then QUIT), once the net thread is done with cn.
     */
    if (g_connected)
        send_msg(18, (const unsigned char *)"", 0);
    else {
        pthread_join(th_net, NULL); /* idle in the background: quit_all() woke it */
        if (connect_server() == 0) {
            pthread_mutex_lock(&g_send_lock);
            g_fd = cn.net.fd;
            pthread_mutex_unlock(&g_send_lock);
            send_auth();
            send_route();
            send_msg(18, (const unsigned char *)"", 0);
            conn_close();
        }
    }
    logmsg("quit sent\n");
    set_active(0);
    pthread_mutex_lock(&g_send_lock);
    if (g_fd >= 0)
        shutdown(g_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_send_lock);
    pthread_cond_signal(&ring.c);
    bps_shutdown();
    return 0;
}
