/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The StreamAnd authors
 *
 * StreamAnd's background service (a headless process, started at boot and
 * by the app): keeps one connection to the server on ROUTE "notify" and
 * turns the Android device's notifications into Hub notifications. Tapping
 * one opens the app on that notification's profile.
 *
 * Battery: the connection is idle between notifications; the service sleeps
 * in select() and only wakes to ping the server (every 4.5 minutes at home,
 * 50 s through a tunnel, whose proxies close idle connections at ~100 s) and
 * when the network changes. A dead connection is noticed by a missing PONG.
 *
 * After a drop it reconnects with a growing pause (5 s up to 5 minutes); a
 * key the server refuses waits an hour (pair again in the app). The last
 * notification number is kept in data/notify.seq, so what arrived while the
 * phone was away comes on the next connection.
 *
 * Log: data/service.log (kept below 256 KB).
 */
#include <time.h> /* before bps/notification.h, which uses time_t */
#include <bps/bps.h>
#include <bps/navigator.h>
#include <bps/netstatus.h>
#include <bps/notification.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "net.h"

#define PING_LAN_MS (270 * 1000)
#define PING_REMOTE_MS (80 * 1000)
#define PONG_WAIT_MS (30 * 1000)
#define SEQ_PATH "data/notify.seq"
#define OPEN_TARGET "io.github.damianolampisti00.streamand.open"

static int remote_ping_ms(void)
{
    if (g_conf.ping_remote >= 30 && g_conf.ping_remote <= 1800)
        return g_conf.ping_remote * 1000;
    return PING_REMOTE_MS;
}

/* Align pings to Unix-epoch multiples of interval_ms so concurrent
 * background services share one cellular RRC window instead of waking
 * separately. */
static double next_aligned_ms(int interval_ms)
{
    struct timespec rt;
    int64_t epoch_ms;
    int delay;
    if (clock_gettime(CLOCK_REALTIME, &rt) != 0)
        return now_ms() + interval_ms;
    epoch_ms = (int64_t)rt.tv_sec * 1000 + rt.tv_nsec / 1000000;
    delay = interval_ms - (int)(epoch_ms % interval_ms);
    if (delay < 5000)
        delay += interval_ms;
    return now_ms() + delay;
}

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_c = PTHREAD_COND_INITIALIZER;
static volatile int g_kick; /* the network changed, or the app asked: reconnect now */

static uint32_t load_seq(void)
{
    FILE *f = fopen(SEQ_PATH, "r");
    unsigned v = 0;
    if (f) {
        if (fscanf(f, "%u", &v) != 1)
            v = 0;
        fclose(f);
    }
    return v;
}

static void save_seq(uint32_t v)
{
    FILE *f = fopen(SEQ_PATH ".new", "w");
    if (!f)
        return;
    fprintf(f, "%u\n", (unsigned)v);
    if (fclose(f) == 0)
        rename(SEQ_PATH ".new", SEQ_PATH);
}

/* one notification from the server -> the Hub */
static void show(const char *json)
{
    char id[40], profile[64], app[80], title[256], text[1024], sub[1300];
    notification_message_t *m = NULL;
    if (json_str(json, "id", id, sizeof id) || notification_message_create(&m) != BPS_SUCCESS)
        return;
    notification_message_set_item_id(m, id);
    if (strstr(json, "\"removed\": true")) {
        notification_delete(m); /* gone on the device: gone from the Hub */
        notification_message_destroy(&m);
        return;
    }
    json_str(json, "profile", profile, sizeof profile);
    if (json_str(json, "app", app, sizeof app) || !app[0])
        snprintf(app, sizeof app, "%s", profile);
    title[0] = text[0] = 0;
    json_str(json, "title", title, sizeof title);
    json_str(json, "text", text, sizeof text);
    if (title[0] && text[0])
        snprintf(sub, sizeof sub, "%s: %s", title, text);
    else
        snprintf(sub, sizeof sub, "%s", title[0] ? title : text);
    notification_message_set_title(m, app);
    notification_message_set_subtitle(m, sub);
    notification_message_set_invocation_target(m, OPEN_TARGET);
    notification_message_set_invocation_action(m, "bb.action.OPEN");
    notification_message_set_invocation_type(m, "application/x-streamand-profile");
    notification_message_set_invocation_payload(m, profile, strlen(profile));
    if (notification_notify(m) != BPS_SUCCESS)
        logmsg("notify failed: %s\n", strerror(errno));
    notification_message_destroy(&m);
}

/* waits ms milliseconds, or less if something kicks us */
static void pause_ms(int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += ms % 1000 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_m);
    while (!g_kick && !g_quit)
        if (pthread_cond_timedwait(&g_c, &g_m, &ts) == ETIMEDOUT)
            break;
    g_kick = 0;
    pthread_mutex_unlock(&g_m);
}

