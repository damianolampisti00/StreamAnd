/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The StreamAnd authors
 *
 * Files between this phone and the Android device (docs/protocol.md, Files).
 * The network thread hands over the messages; dialogs and the file picker
 * card stay on the main thread.
 */
#ifndef STREAMAND_FILES_H
#define STREAMAND_FILES_H

#include <stddef.h>
#include <bps/bps.h>

#define CAP_FILES 32 /* CAPS: this client takes FILE_OFFER */

/* network thread */
void files_connected(int on);  /* a connection is up (1) or gone (0) */
void files_message(int type, const unsigned char *body, size_t len);

/* main thread */
void files_pick(void);  /* "Send a file": the system file picker */
int files_navigator_event(bps_event_t *ev); /* 1: it was the picker's */
int files_dialog_event(bps_event_t *ev);    /* 1: it was one of ours */
/* shows what the network thread queued; busy: another dialog is open */
void files_step(const char *group, int busy);

#endif
