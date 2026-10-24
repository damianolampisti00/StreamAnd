/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The StreamAnd authors
 *
 * Files between this phone and the Android device (docs/protocol.md, Files).
 *
 * Up: "Send a file" in the menu opens the system file picker (a card, the
 * one the Hub and the Browser use). The file goes to the server, which puts
 * it where the device's own file picker lists it first under Recent, so a
 * web page's "attach" finds it at once.
 *
 * Down: the server offers what the device downloads during a session; Save
 * puts it in the phone's Downloads folder (hidden as ".name.part" until it
 * is whole).
 *
 * The card hides the app, which then disconnects (main.c, apply_window):
 * the upload starts once it is connected again.
 */
/* 64-bit stat/fopen: on the SD card (/accounts/1000/removable/sdcard) the
 * 32-bit stat() fails with EOVERFLOW ("Value too large") */
#define _FILE_OFFSET_BITS 64
#include <bps/dialog.h>
#include <bps/navigator.h>
#include <bps/navigator_invoke.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "files.h"
#include "net.h"

#define CHUNK 32768                    /* bytes of a file in one FILE_DATA */
#define MAX_FILE (100L * 1024 * 1024)  /* as the server */
#define DOWNLOADS "/accounts/1000/shared/downloads"
#define PICK_ID "streamand-file-picker"

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; /* offers, the download */
static volatile int connected;

/* ---------------------------------------------------------------- toasts */

static pthread_mutex_t tm = PTHREAD_MUTEX_INITIALIZER; /* its own: callers may hold m */
static char toast_text[400];
static volatile int toast_ready;
static dialog_instance_t toast;

/* any thread: a short message, shown by the main thread */
static void toast_later(const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&tm);
    va_start(ap, fmt);
    vsnprintf(toast_text, sizeof toast_text, fmt, ap);
    va_end(ap);
    toast_ready = 1;
    pthread_mutex_unlock(&tm);
}

static void show_toast(const char *group)
{
    char text[sizeof toast_text];
    pthread_mutex_lock(&tm);
    snprintf(text, sizeof text, "%s", toast_text);
    toast_ready = 0;
    pthread_mutex_unlock(&tm);
    if (toast) { /* the last one is still up: the new one replaces it */
        dialog_destroy(toast);
        toast = 0;
    }
    if (dialog_create_toast(&toast) != BPS_SUCCESS)
        return;
    dialog_set_toast_message_text(toast, text);
    dialog_set_group_id(toast, group);
    if (dialog_show(toast) != BPS_SUCCESS)
        logmsg("toast: %s\n", strerror(errno));
}

/* ---------------------------------------------------------------- upload */

static int pick_try;    /* 0: the picker with every file type; 1: its defaults */
static int picking;     /* its card is open */
static char up_path[PATH_MAX];
static volatile int up_busy;

void files_pick(void)
{
    /* the picker's request is PPS-encoded, as bb::cascades::pickers sends it */
    static const char *const data[2] = {
        "Mode::Picker\nType:json:[\"Picture\",\"Document\",\"Music\",\"Video\",\"Other\"]\n",
        "Mode::Picker\n",
    };
    navigator_invoke_invocation_t *inv = NULL;
    if (up_busy) {
        toast_later("A file is still being sent.");
        return;
    }
    if (navigator_invoke_invocation_create(&inv) != BPS_SUCCESS)
        return;
    navigator_invoke_invocation_set_id(inv, PICK_ID);
    navigator_invoke_invocation_set_target(inv, "sys.filepicker.target");
    navigator_invoke_invocation_set_action(inv, "bb.action.OPEN");
    navigator_invoke_invocation_set_type(inv, "application/vnd.blackberry.file_picker");
    navigator_invoke_invocation_set_data(inv, data[pick_try], strlen(data[pick_try]));
    if (navigator_invoke_invocation_send(inv) == BPS_SUCCESS) {
        picking = 1;
        logmsg("file picker opened (request %d)\n", pick_try);
    } else
        logmsg("file picker: %s\n", strerror(errno));
    navigator_invoke_invocation_destroy(inv);
}

/* the picked file from the card's answer: the first file:// URI (or bare
 * /accounts/ path), JSON slashes and percent-encoding undone */
