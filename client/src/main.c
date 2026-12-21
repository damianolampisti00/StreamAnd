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
 * to the front, Alt+A (or a swipe down from the top) = the menu bar
 * (menubar.c): select another of the server's apps, add one of the Android
 * device's apps, or remove one. Touch works on the whole picture. The app
 * starts on the list of the server's apps (LOBBY_ROUTE), not on the last
 * one used; a notification's tap opens its own app directly.
 *
 * Settings: data/streamand.conf, written by pairing (net.h). The first
 * start, or a key the server refuses, opens the pairing dialog: the server's
 * address and the code shown by `streamand pair`. The app then starts its
 * background service (service.c), which brings the device's notifications
 * to the Hub; tapping one opens this app on that notification's profile.
 * Log: data/client.log.
 */
#include <bps/bps.h>
#include <bps/deviceinfo.h>
#include <bps/dialog.h>
#include <bps/event.h>
#include <bps/navigator.h>
#include <bps/navigator_invoke.h>
#include <bps/screen.h>
#include <screen/screen.h>
#include <sys/keycodes.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <sys/asoundlib.h>
#include <audio/audio_manager_routing.h>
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
#include "files.h"
#include "audio_jitter.h"
#include "frame_parts.h"
#include "h264_format.h"
#include "menubar.h"
#include "net.h"
#include "omx_h264.h"

/* ---------------------------------------------------------------- shared */

static char g_route[80] = "android";  /* ROUTE: "android" or "android:<profile>" */
/* the server's lobby: no app started, just the list (the app starts there,
 * not on the last app used, and offers the list at once: g_pick_app) */
#define LOBBY_ROUTE "android:-"
static volatile int g_pick_app;

/* the server's app profiles (APPS, after HELLO), for the app list */
#define MAX_APPS 16
static pthread_mutex_t g_apps_m = PTHREAD_MUTEX_INITIALIZER;
static char g_app_name[MAX_APPS][64], g_app_title[MAX_APPS][80], g_app_current[64];
static int g_apps_n, g_apps_manage; /* manage: this phone may add and remove apps */
static char g_app_added[64];       /* the server made this profile for us: switch to it */

/* the Android device's apps (INSTALLED, asked for with LIST_APPS) */
#define MAX_INSTALLED 200
static char g_inst_pkg[MAX_INSTALLED][96], g_inst_title[MAX_INSTALLED][80];
static int g_inst_n;
static volatile int g_inst_ready; /* arrived: the main loop shows them */
static volatile int g_paired;         /* settings complete: connect */
static volatile int g_refused;        /* the server refused our key: pair again */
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
    while ((!g_active || !g_paired) && !g_quit)
        pthread_cond_wait(&g_act_c, &g_act_m);
    pthread_mutex_unlock(&g_act_m);
}
static volatile int g_connected;
static volatile int g_redraw = 1;     /* main loop: draw on the next tick */
static int g_main_chid = -1, g_frame_domain = -1;
static char g_title[160];             /* app title from HELLO */
static volatile int g_audio_rate;     /* from HELLO; 0 until known */

/* frame queue: network -> decode thread. 16 slots decouple net_thread from
 * OMX input waits so audio keeps flowing smoothly (strictly > server
 * CREDITS_H264 = 12); standalone full JPEGs may still overwrite the tail
 * slot if it is also non-ordered. */
#define FBOX_Q 16
typedef struct {
    unsigned char *data;
    size_t len, cap;
    int screen, fw, fh, rx, ry;
} fbox_slot;
static struct {
    pthread_mutex_t m;
    pthread_cond_t c;      /* a frame arrived, or a slot became free */
    fbox_slot q[FBOX_Q];
    int rd, wr, count;
} fbox = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, { { 0 } }, 0, 0, 0 };

#define CAP_REGIONS 1      /* CAPS (type 21): this client understands FRAME screen 3 */
#define CAP_HALF 2         /* ... and screen 4 (a region at half size, scaled up here) */
#define CAP_COMPOSITE 4    /* ... and screen 5 (a row move plus several regions: scrolling) */
#define CAP_ODD_MOVE 8     /* ... whose move may be by an odd number of rows */
#define CAP_OPUS 16        /* AUDIO_OPUS (type 23) instead of PCM: ~150 kbit/s, not 1.5 Mbit/s */
#define CAP_FRAME_PART 64   /* FRAME_PART (type 24): audio may pass between video chunks */
#define CAP_H264 128        /* FRAME screen 6: raw H.264 Annex-B access unit (OpenMAX IL) */
#define MSG_FRAME_PART 24

static OpusDecoder *g_opus;
static opus_int16 g_opus_pcm[5760 * 2]; /* the longest Opus packet: 120 ms */
static volatile int g_h264_ok;          /* libOmxCore.so available (set in main, cleared on fallback) */
#define IS_REGION(s) ((s) >= 3 && (s) <= 5) /* partial updates: never replaced */
#define IS_ORDERED(s) (IS_REGION(s) || (s) == 6) /* regions and H.264 AUs: never replaced */
#define HAS_XY(s) ((s) == 3 || (s) == 4)

static void send_caps(void)
{
    unsigned char caps[4];
    put_u32(caps, CAP_REGIONS | CAP_HALF | CAP_COMPOSITE | CAP_ODD_MOVE | CAP_OPUS | CAP_FILES |
            CAP_FRAME_PART | (g_h264_ok ? CAP_H264 : 0));
    send_msg(MSG_CAPS, caps, 4);
}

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
    volatile double draw_ms_sum, draw_ms_max;
    volatile unsigned draw_n;
    volatile double frame_gap_max_ms;
    volatile double audio_interval_sum_ms, audio_interval_max_ms;
    volatile unsigned audio_intervals, audio_over40_ms;
} st;

static uint32_t audio_last_seq;
static double audio_last_rx_ms;
static int audio_seq_valid;

