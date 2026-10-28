/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The app menu: a bar that slides down from the top, like the menu of a
 * Cascades app (swipe down from the top edge), drawn with GL over the
 * picture. Icons are simple shapes, labels use the phone's own font.
 */
#ifndef MENUBAR_H
#define MENUBAR_H

enum { MB_ICON_APPS, MB_ICON_ADD, MB_ICON_REMOVE, MB_ICON_SEND };
enum { MB_NOTHING = -1, MB_CLOSED = -2 }; /* menubar_touch() besides an item */

/* after GL is set up; sw, sh: the window size in pixels */
void menubar_init(int sw, int sh);
/* the items of the next opening (at most 5) */
void menubar_set_items(const char **labels, const int *icons, int n);
void menubar_open(void);
void menubar_close(void); /* slides away */
void menubar_hide(void);  /* at once */
int menubar_shown(void);  /* open, or still sliding away */
int menubar_moving(void); /* sliding: draw every frame */
void menubar_draw(void);
/* a touch (SCREEN_EVENT_MTOUCH_* type) while shown: the item picked when the
 * finger lifts over it, MB_CLOSED for a tap outside the bar, else MB_NOTHING */
int menubar_touch(int type, int x, int y);

/*
 * The list of apps: dark, full screen, one row per app (the system's popup
 * list is always light). A tap on a row picks it; the list scrolls with the
 * finger; "Cancel" in the header closes it.
 */
void applist_show(const char *title, const char *cancel, const char **items, int n, int sel);
void applist_hide(void);
int applist_shown(void);
void applist_draw(void);
/* a touch while shown: the row tapped, MB_CLOSED for Cancel, else MB_NOTHING */
int applist_touch(int type, int x, int y);

#endif