static int picked_path(const char *data, char *out, size_t n)
{
    char *d = strdup(data), *p, *q, *e;
    size_t i = 0;
    if (!d)
        return -1;
    for (p = q = d; *p; p++) /* "\/" -> "/" */
        if (!(p[0] == '\\' && p[1] == '/'))
            *q++ = *p;
    *q = 0;
    if ((p = strstr(d, "file://")))
        p += 7;
    else if (!(p = strstr(d, "/accounts/")))
        p = NULL;
    if (p) {
        for (e = p; *e && *e != '"' && *e != ',' && *e != '\n' && *e != ']' && *e != '}'; e++)
            ;
        while (p < e && i + 1 < n) {
            if (*p == '%' && e - p >= 3 && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
                char h[3] = { p[1], p[2], 0 };
                out[i++] = (char)strtol(h, NULL, 16);
                p += 3;
            } else
                out[i++] = *p++;
        }
    }
    out[i] = 0;
    free(d);
    return i ? 0 : -1;
}

/* a JSON string's inside */
static void json_escape(const char *in, char *out, size_t n)
{
    size_t i = 0;
    for (; *in && i + 7 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\')
            out[i++] = '\\', out[i++] = c;
        else if (c < 0x20)
            i += snprintf(out + i, n - i, "\\u%04x", c);
        else
            out[i++] = c;
    }
    out[i] = 0;
}

static void *upload_thread(void *arg)
{
    static unsigned id;
    unsigned char *buf = NULL, end[5];
    char json[800], esc[600];
    const char *name = strrchr(up_path, '/') ? strrchr(up_path, '/') + 1 : up_path;
    struct stat sb;
    FILE *f = NULL;
    long sent = 0;
    int i;
    (void)arg;
    for (i = 0; i < 300 && !connected; i++) /* back from the card: connecting again */
        usleep(100000);
    if (!connected) {
        toast_later("Not connected to the server: %s was not sent.", name);
        goto out;
    }
    if (stat(up_path, &sb) || !S_ISREG(sb.st_mode) || !(f = fopen(up_path, "rb"))) {
        logmsg("upload: %s: %s\n", up_path, strerror(errno));
        toast_later("Cannot read %s.", name);
        goto out;
    }
    if (sb.st_size <= 0 || sb.st_size > MAX_FILE) {
        toast_later("%s is too big (at most 100 MB).", name);
        goto out;
    }
    if (!(buf = malloc(4 + CHUNK)))
        goto out;
    json_escape(name, esc, sizeof esc);
    snprintf(json, sizeof json, "{\"id\": %u, \"name\": \"%s\", \"size\": %ld, \"mime\": \"\"}",
             ++id, esc, (long)sb.st_size);
    if (send_msg(MSG_FILE_BEGIN, (const unsigned char *)json, strlen(json))) {
        toast_later("Not connected to the server: %s was not sent.", name);
        goto out;
    }
    toast_later("Sending %s\xE2\x80\xA6", name);
    put_u32(buf, id);
    while (sent < sb.st_size && connected) {
        size_t r = fread(buf + 4, 1, CHUNK, f);
        if (!r || send_msg(MSG_FILE_DATA, buf, 4 + r))
            break;
        sent += r;
    }
    put_u32(end, id);
    end[4] = sent == sb.st_size ? 0 : 1;
    send_msg(MSG_FILE_END, end, sizeof end);
    logmsg("upload of %s: %ld of %ld bytes\n", name, sent, (long)sb.st_size);
    if (end[4]) /* complete: the server's FILE_RESULT says how it went */
        toast_later("%s was not sent completely.", name);
out:
    if (f)
        fclose(f);
    free(buf);
    up_busy = 0;
    return NULL;
}

int files_navigator_event(bps_event_t *ev)
{
    const char *id;
    int code = bps_event_get_code(ev);
    if (!picking || (code != NAVIGATOR_INVOKE_TARGET_RESULT && code != NAVIGATOR_CHILD_CARD_CLOSED))
        return 0;
    if (code == NAVIGATOR_INVOKE_TARGET_RESULT) {
        const char *err;
        if (!(id = navigator_event_get_id(ev)) || strcmp(id, PICK_ID))
            return 0;
        if ((err = navigator_event_get_err(ev))) {
            picking = 0;
            logmsg("file picker refused: %s\n", err);
            if (!pick_try++)
                files_pick(); /* once more with the plainest request */
            else
                toast_later("The file picker did not open (%s).", err);
        }
        return 1;
    }
    {
        const char *reason = navigator_event_get_card_closed_reason(ev);
        const char *data = navigator_event_get_card_closed_data(ev);
        pthread_t t;
        picking = 0;
        logmsg("file picker closed: %s, %.300s\n", reason ? reason : "-", data ? data : "-");
        if (!data || picked_path(data, up_path, sizeof up_path)) {
            if (reason && !strcmp(reason, "error") && !pick_try++)
                files_pick();
            return 1;
        }
        up_busy = 1;
        if (pthread_create(&t, NULL, upload_thread, NULL))
            up_busy = 0;
        else
            pthread_detach(t);
    }
    return 1;
}