static void audio_rx_note(uint32_t seq)
{
    double now = now_ms();
    if (audio_seq_valid && seq == audio_last_seq + 1) {
        double interval = now - audio_last_rx_ms;
        /* Ignore long gaps: the server intentionally stops sending digital
         * silence, so those are not evidence of a delayed audio packet. */
        if (interval <= 250.0) {
            st.audio_interval_sum_ms += interval;
            st.audio_intervals++;
            if (interval > st.audio_interval_max_ms)
                st.audio_interval_max_ms = interval;
            if (interval > 40.0)
                st.audio_over40_ms++;
        }
    }
    audio_last_seq = seq;
    audio_last_rx_ms = now;
    audio_seq_valid = 1;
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
static pthread_mutex_t g_clip_m = PTHREAD_MUTEX_INITIALIZER;
static char g_last_clip[4001];
static size_t g_last_clip_len;

static void send_clipboard(void)
{
    char *data = NULL;
    unsigned int n = get_clipboard_data("text/plain", &data);
    if (data && n > 0 && n != (unsigned int)-1) {
        while (n > 0 && data[n - 1] == 0)
            n--;
        if (n > 0 && n <= 4000) {
            pthread_mutex_lock(&g_clip_m);
            memcpy(g_last_clip, data, n);
            g_last_clip_len = n;
            pthread_mutex_unlock(&g_clip_m);
            send_msg(19, (const unsigned char *)data, n);
            logmsg("clipboard sent (%u bytes)\n", n);
        }
    }
    free(data);
}

static void recv_clipboard(const unsigned char *data, size_t n)
{
    if (!n || n > 4000)
        return;
    pthread_mutex_lock(&g_clip_m);
    if (n == g_last_clip_len && !memcmp(g_last_clip, data, n)) {
        pthread_mutex_unlock(&g_clip_m);
        return;
    }
    memcpy(g_last_clip, data, n);
    g_last_clip_len = n;
    pthread_mutex_unlock(&g_clip_m);
    empty_clipboard();
    if (set_clipboard_data("text/plain", (unsigned int)n, (const char *)data) >= 0)
        logmsg("clipboard received (%u bytes)\n", (unsigned)n);
}

/* APPS: {"current", "default", "apps": [{"name", "title"}...]} */
static void parse_apps(const char *json)
{
    const char *p = strstr(json, "\"apps\"");
    char obj[400];
    int n = 0;
    pthread_mutex_lock(&g_apps_m);
    if (json_str(json, "current", g_app_current, sizeof g_app_current))
        g_app_current[0] = 0;
    g_apps_manage = strstr(json, "\"manage\": true") != NULL;
    if (json_str(json, "added", g_app_added, sizeof g_app_added))
        g_app_added[0] = 0;
    while (p && n < MAX_APPS && (p = strchr(p, '{'))) {
        const char *end = strchr(p, '}');
        size_t len;
        if (!end)
            break;
        len = (size_t)(end - p + 1) < sizeof obj ? (size_t)(end - p + 1) : sizeof obj - 1;
        memcpy(obj, p, len);
        obj[len] = 0;
        if (!json_str(obj, "name", g_app_name[n], sizeof g_app_name[n])) {
            if (json_str(obj, "title", g_app_title[n], sizeof g_app_title[n]) || !g_app_title[n][0])
                snprintf(g_app_title[n], sizeof g_app_title[n], "%s", g_app_name[n]);
            n++;
        }
        p = end + 1;
    }
    g_apps_n = n;
    if (!strcmp(g_route, LOBBY_ROUTE) && !g_app_added[0])
        g_pick_app = 1;
    pthread_mutex_unlock(&g_apps_m);
    logmsg("%d apps on the server, current %s\n", n, g_app_current);
}

/* INSTALLED: {"apps": [{"package", "title", "system", "added"}...]}; the
 * ones already added are left out */
static void parse_installed(const char *json)
{
    const char *p = strstr(json, "\"apps\"");
    char obj[400];
    int n = 0;
    pthread_mutex_lock(&g_apps_m);
    while (p && n < MAX_INSTALLED && (p = strchr(p, '{'))) {
        const char *end = strchr(p, '}');
        size_t len;
        if (!end)
            break;
        len = (size_t)(end - p + 1) < sizeof obj ? (size_t)(end - p + 1) : sizeof obj - 1;
        memcpy(obj, p, len);
        obj[len] = 0;
        p = end + 1;
        if (strstr(obj, "\"added\": true") ||
            json_str(obj, "package", g_inst_pkg[n], sizeof g_inst_pkg[n]) ||
            json_str(obj, "title", g_inst_title[n], sizeof g_inst_title[n]))
            continue;
        n++;
    }
    g_inst_n = n;
    pthread_mutex_unlock(&g_apps_m);
    g_inst_ready = 1;
    logmsg("%d apps on the device to add\n", n);
}

/* ----------------------------------------------------------------- power */

/* Battery Saving Mode, from the "smart triggers" status object: msg
 * "launched" for the powersaving profile when it starts, "reverted" when it
 * ends. A reboot ends it without "reverted" and the object outlives the
 * reboot, so a launch dated before this boot is off. The server sends videos
 * at fewer frames per second meanwhile. */
#define BFX_STATUS "/pps/services/bfx/status"
static volatile int g_saving;

/* a "name::text" line of a PPS message (names also appear inside JSON) */
static int pps_str(const char *buf, const char *name, char *out, size_t len)
{
    size_t nl = strlen(name), n;
    const char *p = buf;
    for (;;) {
        if (!strncmp(p, name, nl) && !strncmp(p + nl, "::", 2))
            break;
        if (!(p = strchr(p, '\n')))
            return 0;
        p++;
    }
    p += nl + 2;
    n = strcspn(p, "\n");
    n = n < len - 1 ? n : len - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 1;
}

/* "accessed_date" (unix seconds) of the status earlier than this boot */
static int before_boot(const char *buf)
{
    const char *p = strstr(buf, "\"accessed_date\":");
    struct timespec rt, mono;
    if (!p)
        return 0;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mono);
    return strtoll(p + 16, NULL, 10) < (long long)(rt.tv_sec - mono.tv_sec);
}

static void send_power(void)
{
    unsigned char m = g_saving;
    send_msg(MSG_POWER, &m, 1);
}

static void *power_thread(void *arg)
{
    char buf[1024], s[128];
    int profile = 0; /* the last profile_uri was the powersaving one */
    (void)arg;
    while (!g_quit) {
        int fd = open(BFX_STATUS "?wait,delta", O_RDONLY);
        ssize_t n;
        if (fd < 0) {
            sleep(60);
            continue;
        }
        while ((n = read(fd, buf, sizeof buf - 1)) > 0) {
            buf[n] = '\0';
            if (pps_str(buf, "profile_uri", s, sizeof s))
                profile = strstr(s, "mode=powersaving") != NULL;
            if (profile && pps_str(buf, "msg", s, sizeof s)) {
                int v = !strcmp(s, "launched") ? !before_boot(buf) : !strcmp(s, "reverted") ? 0 : g_saving;
                if (v != g_saving) {
                    g_saving = v;
                    logmsg("battery saving %s\n", v ? "on" : "off");
                    if (g_connected)
                        send_power();
                }
            }
        }
        close(fd);
        sleep(60);
    }
    return NULL;
}