static void kick(void)
{
    pthread_mutex_lock(&g_m);
    g_kick = 1;
    pthread_cond_broadcast(&g_c);
    pthread_mutex_unlock(&g_m);
    pthread_mutex_lock(&g_send_lock); /* a live connection: drop it, reconnect at once */
    if (g_fd >= 0)
        shutdown(g_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_send_lock);
}

static void *net_thread(void *arg)
{
    unsigned char *body = NULL, ack[4];
    size_t cap = 0, len;
    int backoff = 5000;
    (void)arg;
    bps_initialize(); /* notifications are sent from this thread */
    while (!g_quit) {
        int rc, type, interval;
        double ping_at, pong_due = 0;
        uint32_t seq;
        if (read_config()) { /* not paired yet: the app kicks us after pairing */
            pause_ms(3600 * 1000);
            continue;
        }
        g_kick = 0;
        rc = connect_server("notify");
        if (rc) {
            int wait = rc == -2 ? 3600 * 1000 : backoff;
            logmsg(rc == -2 ? "key refused: waiting an hour (pair again in the app)\n" : "no server, next try in %d s\n",
                   wait / 1000);
            pause_ms(wait);
            backoff = backoff * 2 > 300000 ? 300000 : backoff * 2;
            continue;
        }
        backoff = 5000;
        seq = load_seq();
        put_u32(ack, seq);
        send_msg(MSG_NOTIFY_ACK, ack, 4); /* resend what came after this */
        interval = g_remote_mode ? remote_ping_ms() : PING_LAN_MS;
        ping_at = next_aligned_ms(interval);
        logmsg("listening (last %u, ping every %d s)\n", (unsigned)seq, interval / 1000);
        while (!g_quit) {
            double now = now_ms(), wake = pong_due ? pong_due : ping_at;
            rc = recv_msg(&type, &body, &cap, &len, wake > now ? (int)(wake - now) : 0);
            if (rc < 0)
                break;
            if (rc == 1) { /* timeout */
                if (pong_due) {
                    logmsg("no PONG: connection dead\n");
                    break;
                }
                send_msg(MSG_PING, (const unsigned char *)"", 0);
                pong_due = now_ms() + PONG_WAIT_MS;
                continue;
            }
            if (type == MSG_PONG) {
                pong_due = 0;
                ping_at = next_aligned_ms(interval);
            } else if (type == MSG_NOTIFY && len > 4) {
                seq = get_u32(body);
                show((const char *)body + 4);
                save_seq(seq);
                ping_at = next_aligned_ms(interval); /* traffic proves the link: no ping needed yet */
            } else if (type == MSG_HELLO) {
                logmsg("the server sent a notice instead: refused?\n");
                break;
            }
        }
        conn_close();
        logmsg("disconnected\n");
        if (!g_quit)
            pause_ms(2000);
    }
    free(body);
    return NULL;
}

static void rotate_log(void)
{
    struct stat st;
    if (stat("data/service.log", &st) == 0 && st.st_size > 256 * 1024)
        rename("data/service.log", "data/service.log.1");
    g_log = fopen("data/service.log", "a");
}

int main(void)
{
    pthread_t th;
    char iface[32] = "";
    signal(SIGPIPE, SIG_IGN);
    rotate_log();
    logmsg("service started\n");
    bps_initialize();
    navigator_request_events(0);
    netstatus_request_events(0);
    pthread_create(&th, NULL, net_thread, NULL);
    while (!g_quit) {
        bps_event_t *ev = NULL;
        if (bps_get_event(&ev, -1) != BPS_SUCCESS || !ev)
            continue;
        if (bps_event_get_domain(ev) == netstatus_get_domain()) {
            /* Wi-Fi <-> mobile data, or back online: the old connection is
             * probably dead and the LAN address may (not) answer now */
            const char *i = netstatus_event_get_default_interface(ev);
            if (strcmp(i ? i : "", iface)) {
                int first = !iface[0];
                logmsg("network: %s -> %s\n", iface[0] ? iface : "none", i && i[0] ? i : "none");
                snprintf(iface, sizeof iface, "%s", i ? i : "");
                if (!first || g_fd < 0) /* the first report comes at start: no need to drop a fresh link */
                    kick();
            }
        } else if (bps_event_get_domain(ev) == navigator_get_domain()) {
            int code = bps_event_get_code(ev);
            if (code == NAVIGATOR_EXIT) {
                logmsg("exit\n");
                g_quit = 1;
                kick();
            } else if (code == NAVIGATOR_INVOKE_TARGET) {
                logmsg("invoked: settings may have changed\n"); /* after pairing */
                kick();
            }
        }
    }
    pthread_join(th, NULL);
    bps_shutdown();
    return 0;
}
