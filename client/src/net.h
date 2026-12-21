/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The StreamAnd authors
 *
 * What the app and its background service share: the log, the settings
 * file, the connection to the server (TLS at home, a WebSocket through a
 * tunnel away), AUTH v2 and pairing. Protocol: docs/protocol.md.
 */
#ifndef STREAMAND_NET_H
#define STREAMAND_NET_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
    MSG_HELLO = 1, MSG_FRAME = 2, MSG_AUDIO = 3, MSG_MODE = 4,
    MSG_INPUT = 10, MSG_ACK = 11, MSG_KEY = 15, MSG_NAV = 16, MSG_ROUTE = 17, MSG_QUIT = 18,
    MSG_CLIPBOARD = 19, MSG_CAPS = 21, MSG_REFRESH = 22, MSG_AUDIO_OPUS = 23,
    MSG_AUTH2 = 24, MSG_CHALLENGE = 25, MSG_PROOF = 26, MSG_PAIR = 27, MSG_PAIRED = 28,
    MSG_NOTIFY = 29, MSG_NOTIFY_ACK = 30, MSG_PING = 31, MSG_PONG = 32, MSG_APPS = 33,
    MSG_LIST_APPS = 34, MSG_INSTALLED = 35, MSG_ADD_APP = 36, MSG_REMOVE_APP = 37,
    MSG_FILE_BEGIN = 38, MSG_FILE_DATA = 39, MSG_FILE_END = 40,
    MSG_FILE_OFFER = 41, MSG_FILE_ACCEPT = 42, MSG_FILE_RESULT = 43, MSG_FILE_SAVED = 44,
    MSG_POWER = 45
};

#define CONF_PATH "data/streamand.conf"

/* data/streamand.conf, written by pairing */
struct conf {
    char host[128];    /* the server at home */
    int port;          /* its TLS port (3970) */
    char remote[256];  /* wss://host/path through a tunnel, or empty */
    char token[128];   /* the tunnel's bearer token */
    char keyid[64];    /* this phone's key on the server */
    char hubkey[128];  /* its secret: signs AUTH v2, never sent */
    char pin[65];      /* SHA-256 of the server's public key, hex */
    char profile[64];  /* the app profile to open (empty: the server's default) */
    int ping_remote;   /* remote keepalive seconds (0 = auto by tunnel URL) */
};

extern struct conf g_conf;
extern FILE *g_log;
extern volatile int g_quit;        /* the process is ending: waits give up */
extern volatile int g_remote_mode; /* the connection goes through the tunnel */
extern int g_fd;                   /* the connection's socket, -1 when none */
extern pthread_mutex_t g_send_lock;

double now_ms(void);
void logmsg(const char *fmt, ...);
void put_u16(unsigned char *p, uint16_t v);
void put_u32(unsigned char *p, uint32_t v);
uint16_t get_u16(const unsigned char *p);
uint32_t get_u32(const unsigned char *p);

/* 0 when the phone is paired (key and pin known); -1 when pairing is needed.
 * A missing file is written with empty values. */
int read_config(void);
int write_config(void);

/* LAN first (TLS with the pinned key, short timeout), then the tunnel;
 * AUTH v2 and ROUTE route. 0: connected (g_fd set); -1: no server; -2: the
 * server refused us (key revoked?): the caller should wait long. */
int connect_server(const char *route);
void conn_close(void);
int send_msg(int type, const unsigned char *payload, size_t n);
int recv_all(unsigned char *p, size_t n);
/* the next message into *body (grown as needed); 0 ok, 1 nothing within
 * timeout_ms (-1: wait forever), -1 connection gone */
int recv_msg(int *type, unsigned char **body, size_t *cap, size_t *len, int timeout_ms);

/* pairs with the server at host ("addr" or "addr:port") using the code
 * from `streamand pair`, and saves the settings. 0 ok; else a message for
 * the user in err. fp gets the server's fingerprint (as streamand cert). */
int pair_with(const char *host, const char *code, const char *name, char *err, size_t errlen,
              char *fp, size_t fplen);

/* a string / int field of a flat JSON object (the server's messages) */
int json_str(const char *json, const char *key, char *out, size_t outlen);
int json_int(const char *json, const char *key, int dflt);

#endif