static void *net_thread(void *arg)
{
    unsigned char *body = NULL;
    size_t cap = 0;
    streamand_frame_parts frame_parts = {0};
    (void)arg;
    bps_initialize();
    while (!g_quit) {
        int rc;
        if (!g_active || !g_paired) {
            wait_active();
            continue;
        }
        if (settle_active(250))
            continue;
        rc = connect_server(g_route);
        if (rc == -2) { /* the key was refused (revoked, or another server): pair again */
            g_paired = 0;
            g_refused = 1;
            continue;
        }
        if (rc) {
            logmsg("no server (%s%s%s)\n", g_conf.host, g_conf.remote[0] ? ", " : "", g_conf.remote);
            sleep(1);
            continue;
        }
        g_connected = 1;
        frame_parts.total = frame_parts.next = 0;
        send_caps(); /* advertise capabilities (including H.264 when OpenMAX IL is present) */
        send_power();
        files_connected(1);
        send_clipboard();
        while (!g_quit && g_active) {
            int type;
            size_t blen;
            uint32_t len;
            if (recv_msg(&type, &body, &cap, &blen, -1))
                break;
            len = blen + 1; /* as on the wire: the type byte too */
            const unsigned char *msg = body;
            size_t msglen = blen;
            if (type == MSG_FRAME_PART) {
                int complete = streamand_frame_parts_add(&frame_parts, body, blen, &msg, &msglen);
                if (complete <= 0)
                    continue;
                type = 2;
                len = msglen + 1;
            }
            switch (type) {
            case MSG_APPS: /* the server's profiles */
                parse_apps((const char *)body);
                break;
            case MSG_INSTALLED: /* the device's apps, after "Add an app" */
                parse_installed((const char *)body);
                break;
            case MSG_FILE_OFFER: /* files.c: the device's downloads, our uploads */
            case MSG_FILE_DATA:
            case MSG_FILE_END:
            case MSG_FILE_RESULT:
                files_message(type, body, blen);
                break;
            case 1: /* HELLO, optionally followed by the app's title */
                if (len - 1 >= 8) {
                    size_t tl = len - 1 - 8 < sizeof g_title - 1 ? len - 1 - 8 : sizeof g_title - 1;
                    pthread_mutex_lock(&ring.m);
                    g_audio_rate = get_u32(body + 2);
                    audio_seq_valid = 0;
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
                if (msglen > 9 && (!HAS_XY(msg[4]) || msglen > 13)) {
                    unsigned char ack[4];
                    size_t hl = HAS_XY(msg[4]) ? 13 : 9; /* regions: + u16 x, u16 y */
                    memcpy(ack, msg, 4);
                    send_msg(11, ack, 4);
                    st.frames_rx++;
                    pthread_mutex_lock(&fbox.m);
                    {
                        fbox_slot *slot = NULL;
                        int tail = (fbox.wr + FBOX_Q - 1) % FBOX_Q;
                        if (!IS_ORDERED(msg[4]) && fbox.count > 0 && !IS_ORDERED(fbox.q[tail].screen)) {
                            slot = &fbox.q[tail];
                            st.frames_replaced++;
                        } else {
                            while (fbox.count == FBOX_Q && !g_quit)
                                pthread_cond_wait(&fbox.c, &fbox.m);
                            slot = &fbox.q[fbox.wr];
                            fbox.wr = (fbox.wr + 1) % FBOX_Q;
                            fbox.count++;
                        }
                        if (slot->cap < msglen + 1) {
                            slot->cap = (msglen + 1) * 2;
                            slot->data = realloc(slot->data, slot->cap);
                        }
                        slot->len = msglen - hl;
                        memcpy(slot->data, msg + hl, slot->len);
                        slot->screen = msg[4];
                        slot->fw = get_u16(msg + 5);
                        slot->fh = get_u16(msg + 7);
                        if (hl == 13) {
                            slot->rx = get_u16(msg + 9);
                            slot->ry = get_u16(msg + 11);
                        }
                    }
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
                    if (n <= len - 1 - 6) {
                        audio_rx_note(get_u32(body));
                        ring_put(body + 6, n);
                    }
                    st.audio_pkts++;
                }
                break;
            case MSG_CLIPBOARD:
                recv_clipboard(body, blen);
                break;
            case 23: /* AUDIO_OPUS: u32 seq, one packet at 48 kHz stereo */
                if (len - 1 > 4) {
                    int err, n;
                    audio_rx_note(get_u32(body));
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
        files_connected(0);
        conn_close();
        if (!g_quit && g_active)
            sleep(1);
    }
    streamand_frame_parts_free(&frame_parts);
    bps_shutdown();
    return NULL;
}

/* ----------------------------------------------------------------- audio */

/* The device the audio router sends media to right now, as media: "path" in
 * its PPS object, /dev/snd/a2dpp with a Bluetooth headset,
 * /dev/snd/pcmPreferredp for the speaker (what mm_renderer plays into).
 * Neither snd_pcm_open_preferred nor the name "default" follow it: on
 * 2026-10-28 both played on the speaker at full volume with a Bluetooth
 * headset connected, deaf to the volume keys. audio_path is the one open. */
static unsigned int audioman;
static char audio_path[128];

static void routed_path(char *out, size_t size)
{
    char buf[512];
    const char *p;
    ssize_t n;
    int fd = open("/pps/services/audio/devices/default", O_RDONLY);
    out[0] = 0;
    if (fd < 0)
        return;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return;
    buf[n] = 0;
    if (!(p = strstr(buf, "\npath::")))
        return;
    p += 7;
    n = strcspn(p, "\n");
    if ((size_t)n < size) {
        memcpy(out, p, n);
        out[n] = 0;
    }
}

static int audio_open(snd_pcm_t **h)
{
    int card, dev, rc = -ENOENT;
    routed_path(audio_path, sizeof audio_path);
    if (audio_path[0])
        rc = audio_manager_snd_pcm_open_name(AUDIO_TYPE_MULTIMEDIA, h, &audioman, audio_path, SND_PCM_OPEN_PLAYBACK);
    if (rc >= 0)
        logmsg("audio on %s\n", audio_path);
    else {
        logmsg("audio '%s': %s, trying the preferred device\n", audio_path, snd_strerror(rc));
        audioman = 0;
        rc = snd_pcm_open_preferred(h, &card, &dev, SND_PCM_OPEN_PLAYBACK);
    }
    return rc;
}

static void audio_close(snd_pcm_t *h)
{
    snd_pcm_close(h);
    if (audioman)
        audio_manager_free_handle(audioman);
    audioman = 0;
}

/* A headset connected or gone: the router has a new path (checked once a
 * second while playing). */
static int route_changed(void)
{
    static double at;
    char p[sizeof audio_path];
    double now = now_ms();
    if (now - at < 1000)
        return 0;
    at = now;
    routed_path(p, sizeof p);
    return p[0] && strcmp(p, audio_path) != 0;
}

static void *audio_thread(void *arg)
{
    snd_pcm_t *h = NULL;
    int rate = 0, frag = 0, buffering = 1, target = 0, trim_at = 0, need_fade_in = 1;
    size_t n_in = 0, n_out, fade_frames = 0;
    double acc = 0, dry_since = 0, max_dev = 0.005, stable_since = 0;
    unsigned char *buf = NULL, *inb = NULL;
    (void)arg;
    while (!g_quit) {
        size_t got;
        if (!g_active) { /* in the background: no silence to play, free the device */
            if (h) {
                audio_close(h);
                h = NULL;
                logmsg("audio closed (background)\n");
            }
            pthread_mutex_lock(&ring.m); /* stale audio would add latency later */
            ring.rd = ring.fill = 0;
            pthread_mutex_unlock(&ring.m);
            buffering = 1;
            need_fade_in = 1;
            wait_active();
            continue;
        }
        if (!h) {
            snd_pcm_channel_params_t pp;
            snd_pcm_channel_setup_t su;
            int rc;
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
            fade_frames = streamand_audio_declick_frames(rate);
            target = streamand_audio_target_base(g_remote_mode);
            trim_at = target * 2;
            stable_since = now_ms();
            if ((rc = audio_open(&h)) < 0) {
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
                audio_close(h);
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
         * Playback speed follows the ring level continuously, at most +-1%
         * (inaudible), with linear interpolation. The target starts at 4
         * fragments on LAN and 8 over the tunnel. Each underrun raises it by
         * 2 (up to 10/16); after a clean minute it falls by one. This adapts
         * to bursty links without making every connection pay maximum delay.
         */
        n_out = frag / 4;
        /* A raised target also raises the rebuffer threshold after a gap. */
        {
            int base_target = streamand_audio_target_base(g_remote_mode);
            double now = now_ms();
            if (target < base_target) {
                target = base_target;
                trim_at = target * 2;
            }
            if (target > base_target && now - stable_since >= 60000) {
                target = streamand_audio_target_decay(target, base_target);
                trim_at = target * 2;
                stable_since = now;
            }
        }
        max_dev = 0.01;
        pthread_mutex_lock(&ring.m);
        if (ring.fill > (size_t)frag * trim_at) {
            size_t drop = ring.fill - frag * target;
            drop -= drop % 4;
            ring.rd = (ring.rd + drop) % RING_BYTES;
            ring.fill -= drop;
            st.trims++;
            need_fade_in = 1;
        }
        if (buffering && ring.fill >= streamand_audio_prebuffer_bytes(frag, target)) {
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
            streamand_audio_resample_s16((int16_t *)buf, n_out, (const int16_t *)inb, n_in);
            if (need_fade_in) {
                streamand_audio_fade_in_s16((int16_t *)buf, n_out, fade_frames);
                need_fade_in = 0;
            }
        } else {
            if (got > (size_t)frag)
                got = frag;
            memcpy(buf, inb, got);
            if (!buffering && got >= 4)
                streamand_audio_fade_out_s16((int16_t *)buf, got / 4, fade_frames);
            memset(buf + got, 0, frag - got);
            need_fade_in = 1;
            if (!buffering && g_connected) {
                st.underruns++; /* counts gaps, not silent fragments */
                {
                    if (target < (g_remote_mode ? 16 : 10)) {
                        target = streamand_audio_target_raise(target, g_remote_mode);
                        trim_at = target * 2;
                    }
                    stable_since = now_ms();
                    logmsg("audio underrun; buffering target now %d ms\n",
                           target * frag * 1000 / (rate * 4));
                }
            }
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
        if (g_audio_rate != rate || route_changed()) { /* server or output changed: reopen */
            audio_close(h);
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
                audio_close(h);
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
        audio_close(h);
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
    int nv12;      /* 0 = planar Y/U/V (JPEG), 1 = semi-planar NV12 (u holds UV) */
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
    if (pw != out->pw || ph != out->ph || out->nv12) {
        free(out->y);
        free(out->u);
        free(out->v);
        out->pw = pw;
        out->ph = ph;
        out->cw = cw;
        out->ch = ch;
        out->nv12 = 0;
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
 * Decoded frames: decode/OMX output thread -> main. Four buffers back a
 * 2-frame display FIFO (1 busy uploading, up to 2 queued, 1 being written),
 * smoothing out bursts when two OMX frames arrive in one VSync tick.
 */
#define DBOX_SLOTS 4
#define DBOX_MAX_Q 2
static struct {
    pthread_mutex_t m;
    yuv_t buf[DBOX_SLOTS];
    int screen[DBOX_SLOTS];
    int q[DBOX_MAX_Q];
    int q_rd, q_n, busy, writing, woke;
} dbox = { PTHREAD_MUTEX_INITIALIZER, { { 0 } }, { 0 }, { 0 }, 0, 0, -1, -1, 0 };

static void wake_main_frame(void)
{
    bps_event_t *ev = NULL;
    if (g_main_chid < 0 || g_frame_domain < 0)
        return;
    if (bps_event_create(&ev, (unsigned)g_frame_domain, 1, NULL, NULL) == BPS_SUCCESS) {
        if (bps_channel_push_event(g_main_chid, ev) != BPS_SUCCESS)
            bps_event_destroy(ev);
    }
}

static int dbox_alloc_slot(void)
{
    int s, k, used;
    for (s = 0; s < DBOX_SLOTS; s++) {
        if (s == dbox.busy || s == dbox.writing)
            continue;
        used = 0;
        for (k = 0; k < dbox.q_n; k++) {
            if (dbox.q[(dbox.q_rd + k) % DBOX_MAX_Q] == s) {
                used = 1;
                break;
            }
        }
        if (!used) {
            dbox.writing = s;
            return s;
        }
    }
    return -1;
}

static int dbox_push_slot(int slot, int scr)
{
    int wake;
    if (dbox.writing == slot)
        dbox.writing = -1;
    if (dbox.q_n == DBOX_MAX_Q) {
        dbox.q_rd = (dbox.q_rd + 1) % DBOX_MAX_Q;
        dbox.q_n--;
        st.frames_replaced++;
    }
    dbox.screen[slot] = scr;
    dbox.q[(dbox.q_rd + dbox.q_n) % DBOX_MAX_Q] = slot;
    dbox.q_n++;
    wake = !dbox.woke;
    dbox.woke = 1;
    return wake;
}

static void dbox_abort_slot(int slot)
{
    if (dbox.writing == slot)
        dbox.writing = -1;
}

static int dbox_pop_slot(void)
{
    int s;
    if (!dbox.q_n)
        return -1;
    s = dbox.q[dbox.q_rd];
    dbox.q_rd = (dbox.q_rd + 1) % DBOX_MAX_Q;
    dbox.q_n--;
    dbox.busy = s;
    return s;
}

/* dst becomes a copy of src (planes reallocated when the size changes) */
static void yuv_copy(yuv_t *dst, const yuv_t *src)
{
    if (dst->pw != src->pw || dst->ph != src->ph || dst->nv12 != src->nv12) {
        free(dst->y);
        free(dst->u);
        free(dst->v);
        dst->pw = src->pw;
        dst->ph = src->ph;
        dst->cw = src->cw;
        dst->ch = src->ch;
        dst->nv12 = src->nv12;
        dst->y = malloc(src->pw * (src->ph + 16));
        dst->u = malloc(src->nv12 ? src->pw * (src->ph / 2) : src->cw * (src->ch + 8));
        dst->v = src->nv12 ? NULL : malloc(src->cw * (src->ch + 8));
    }
    dst->w = src->w;
    dst->h = src->h;
    memcpy(dst->y, src->y, src->pw * src->ph);
    if (src->nv12) {
        memcpy(dst->u, src->u, src->pw * (src->ph / 2));
    } else {
        memcpy(dst->u, src->u, src->cw * src->ch);
        memcpy(dst->v, src->v, src->cw * src->ch);
    }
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

static void on_h264_frame(const uint8_t *data, size_t size, int w, int h,
                          int stride, int slice, unsigned color_fmt, void *user)
{
    int slot, rc = -1;
    double t0;
    (void)user;
    if (!g_active || w <= 0 || h <= 0 || (h & 1) != 0)
        return;
    pthread_mutex_lock(&dbox.m);
    slot = dbox_alloc_slot();
    pthread_mutex_unlock(&dbox.m);
    if (slot < 0)
        return;

    t0 = now_ms();
    if (dbox.buf[slot].pw != w || dbox.buf[slot].ph != h || !dbox.buf[slot].nv12) {
        free(dbox.buf[slot].y);
        free(dbox.buf[slot].u);
        free(dbox.buf[slot].v);
        dbox.buf[slot].v = NULL;
        dbox.buf[slot].pw = w;
        dbox.buf[slot].ph = h;
        dbox.buf[slot].cw = w / 2;
        dbox.buf[slot].ch = h / 2;
        dbox.buf[slot].nv12 = 1;
        dbox.buf[slot].y = malloc((size_t)w * (size_t)h);
        dbox.buf[slot].u = malloc((size_t)w * (size_t)(h / 2));
    }
    if (!dbox.buf[slot].y || !dbox.buf[slot].u) {
        pthread_mutex_lock(&dbox.m);
        dbox_abort_slot(slot);
        pthread_mutex_unlock(&dbox.m);
        return;
    }
    dbox.buf[slot].w = w;
    dbox.buf[slot].h = h;
    if (color_fmt == STREAMAND_OMX_COLOR_TILED_NV12)
        rc = streamand_nv12_detile(data, size, w, h, dbox.buf[slot].y, w, dbox.buf[slot].u, w);
    else if (color_fmt == STREAMAND_OMX_COLOR_LINEAR_NV12)
        rc = streamand_nv12_copy_linear(data, size, w, h, stride, slice,
                                        dbox.buf[slot].y, w, dbox.buf[slot].u, w);
    if (rc == 0) {
        int wake;
        st.decode_ms += now_ms() - t0;
        st.frames_decoded++;
        pthread_mutex_lock(&dbox.m);
        wake = dbox_push_slot(slot, 6);
        pthread_mutex_unlock(&dbox.m);
        if (wake)
            wake_main_frame();
    } else {
        pthread_mutex_lock(&dbox.m);
        dbox_abort_slot(slot);
        pthread_mutex_unlock(&dbox.m);
    }
}

static void *decode_thread(void *arg)
{
    unsigned char *jpg = NULL;
    size_t cap = 0;
    yuv_t canvas, part; /* the last whole picture, and a region before pasting */
    int have_canvas = 0;
    omx_h264_t *omx = NULL;
    double last_refresh = 0;
    (void)arg;
    memset(&canvas, 0, sizeof canvas);
    memset(&part, 0, sizeof part);
    bps_initialize();
    while (!g_quit) {
        size_t len;
        int scr, w, fw, fh, rx, ry, rc;
        double t0;
        pthread_mutex_lock(&fbox.m);
        while (fbox.count == 0 && !g_quit)
            pthread_cond_wait(&fbox.c, &fbox.m); /* signalled per frame, and by quit_all() */
        if (fbox.count > 0) { /* swap buffers instead of copying */
            fbox_slot *slot = &fbox.q[fbox.rd];
            unsigned char *t = jpg;
            size_t tc = cap;
            jpg = slot->data;
            cap = slot->cap;
            slot->data = t;
            slot->cap = tc;
            len = slot->len;
            scr = slot->screen;
            fw = slot->fw;
            fh = slot->fh;
            rx = slot->rx;
            ry = slot->ry;
            fbox.rd = (fbox.rd + 1) % FBOX_Q;
            fbox.count--;
        } else {
            len = 0;
            scr = fw = fh = rx = ry = 0;
        }
        pthread_cond_broadcast(&fbox.c);
        pthread_mutex_unlock(&fbox.m);
        if (!g_active) {
            have_canvas = 0; /* disconnected: the server starts again with a whole frame */
            if (omx) {
                omx_h264_close(omx);
                omx = NULL;
            }
        }
        if (g_quit || !len || !g_active)
            continue;

        if (scr == 6) {
            have_canvas = 0;
            if (!omx || omx_h264_broken(omx)) {
                if (omx)
                    omx_h264_close(omx);
                omx = omx_h264_open(fw, fh, 60, on_h264_frame, NULL);
                if (!omx) {
                    logmsg("omx h264 open failed; falling back to JPEG\n");
                    g_h264_ok = 0;
                    send_caps();
                    send_msg(22, (const unsigned char *)"", 0);
                    continue;
                }
            }
            rc = omx_h264_feed(omx, jpg, len, (uint64_t)(now_ms() * 1000.0));
            if (rc == 1) {
                double now = now_ms();
                if (now - last_refresh > 1000.0) {
                    last_refresh = now;
                    send_msg(22, (const unsigned char *)"", 0);
                }
            } else if (rc < 0 || omx_h264_broken(omx)) {
                omx_h264_close(omx);
                omx = omx_h264_open(fw, fh, 60, on_h264_frame, NULL);
                if (!omx || omx_h264_feed(omx, jpg, len, (uint64_t)(now_ms() * 1000.0)) < 0) {
                    logmsg("omx h264 decode failed; falling back to JPEG\n");
                    omx_h264_close(omx);
                    omx = NULL;
                    g_h264_ok = 0;
                    send_caps();
                    send_msg(22, (const unsigned char *)"", 0);
                }
            }
            continue;
        }
        if (omx) {
            omx_h264_close(omx);
            omx = NULL;
        }

        pthread_mutex_lock(&dbox.m);
        w = dbox_alloc_slot();
        pthread_mutex_unlock(&dbox.m);
        if (w < 0)
            continue;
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
                pthread_mutex_lock(&dbox.m);
                dbox_abort_slot(w);
                pthread_mutex_unlock(&dbox.m);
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
            int wake;
            st.decode_ms += now_ms() - t0;
            st.frames_decoded++;
            pthread_mutex_lock(&dbox.m);
            wake = dbox_push_slot(w, scr);
            pthread_mutex_unlock(&dbox.m);
            if (wake)
                wake_main_frame();
        } else {
            pthread_mutex_lock(&dbox.m);
            dbox_abort_slot(w);
            pthread_mutex_unlock(&dbox.m);
        }
    }
    if (omx)
        omx_h264_close(omx);
    bps_shutdown();
    return NULL;
}

/* -------------------------------------------------------------------- GL */

static screen_context_t g_sctx;
static screen_window_t g_win;
static EGLDisplay g_dpy;
static EGLSurface g_surf;
static EGLContext g_ctx;
static int g_sw, g_sh;
static GLuint g_prog, g_prog_nv12, g_tex[3];
static int g_tex_w, g_tex_h, g_tex_nv12 = -1;
static char g_group[64]; /* our window group: dialogs (pairing) show over it */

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
    /* right after the window: without a group no dialog can be shown */
    snprintf(g_group, sizeof g_group, "streamand-%d", (int)getpid());
    if (screen_create_window_group(g_win, g_group))
        logmsg("window group: %s\n", strerror(errno));
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_USAGE, &usage);
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_FORMAT, &fmt);
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_IDLE_MODE, &idle);
    if (screen_create_window_buffers(g_win, 3))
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
    "  float u = texture2D(t_u, v_uv).r - 0.501961;\n"
    "  float v = texture2D(t_v, v_uv).r - 0.501961;\n"
    "  gl_FragColor = vec4(y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u, 1.0);\n"
    "}\n";

/* H.264 NV12 is limited-range BT.601; UV arrives packed as LUMINANCE_ALPHA.
 * Neutral 8-bit chroma is 128/255 (0.501961), and a 17/255 luma floor forces
 * Y <= 17 to exact RGB(0, 0, 0) so 1-LSB encoder noise keeps OLED pixels off. */
static const char *FS_NV12 =
    "precision mediump float; varying vec2 v_uv;\n"
    "uniform sampler2D t_y, t_uv;\n"
    "void main() {\n"
    "  float y = max(0.0, (texture2D(t_y, v_uv).r - 0.066667) * 1.169725);\n"
    "  vec2 uv = texture2D(t_uv, v_uv).ra - 0.501961;\n"
    "  vec3 rgb = vec3(y + 1.596027 * uv.y, y - 0.391762 * uv.x - 0.812968 * uv.y, y + 2.017232 * uv.x);\n"
    "  gl_FragColor = vec4(rgb * step(0.0001, y), 1.0);\n"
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
    g_prog_nv12 = glCreateProgram();
    glAttachShader(g_prog_nv12, compile(GL_VERTEX_SHADER, VS));
    glAttachShader(g_prog_nv12, compile(GL_FRAGMENT_SHADER, FS_NV12));
    glBindAttribLocation(g_prog_nv12, 0, "a_pos");
    glBindAttribLocation(g_prog_nv12, 1, "a_uv");
    glLinkProgram(g_prog_nv12);
    glUseProgram(g_prog_nv12);
    glUniform1i(glGetUniformLocation(g_prog_nv12, "t_y"), 0);
    glUniform1i(glGetUniformLocation(g_prog_nv12, "t_uv"), 1);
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
    int realloc_tex = (f->nv12 != g_tex_nv12 || f->pw != g_tex_w || f->ph != g_tex_h);
    if (f->nv12) {
        if (realloc_tex) {
            glActiveTexture(GL_TEXTURE0);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->pw, f->ph, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->y);
            glActiveTexture(GL_TEXTURE1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, f->cw, f->ch, 0, GL_LUMINANCE_ALPHA,
                         GL_UNSIGNED_BYTE, f->u);
        } else {
            glActiveTexture(GL_TEXTURE0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->pw, f->ph, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->y);
            glActiveTexture(GL_TEXTURE1);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->cw, f->ch, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, f->u);
        }
        g_tex_w = f->pw;
        g_tex_h = f->ph;
        g_tex_nv12 = 1;
        return;
    }
    if (realloc_tex) {
        glActiveTexture(GL_TEXTURE0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->pw, f->ph, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->y);
        glActiveTexture(GL_TEXTURE1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->cw, f->ch, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->u);
        glActiveTexture(GL_TEXTURE2);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, f->cw, f->ch, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->v);
        g_tex_w = f->pw;
        g_tex_h = f->ph;
        g_tex_nv12 = 0;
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
        glUseProgram(f->nv12 ? g_prog_nv12 : g_prog);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

/* ----------------------------------------------------------------- input */

/* finger 0, and finger 1 for a pinch */
static int g_touch, g_tx, g_ty, g_touch2, g_tx2, g_ty2, g_shown_screen = -1, g_shown_w, g_shown_h;
/*
 * per finger: down but not sent yet / lifted before its down went out. The
 * uplink sends snapshots once a tick, so a tap whose TOUCH and RELEASE come
 * in the same tick would never reach the app. Near the bottom edge that is
 * the rule: the system holds those touches (is it its swipe up?) and then
 * hands both over at once. Such a tap goes out as a down, then the release.
 */
static int g_unsent[2], g_lift[2];

/*
 * touch in pixels of the frame on screen. A finger that goes down outside
 * the picture does not touch the app; one that moves out of it stays at the
 * edge, so a pinch that spreads past the picture still zooms.
 */
static void touch_at(int finger, int x, int y, int down)
{
    int *t = finger ? &g_touch2 : &g_touch, *tx = finger ? &g_tx2 : &g_tx, *ty = finger ? &g_ty2 : &g_ty;
    if (!down || g_shown_screen < 0 || !g_view_w) {
        if (!down && *t && g_unsent[finger])
            g_lift[finger] = 1; /* released once the down is sent */
        else
            *t = 0;
        return;
    }
    x = (x - g_view_x) * g_shown_w / g_view_w;
    y = (y - g_view_y) * g_shown_h / g_view_h;
    if (x < 0 || x >= g_shown_w || y < 0 || y >= g_shown_h) {
        if (!*t)
            return;
        x = x < 0 ? 0 : x >= g_shown_w ? g_shown_w - 1 : x;
        y = y < 0 ? 0 : y >= g_shown_h ? g_shown_h - 1 : y;
    }
    if (!*t)
        g_unsent[finger] = 1;
    g_lift[finger] = 0;
    *t = 1;
    *tx = x;
    *ty = y;
}

static void show_app_menu(void);
static void menu_action(int item);
static void choose_app(int i);

/* KEY (sym as the phone produced it) and NAV to the Android app */
static void android_key(int flags, int cap, int sym, int mods)
{
    unsigned char m[8];
    if (!(flags & KEY_DOWN))
        return;
    if (applist_shown()) { /* not for the app; Alt+Backspace closes the list */
        if ((mods & KEYMOD_ALT) && cap == KEYCODE_BACKSPACE) {
            applist_hide();
            g_redraw = 1;
            return;
        }
        if (!((mods & KEYMOD_ALT) && cap < 0x100 && (cap | 0x20) == 'a'))
            return;
    }
    if (mods & KEYMOD_ALT) {
        if (cap < 0x100 && (cap | 0x20) == 'a') { /* Alt+A: the list of apps */
            if (!(flags & KEY_REPEAT))
                show_app_menu();
            return;
        }
        if (cap == KEYCODE_RETURN || cap == KEYCODE_BACKSPACE || cap == KEYCODE_SPACE || (cap & 0xff) == ' ') {
            if ((flags & KEY_REPEAT) || cap == KEYCODE_RETURN)
                return;
            m[0] = cap == KEYCODE_BACKSPACE ? 1 : 3; /* NAV: 1 = BACK, 3 = the app */
            send_msg(16, m, 1);
            g_last_input = now_ms();
            return;
        }
        if (cap == '0' || sym == '0' || cap == '$' || sym == '$') {
            /* Alt+0 / Alt+$: zoom out / in with a two-finger pinch on the
             * device (this phone sends one finger only). Not Alt+Z / Alt+X:
             * on the Q10 those type 7 and 8. Matched on the cap or the
             * symbol, whichever of the two the keyboard gives the key */
            if (!(flags & KEY_REPEAT)) {
                m[0] = (cap == '0' || sym == '0') ? 4 : 5; /* NAV: 4 = zoom out, 5 = zoom in */
                send_msg(16, m, 1);
                g_last_input = now_ms();
            }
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
        if (id != 0 && id != 1)
            break; /* two fingers: enough for a pinch */
        screen_get_event_property_iv(se, SCREEN_PROPERTY_SOURCE_POSITION, pos);
        if (applist_shown() && !menubar_shown()) { /* the list of apps takes it all */
            int r;
            g_touch = g_touch2 = 0;
            if (id != 0)
                break;
            r = applist_touch(type, pos[0], pos[1]);
            g_redraw = 1;
            if (r == MB_CLOSED)
                applist_hide();
            else if (r >= 0) {
                applist_hide();
                choose_app(r);
            }
            break;
        }
        if (menubar_shown()) { /* the menu takes the touch, the app gets none */
            int r;
            g_touch = g_touch2 = 0;
            if (id != 0)
                break;
            r = menubar_touch(type, pos[0], pos[1]);
            g_redraw = 1;
            if (r >= 0)
                menu_action(r);
            break;
        }
        touch_at(id, pos[0], pos[1], type != SCREEN_EVENT_MTOUCH_RELEASE);
        break;
    }
    }
}

/*
 * Active Frame: a fixed picture (assets/cover.png), never the last screen,
 * which may show private data such as a balance; a label names the app in
 * use (the one the server says is on screen, else the one we ask for).
 */
static void update_cover(void)
{
    navigator_window_cover_attribute_t *a;
    navigator_window_cover_label_t *label = NULL;
    char path[PATH_MAX], title[80] = "";
    const char *want = g_app_current[0] ? g_app_current : g_conf.profile;
    int i;
    if (!getcwd(path, sizeof path - 32) || navigator_window_cover_attribute_create(&a) != BPS_SUCCESS)
        return;
    strcat(path, "/app/native/assets/cover.png");
    navigator_window_cover_attribute_set_file(a, path);
    navigator_window_cover_attribute_set_transition(a, NAVIGATOR_WINDOW_COVER_TRANSITION_FADE);
    pthread_mutex_lock(&g_apps_m);
    for (i = 0; i < g_apps_n && want[0]; i++)
        if (!strcmp(g_app_name[i], want))
            snprintf(title, sizeof title, "%s", g_app_title[i]);
    pthread_mutex_unlock(&g_apps_m);
    if (title[0] && navigator_window_cover_attribute_add_label(a, title, &label) == BPS_SUCCESS)
        navigator_window_cover_label_set_color(label, 255, 255, 255);
    if (navigator_window_cover_update(a) != BPS_SUCCESS)
        logmsg("cover update failed: %s\n", strerror(errno));
    if (label)
        navigator_window_cover_label_destroy(label);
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
    if (!g_active) {
        menubar_hide();
        applist_hide();
        update_cover();
    }
    logmsg("%s %d -> active %d\n", why, value, g_active);
    g_redraw = 1;
    if (!g_active) {
        pthread_mutex_lock(&g_send_lock);
        if (g_fd >= 0)
            shutdown(g_fd, SHUT_RDWR);
        pthread_mutex_unlock(&g_send_lock);
    }
}

/* drop the connection: the network thread connects again (new route) */
static void reconnect(void)
{
    pthread_mutex_lock(&g_send_lock);
    if (g_fd >= 0)
        shutdown(g_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_send_lock);
}

static void handle_navigator_event(bps_event_t *ev)
{
    if (files_navigator_event(ev)) /* the file picker's card */
        return;
    switch (bps_event_get_code(ev)) {
    case NAVIGATOR_SWIPE_DOWN: /* the usual BB10 gesture for an app's menu */
        show_app_menu();
        break;
    case NAVIGATOR_INVOKE_TARGET: { /* a tap on a notification: its profile */
        const navigator_invoke_invocation_t *inv = navigator_invoke_event_get_invocation(ev);
        const char *data = inv ? navigator_invoke_invocation_get_data(inv) : NULL;
        int n = inv ? navigator_invoke_invocation_get_data_length(inv) : 0;
        char route[80];
        if (!data || n <= 0 || n > 60)
            break;
        snprintf(route, sizeof route, "android:%.*s", n, data);
        if (strcmp(route, g_route)) {
            snprintf(g_route, sizeof g_route, "%s", route);
            logmsg("opened from a notification: %s\n", g_route);
            reconnect();
        }
        break;
    }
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

/* --- pairing (the dialogs live on the main thread, the network work in its own) */

static dialog_instance_t g_dialog;
static char g_pair_input[200];
static volatile int g_pair_state; /* 1 running, 2 done ok, 3 failed */
static char g_pair_msg[300], g_pair_fp[48];

static void show_dialog_prompt(const char *problem)
{
    char msg[700];
    if (g_dialog)
        return;
    snprintf(msg, sizeof msg,
             "%s%sOn the server run:  streamand pair\nThen type here the server's address and the code, "
             "separated by a space (for example: 192.0.2.10 ABCD-EFGH-JKM; add :port if not 3970). "
             "With only the code, the last server is used.",
             problem ? problem : "", problem ? "\n\n" : "");
    dialog_create_prompt(&g_dialog);
    dialog_set_title_text(g_dialog, "Pair StreamAnd");
    dialog_set_prompt_message_text(g_dialog, msg);
    dialog_set_prompt_input_placeholder(g_dialog, "address code");
    dialog_add_button(g_dialog, "Pair", true, "pair", true);
    dialog_add_button(g_dialog, "Quit", true, "quit", true);
    dialog_set_group_id(g_dialog, g_group);
    if (dialog_show(g_dialog) != BPS_SUCCESS)
        logmsg("dialog: %s\n", strerror(errno));
}

static void show_alert(const char *text, const char *context)
{
    if (g_dialog)
        return;
    dialog_create_alert(&g_dialog);
    dialog_set_alert_message_text(g_dialog, text);
    dialog_add_button(g_dialog, "OK", true, context, true);
    dialog_set_group_id(g_dialog, g_group);
    if (dialog_show(g_dialog) != BPS_SUCCESS)
        logmsg("dialog: %s\n", strerror(errno));
}

static void *pair_thread(void *arg)
{
    char host[128] = "", code[64] = "", name[64] = "BlackBerry";
    deviceinfo_details_t *d = NULL;
    (void)arg;
    if (sscanf(g_pair_input, "%127s %63s", host, code) == 1) { /* only the code: the last server */
        snprintf(code, sizeof code, "%s", host);
        if (g_conf.host[0])
            snprintf(host, sizeof host, "%s:%d", g_conf.host, g_conf.port);
        else
            host[0] = 0;
    }
    if (deviceinfo_get_details(&d) == BPS_SUCCESS) {
        if (deviceinfo_details_get_model_name(d))
            snprintf(name, sizeof name, "%s", deviceinfo_details_get_model_name(d));
        deviceinfo_free_details(&d);
    }
    if (!host[0] || !code[0])
        snprintf(g_pair_msg, sizeof g_pair_msg, "Type the address and the code.");
    else if (pair_with(host, code, name, g_pair_msg, sizeof g_pair_msg, g_pair_fp, sizeof g_pair_fp) == 0)
        snprintf(g_pair_msg, sizeof g_pair_msg,
                 "Paired as \"%s\".\n\nServer fingerprint:\n%s\n\nIt must match the one shown by "
                 "streamand pair.", g_conf.keyid, g_pair_fp);
    g_pair_state = g_pair_msg[0] == 'P' && !strncmp(g_pair_msg, "Paired", 6) ? 2 : 3;
    logmsg("pairing with \"%s\": %s\n", host, g_pair_state == 2 ? "ok" : g_pair_msg);
    return NULL;
}

/* the background service (service.c): notifications in the Hub */
static void start_service(void)
{
    navigator_invoke_invocation_t *inv = NULL;
    if (navigator_invoke_invocation_create(&inv) != BPS_SUCCESS)
        return;
    navigator_invoke_invocation_set_target(inv, "io.github.damianolampisti00.streamand.service");
    navigator_invoke_invocation_set_action(inv, "io.github.damianolampisti00.streamand.service.START");
    if (navigator_invoke_invocation_send(inv) != BPS_SUCCESS)
        logmsg("service start failed\n");
    navigator_invoke_invocation_destroy(inv);
}

/* the lists behind the menu bar's items */
enum { MENU_NONE, MENU_ADD, MENU_REMOVE };
static int g_menu_open;

/* a tap only selects, Open confirms: the finger of the swipe that opened the
 * list lifts over its first row, and with "close on selection" that release
 * picked it */

static void show_list(int kind, const char *title, const char **items, int n, int sel, const char *ok)
{
    dialog_create_popuplist(&g_dialog);
    dialog_set_title_text(g_dialog, title);
    dialog_set_popuplist_items(g_dialog, items, n);
    if (sel >= 0)
        dialog_set_popuplist_selected_indices(g_dialog, &sel, 1);
    dialog_set_popuplist_cancel_on_selection(g_dialog, false);
    dialog_add_button(g_dialog, "Cancel", true, "cancel", true);
    dialog_add_button(g_dialog, ok, true, "open", true);
    dialog_set_group_id(g_dialog, g_group);
    g_menu_open = kind;
    if (dialog_show(g_dialog) != BPS_SUCCESS)
        logmsg("dialog: %s\n", strerror(errno));
}

/*
 * The menu bar (swipe down or Alt+A, again to close): "Select an app", "Send
 * a file", and for a phone that may, "Add an app" and "Remove an app".
 */
enum { ACT_SELECT, ACT_ADD, ACT_REMOVE, ACT_SEND };
#define MENU_ITEMS 4
static int g_menu_act[MENU_ITEMS];

static void show_app_menu(void)
{
    const char *labels[MENU_ITEMS];
    int icons[MENU_ITEMS], n = 0;
    if (menubar_shown()) {
        menubar_close();
        g_redraw = 1;
        return;
    }
    if (g_dialog || !g_paired)
        return;
    labels[n] = "Select an app", icons[n] = MB_ICON_APPS, g_menu_act[n++] = ACT_SELECT;
    labels[n] = "Send a file", icons[n] = MB_ICON_SEND, g_menu_act[n++] = ACT_SEND;
    pthread_mutex_lock(&g_apps_m);
    if (g_apps_manage) {
        labels[n] = "Add an app", icons[n] = MB_ICON_ADD, g_menu_act[n++] = ACT_ADD;
        labels[n] = "Remove an app", icons[n] = MB_ICON_REMOVE, g_menu_act[n++] = ACT_REMOVE;
    }
    pthread_mutex_unlock(&g_apps_m);
    menubar_set_items(labels, icons, n);
    menubar_open();
    g_touch = g_touch2 = 0; /* the finger of the swipe no longer touches the app */
    g_redraw = 1;
}

/* the list of the server's apps, the current one selected */
static void show_select_menu(void)
{
    const char *items[MAX_APPS];
    int i, n, sel = -1;
    pthread_mutex_lock(&g_apps_m);
    n = g_apps_n;
    for (i = 0; i < n; i++) {
        items[i] = g_app_title[i];
        if (!strcmp(g_app_name[i], g_app_current))
            sel = i;
    }
    pthread_mutex_unlock(&g_apps_m);
    if (!n) {
        show_alert(g_connected ? "There are no apps on the list yet." : "Not connected to the server yet.", "ok");
        return;
    }
    applist_show("Select an app", "Cancel", items, n, sel);
    g_touch = g_touch2 = 0;
    g_redraw = 1;
}

/* the device's apps that are not on the list yet (they arrived: INSTALLED) */
static void show_add_menu(void)
{
    const char *items[MAX_INSTALLED];
    int i, n;
    pthread_mutex_lock(&g_apps_m);
    n = g_inst_n;
    for (i = 0; i < n; i++)
        items[i] = g_inst_title[i];
    pthread_mutex_unlock(&g_apps_m);
    if (!n) {
        show_alert("All the device's apps are already on the list.", "ok");
        return;
    }
    show_list(MENU_ADD, "Add an app", items, n, -1, "Add");
}

static void show_remove_menu(void)
{
    const char *items[MAX_APPS];
    int i, n;
    pthread_mutex_lock(&g_apps_m);
    n = g_apps_n;
    for (i = 0; i < n; i++)
        items[i] = g_app_title[i];
    pthread_mutex_unlock(&g_apps_m);
    if (!n) {
        show_alert("There are no apps on the list.", "ok");
        return;
    }
    show_list(MENU_REMOVE, "Remove an app", items, n, -1, "Remove");
}

/* an item of the menu bar was tapped */
static void menu_action(int item)
{
    if (item < 0 || item >= MENU_ITEMS || g_dialog)
        return;
    switch (g_menu_act[item]) {
    case ACT_SELECT:
        show_select_menu();
        break;
    case ACT_SEND: /* the system file picker; files.c sends what is picked */
        if (!g_connected) {
            show_alert("Not connected to the server yet.", "ok");
            break;
        }
        files_pick();
        break;
    case ACT_ADD:
        if (!g_connected) {
            show_alert("Not connected to the server yet.", "ok");
            break;
        }
        send_msg(MSG_LIST_APPS, (const unsigned char *)"", 0); /* INSTALLED comes back */
        logmsg("asking for the device's apps\n");
        break;
    case ACT_REMOVE:
        show_remove_menu();
        break;
    }
}

/* the main loop: the device's list arrived, or the server added an app */
static void menu_step(void)
{
    char added[64] = "";
    int i;
    if (g_dialog)
        return;
    if (g_inst_ready) {
        g_inst_ready = 0;
        show_add_menu();
        return;
    }
    if (g_pick_app && g_active && !menubar_shown() && !applist_shown()) {
        g_pick_app = 0;
        show_select_menu();
        return;
    }
    pthread_mutex_lock(&g_apps_m);
    if (g_app_added[0]) {
        snprintf(added, sizeof added, "%s", g_app_added);
        g_app_added[0] = 0;
    }
    pthread_mutex_unlock(&g_apps_m);
    if (!added[0])
        return;
    for (i = 0; i < g_apps_n; i++)
        if (!strcmp(g_app_name[i], added))
            choose_app(i); /* the new app, at once */
}

/* switch to profile i of the list (and remember it for the next start) */
static void choose_app(int i)
{
    char name[64];
    pthread_mutex_lock(&g_apps_m);
    if (i < 0 || i >= g_apps_n) {
        pthread_mutex_unlock(&g_apps_m);
        return;
    }
    snprintf(name, sizeof name, "%s", g_app_name[i]);
    pthread_mutex_unlock(&g_apps_m);
    if (strcmp(g_conf.profile, name)) {
        snprintf(g_conf.profile, sizeof g_conf.profile, "%s", name);
        write_config();
    }
    snprintf(g_route, sizeof g_route, "android:%s", name);
    if (strcmp(name, g_app_current)) { /* the one on screen: nothing to do */
        logmsg("app chosen: %s\n", name);
        reconnect();
    }
}

static void handle_dialog_event(bps_event_t *ev)
{
    const char *ctx;
    if (bps_event_get_code(ev) == DIALOG_RESPONSE && files_dialog_event(ev)) /* a toast, an offer */
        return;
    if (bps_event_get_code(ev) != DIALOG_RESPONSE || dialog_event_get_dialog_instance(ev) != g_dialog)
        return;
    ctx = dialog_event_get_selected_context(ev);
    if (g_menu_open) {
        int *idx = NULL, n = 0, kind = g_menu_open, i = -1;
        g_menu_open = 0;
        if (ctx && !strcmp(ctx, "open") &&
            dialog_event_get_popuplist_selected_indices(ev, &idx, &n) == BPS_SUCCESS && n > 0)
            i = idx[0];
        if (idx)
            bps_free(idx);
        dialog_destroy(g_dialog);
        g_dialog = 0;
        if (i < 0)
            return;
        if (kind == MENU_ADD && i < g_inst_n) {
            send_msg(MSG_ADD_APP, (const unsigned char *)g_inst_pkg[i], strlen(g_inst_pkg[i]));
            logmsg("adding %s\n", g_inst_pkg[i]);
        } else if (kind == MENU_REMOVE && i < g_apps_n) {
            char name[64];
            snprintf(name, sizeof name, "%s", g_app_name[i]);
            send_msg(MSG_REMOVE_APP, (const unsigned char *)name, strlen(name));
            logmsg("removing %s\n", name);
            if (!strcmp(name, g_app_current)) { /* the one on screen: back to the server's default */
                g_conf.profile[0] = 0;
                write_config();
                snprintf(g_route, sizeof g_route, "android");
            }
        }
        return;
    }
    if (ctx && !strcmp(ctx, "pair")) {
        const char *in = dialog_event_get_prompt_input_field(ev);
        pthread_t t;
        snprintf(g_pair_input, sizeof g_pair_input, "%s", in ? in : "");
        g_pair_state = 1;
        pthread_create(&t, NULL, pair_thread, NULL);
        pthread_detach(t);
    } else if (ctx && !strcmp(ctx, "paired")) {
        set_active(g_active); /* wakes the network thread */
    } else if (ctx && !strcmp(ctx, "quit"))
        quit_all();
    dialog_destroy(g_dialog);
    g_dialog = 0;
    if (ctx && !strcmp(ctx, "retry"))
        show_dialog_prompt(g_pair_msg);
}

/* called by the main loop: pairing results, a refused key */
static void pairing_step(void)
{
    if (g_pair_state == 2 && !g_dialog) {
        g_pair_state = 0;
        snprintf(g_route, sizeof g_route, LOBBY_ROUTE);
        g_paired = 1;
        start_service();
        show_alert(g_pair_msg, "paired");
    } else if (g_pair_state == 3 && !g_dialog) {
        g_pair_state = 0;
        show_alert(g_pair_msg, "retry");
    } else if (g_refused && !g_dialog && !g_pair_state) {
        g_refused = 0;
        show_dialog_prompt("The server refused this phone's key (removed with streamand revoke?).");
    }
}

int main(int argc, char **argv)
{
    pthread_t th_net, th_audio, th_decode, th_power;
    yuv_t frame; /* geometry of the picture on screen (its planes are not used) */
    uint32_t input_seq = 0;
    int have_frame = 0, rc, drawn_look = -1;
    int up_touch = 0, up_tx = 0, up_ty = 0, up_touch2 = 0, up_tx2 = 0, up_ty2 = 0; /* the last INPUT sent */
    double up_sent = 0;
    double t_stats, t_tick, last_shown_ms = 0;
    (void)argc;
    (void)argv;

    rename("data/client.log", "data/client.log.1"); /* the last run's log survives a crash */
    g_log = fopen("data/client.log", "w");
    g_paired = read_config() == 0;
    snprintf(g_route, sizeof g_route, LOBBY_ROUTE);
    g_h264_ok = omx_h264_available();
    logmsg("StreamAnd client, %s, route %s, h264 %s\n",
           g_paired ? g_conf.host : "not paired", g_route, g_h264_ok ? "omx" : "off");
    memset(&frame, 0, sizeof frame);

    bps_initialize();
    g_main_chid = bps_channel_get_active();
    g_frame_domain = bps_register_domain();
    navigator_request_events(0);
    dialog_request_events(0);
    rc = gl_init();
    if (rc) {
        logmsg("gl_init failed %d\n", rc);
        return 1;
    }
    yuv_setup();
    menubar_init(g_sw, g_sh);

    dbox.q_rd = dbox.q_n = dbox.woke = 0;
    dbox.busy = dbox.writing = -1;
    if (g_paired)
        start_service(); /* in case it is not running (it also starts at boot) */
    else
        show_dialog_prompt(NULL);
    pthread_create(&th_net, NULL, net_thread, NULL);
    pthread_create(&th_audio, NULL, audio_thread, NULL);
    pthread_create(&th_decode, NULL, decode_thread, NULL);
    pthread_create(&th_power, NULL, power_thread, NULL);

    t_stats = t_tick = now_ms();
    while (!g_quit) {
        bps_event_t *ev = NULL;
        int r, look, wait, has_frame, did_draw = 0;
        unsigned char in[16];
        double t = now_ms(), t_draw = 0;

        /*
         * Battery (2026-10-13): no redraw at a fixed 60 Hz any more. The loop
         * ticks at 60 Hz for the input snapshot, sleeping in bps_get_event
         * (keys, touch, and decoded frames wake it at once), and draws only
         * when something changed: a new frame or the connection colour. In the
         * background it neither draws nor sends.
         */
        pairing_step();
        menu_step();
        files_step(g_group, g_dialog != 0);
        pthread_mutex_lock(&dbox.m);
        has_frame = dbox.q_n > 0;
        if (!has_frame)
            dbox.woke = 0;
        pthread_mutex_unlock(&dbox.m);
        /* background: sleep until an event (a wait of 0 here would spin at
         * 100% CPU while minimised or locked) */
        if (!g_active) {
            wait = -1;
            t_tick = t;
        } else if (has_frame || g_redraw || menubar_moving()) {
            wait = 0;
            t_tick = t;
        } else {
            if (t_tick < t || t_tick > t + 1000.0 / 60)
                t_tick = t + 1000.0 / 60;
            wait = (int)(t_tick - t);
            if (wait < 0)
                wait = 0;
        }
        if (bps_get_event(&ev, wait) == BPS_SUCCESS)
            while (ev) {
                if (bps_event_get_domain(ev) == screen_get_domain())
                    handle_screen_event(ev);
                else if (bps_event_get_domain(ev) == navigator_get_domain())
                    handle_navigator_event(ev);
                else if (bps_event_get_domain(ev) == dialog_get_domain())
                    handle_dialog_event(ev);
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
            int changed = g_touch != up_touch || (g_touch && (g_tx != up_tx || g_ty != up_ty)) ||
                          g_touch2 != up_touch2 || (g_touch2 && (g_tx2 != up_tx2 || g_ty2 != up_ty2));
            if (changed)
                g_last_input = now;
            if (changed || (now - g_last_input < 3000 && now - up_sent >= 100) || now - up_sent >= 2000) {
                up_touch = g_touch;
                up_tx = g_tx;
                up_ty = g_ty;
                up_touch2 = g_touch2;
                up_tx2 = g_tx2;
                up_ty2 = g_ty2;
                up_sent = now;
                put_u32(in, input_seq++);
                put_u16(in + 4, 0); /* buttons: unused by Android apps */
                put_u16(in + 6, g_tx);
                put_u16(in + 8, g_ty);
                in[10] = g_touch;
                put_u16(in + 11, g_tx2); /* the second finger (older servers ignore it) */
                put_u16(in + 13, g_ty2);
                in[15] = g_touch2;
                send_msg(10, in, sizeof in);
                g_unsent[0] = g_unsent[1] = 0;
                if (g_lift[0])
                    g_touch = g_lift[0] = 0; /* the next tick sends the release */
                if (g_lift[1])
                    g_touch2 = g_lift[1] = 0;
            }
        }

        pthread_mutex_lock(&dbox.m);
        r = dbox_pop_slot();
        pthread_mutex_unlock(&dbox.m);
        if (r >= 0) {
            if (g_active) {
                t_draw = now_ms();
                yuv_upload(&dbox.buf[r]); /* GL copies the planes here */
                did_draw = 1;
                frame = dbox.buf[r];
                have_frame = 1;
                g_shown_screen = dbox.screen[r];
                g_shown_w = frame.w;
                g_shown_h = frame.h;
                st.frames_shown++;
                if (last_shown_ms > 0) {
                    double gap = t_draw - last_shown_ms;
                    if (gap <= 250.0 && gap > st.frame_gap_max_ms)
                        st.frame_gap_max_ms = gap;
                }
                last_shown_ms = t_draw;
                g_redraw = 1;
            }
            pthread_mutex_lock(&dbox.m);
            dbox.busy = -1;
            pthread_mutex_unlock(&dbox.m);
        }
        if (g_shown_screen < 0)
            g_touch = g_touch2 = 0;
        look = g_connected | have_frame << 1;
        if (menubar_moving())
            g_redraw = 1; /* the menu bar slides: every tick */
        if (g_active && (g_redraw || look != drawn_look)) {
            if (!did_draw)
                t_draw = now_ms();
            draw(&frame, have_frame);
            applist_draw();
            menubar_draw();
            eglSwapBuffers(g_dpy, g_surf);
            did_draw = 1;
            g_redraw = 0;
            drawn_look = look;
        }
        if (did_draw) {
            double dt = now_ms() - t_draw;
            st.draw_ms_sum += dt;
            st.draw_n++;
            if (dt > st.draw_ms_max)
                st.draw_ms_max = dt;
        }

        if (now_ms() - t_stats >= 10000) {
            double s = (now_ms() - t_stats) / 1000;
            pthread_mutex_lock(&ring.m);
            logmsg("rx %.1f/s shown %.1f/s replaced %u | decode %.2f ms draw %.1f/%.1f ms gap %.1f ms | audio %.1f pkt/s "
                   "interval %.1f/%.1f ms >40 %u ring %u B gaps %u trims %u speed %+.2f%%\n",
                   st.frames_rx / s, st.frames_shown / s, st.frames_replaced,
                   st.frames_decoded ? st.decode_ms / st.frames_decoded : 0,
                   st.draw_n ? st.draw_ms_sum / st.draw_n : 0, st.draw_ms_max, st.frame_gap_max_ms,
                   st.audio_pkts / s,
                   st.audio_intervals ? st.audio_interval_sum_ms / st.audio_intervals : 0,
                   st.audio_interval_max_ms, st.audio_over40_ms, (unsigned)ring.fill,
                   st.underruns, st.trims, st.ratio_n ? (st.ratio_sum / st.ratio_n - 1) * 100 : 0.0);
            pthread_mutex_unlock(&ring.m);
            st.frames_rx = st.frames_decoded = st.frames_shown = st.frames_replaced = st.audio_pkts = 0;
            st.underruns = st.trims = st.ratio_n = st.draw_n = 0;
            st.audio_interval_sum_ms = st.audio_interval_max_ms = 0;
            st.audio_intervals = st.audio_over40_ms = 0;
            st.ratio_sum = 0;
            st.decode_ms = st.draw_ms_sum = st.draw_ms_max = st.frame_gap_max_ms = 0;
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
        send_msg(MSG_QUIT, (const unsigned char *)"", 0);
    else if (g_paired) {
        pthread_join(th_net, NULL); /* idle in the background: quit_all() woke it */
        g_quit = 0;                 /* the reads below must not give up at once */
        if (connect_server(g_route) == 0) {
            send_msg(MSG_QUIT, (const unsigned char *)"", 0);
            conn_close();
        }
        g_quit = 1;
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