/* -------------------------------------------------------------- download */

#define MAX_OFFERS 8
struct offer {
    unsigned id;
    long size;
    char name[256], ask[400], yes[40], no[40], saved[320], failed[320];
};
static struct offer offers[MAX_OFFERS]; /* waiting for their dialog */
static int n_offers;
static struct offer shown;              /* in the dialog */
static dialog_instance_t offer_dialog;
static unsigned accept_pending, accept_yes; /* an answer that could not go yet */

static struct {
    unsigned id;
    FILE *f;
    long size, got;
    char tmp[PATH_MAX], path[PATH_MAX], saved[320], failed[320];
} dl; /* the download coming in (id 0: none) */

/* the device's name, made a plain file name here */
static void local_name(const char *in, char *out, size_t n)
{
    size_t i = 0;
    const char *s = strrchr(in, '/') ? strrchr(in, '/') + 1 : in;
    for (; *s && i + 1 < n; s++)
        out[i++] = (unsigned char)*s < 0x20 || strchr("\\:*?\"<>|", *s) ? '_' : *s;
    out[i] = 0;
    while (i && (out[i - 1] == '.' || out[i - 1] == ' '))
        out[--i] = 0;
    if (!out[0] || out[0] == '.') { /* hidden or empty: give it a visible name */
        char rest[256];
        snprintf(rest, sizeof rest, "%s", out);
        snprintf(out, n, "download%s", rest);
    }
}

/* DOWNLOADS/name, or "name (2).ext" and so on when it is taken */
static void free_path(const char *name, char *out, size_t n)
{
    const char *dot = strrchr(name, '.');
    int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name), k;
    struct stat sb;
    snprintf(out, n, "%s/%s", DOWNLOADS, name);
    for (k = 2; !stat(out, &sb) && k < 1000; k++)
        snprintf(out, n, "%s/%.*s (%d)%s", DOWNLOADS, stem, name, k, dot && dot != name ? dot : "");
}

static void send_accept(unsigned id, int yes)
{
    unsigned char a[5];
    put_u32(a, id);
    a[4] = yes;
    if (!connected || send_msg(MSG_FILE_ACCEPT, a, sizeof a)) {
        pthread_mutex_lock(&m);
        accept_pending = id, accept_yes = yes; /* goes with the next connection */
        pthread_mutex_unlock(&m);
    }
}

/* the dialog's answer (main thread) */
static void answer_offer(int yes)
{
    char name[256];
    if (yes) {
        local_name(shown.name, name, sizeof name);
        pthread_mutex_lock(&m);
        if (dl.f) { /* still busy with another one */
            pthread_mutex_unlock(&m);
            toast_later("Another file is still coming: try again later.");
            yes = 0;
        } else {
            free_path(name, dl.path, sizeof dl.path);
            snprintf(dl.tmp, sizeof dl.tmp, "%s/.%s.part", DOWNLOADS, name);
            if (!(dl.f = fopen(dl.tmp, "wb"))) {
                logmsg("download: %s: %s\n", dl.tmp, strerror(errno));
                toast_later("%s", shown.failed);
                yes = 0;
            } else {
                dl.id = shown.id;
                dl.size = shown.size;
                dl.got = 0;
                snprintf(dl.saved, sizeof dl.saved, "%s", shown.saved);
                snprintf(dl.failed, sizeof dl.failed, "%s", shown.failed);
            }
            pthread_mutex_unlock(&m);
        }
    }
    logmsg("offer %u (%s): %s\n", shown.id, shown.name, yes ? "save" : "not now");
    send_accept(shown.id, yes);
}

/* a download ends: whole (ok) or not */
static void finish_download(int ok)
{
    if (!dl.f)
        return;
    fclose(dl.f);
    dl.f = NULL;
    if (ok && dl.got == dl.size && !rename(dl.tmp, dl.path)) {
        unsigned char s[5];
        logmsg("saved %s (%ld bytes)\n", dl.path, dl.got);
        toast_later("%s", dl.saved);
        put_u32(s, dl.id); /* FILE_SAVED: the device may delete its copy */
        s[4] = 1;
        send_msg(MSG_FILE_SAVED, s, sizeof s);
    } else {
        unlink(dl.tmp);
        logmsg("download %u failed (%ld of %ld bytes)\n", dl.id, dl.got, dl.size);
        toast_later("%s", dl.failed);
    }
    dl.id = 0;
}

