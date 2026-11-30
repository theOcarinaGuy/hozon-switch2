/* ui — the Hozon screen: title list, syncing overlay, conflict dialog, result. */
#pragma once

#include <stdint.h>

#include "gfx.h"

enum { UI_ACT_NONE, UI_ACT_SYNC, UI_ACT_PREVIEW, UI_ACT_USER, UI_ACT_QUIT };

enum { UI_ST_UNKNOWN = 0, UI_ST_SYNC = 1, UI_ST_CHANGED = 2, UI_ST_CONFLICT = 3, UI_ST_ERROR = 4, UI_ST_OFF = 5 };

typedef struct {
    uint64_t tid;
    char name[128];
    char tid_str[20];
    int status;
    GfxTex icon;
} UiTitle;

/* Engine events, called from the sync thread (ui_log/ui_progress/ui_conflict
 * in main.c decide between these and the text console). */
void ui_ev_log(const char *line);
void ui_ev_progress(const char *line);
int ui_ev_conflict(const char *what, const char *local_desc, const char *remote_desc, int *for_all);

void ui_init(const char *user, const char *server);
void ui_set_user(const char *user);
void ui_set_last(int in_sync, int sent, int got, const char *hhmm);
void ui_set_titles(const UiTitle *titles, int n);
void ui_set_title_status(uint64_t tid, int status);
void ui_sync_begin(void);
void ui_sync_end(int in_sync, int sent, int got, int skipped, int warnings, int errors);
void ui_show_help(const char *title, const char *line1, const char *line2);

#define UI_MAX_TOGGLES 64
typedef struct {
    char key[64];
    char label[96];
    int on;
} UiToggle;
void ui_set_toggles(const UiToggle *toggles, int n);
/* Credentials for the built-in FTP server (row 0 of the settings screen). */
void ui_set_ftp(uint16_t port, const char *password);
/* Implemented in main.c: persists the change to toggles.txt. */
void ui_toggle_changed(const char *key, int on);

/* Render one frame and process input. Returns a UI_ACT_* when the list is
 * idle and the user pressed an action key. */
int ui_frame(uint64_t buttons_down);