void files_connected(int on)
{
    unsigned id, yes;
    connected = on;
    pthread_mutex_lock(&m);
    if (!on)
        finish_download(0); /* the server offers it again later */
    id = accept_pending, yes = accept_yes;
    accept_pending = 0;
    pthread_mutex_unlock(&m);
    if (on && id)
        send_accept(id, yes);
}

void files_message(int type, const unsigned char *body, size_t len)
{
    const char *json = (const char *)body; /* recv_msg ends payloads with a 0 */
    switch (type) {
    case MSG_FILE_OFFER: {
        struct offer o;
        memset(&o, 0, sizeof o);
        o.id = json_int(json, "id", 0);
        o.size = json_int(json, "size", -1);
        if (!o.id || o.size < 0 || json_str(json, "name", o.name, sizeof o.name))
            break;
        if (json_str(json, "ask", o.ask, sizeof o.ask))
            snprintf(o.ask, sizeof o.ask, "Save \"%s\" (%ld bytes) on the phone?", o.name, o.size);
        if (json_str(json, "yes", o.yes, sizeof o.yes))
            snprintf(o.yes, sizeof o.yes, "Save");
        if (json_str(json, "no", o.no, sizeof o.no))
            snprintf(o.no, sizeof o.no, "Not now");
        if (json_str(json, "saved", o.saved, sizeof o.saved))
            snprintf(o.saved, sizeof o.saved, "Saved in Downloads: %s", o.name);
        if (json_str(json, "failed", o.failed, sizeof o.failed))
            snprintf(o.failed, sizeof o.failed, "The transfer of %s failed.", o.name);
        pthread_mutex_lock(&m);
        if (n_offers < MAX_OFFERS)
            offers[n_offers++] = o;
        pthread_mutex_unlock(&m);
        logmsg("offered: %s (%ld bytes)\n", o.name, o.size);
        break;
    }
    case MSG_FILE_DATA:
        if (len >= 4) {
            pthread_mutex_lock(&m);
            if (dl.f && get_u32(body) == dl.id) {
                size_t n = len - 4;
                if (dl.got + (long)n > dl.size || fwrite(body + 4, 1, n, dl.f) != n)
                    finish_download(0);
                else
                    dl.got += n;
            }
            pthread_mutex_unlock(&m);
        }
        break;
    case MSG_FILE_END:
        if (len >= 5) {
            pthread_mutex_lock(&m);
            if (dl.f && get_u32(body) == dl.id)
                finish_download(body[4] == 0);
            pthread_mutex_unlock(&m);
        }
        break;
    case MSG_FILE_RESULT: {
        char text[400];
        if (!json_str(json, "text", text, sizeof text))
            toast_later("%s", text);
        logmsg("upload result: %s\n", strstr(json, "\"ok\": true") ? "ok" : "failed");
        break;
    }
    }
}

int files_dialog_event(bps_event_t *ev)
{
    dialog_instance_t d = dialog_event_get_dialog_instance(ev);
    if (toast && d == toast) {
        dialog_destroy(toast);
        toast = 0;
        return 1;
    }
    if (offer_dialog && d == offer_dialog) {
        const char *ctx = dialog_event_get_selected_context(ev);
        answer_offer(ctx && !strcmp(ctx, "save"));
        dialog_destroy(offer_dialog);
        offer_dialog = 0;
        return 1;
    }
    return 0;
}

void files_step(const char *group, int busy)
{
    if (toast_ready)
        show_toast(group);
    if (busy || offer_dialog || !n_offers)
        return;
    pthread_mutex_lock(&m);
    shown = offers[0];
    memmove(offers, offers + 1, --n_offers * sizeof offers[0]);
    pthread_mutex_unlock(&m);
    if (dialog_create_alert(&offer_dialog) != BPS_SUCCESS)
        return;
    dialog_set_alert_message_text(offer_dialog, shown.ask);
    dialog_add_button(offer_dialog, shown.no, true, "skip", true);
    dialog_add_button(offer_dialog, shown.yes, true, "save", true);
    dialog_set_group_id(offer_dialog, group);
    if (dialog_show(offer_dialog) != BPS_SUCCESS)
        logmsg("dialog: %s\n", strerror(errno));
}
