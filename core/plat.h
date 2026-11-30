#pragma once
/* What the sync engine needs from the machine it runs on. The Switch build
 * implements this with libnx (switch/source/plat_switch.c); the Linux test
 * build fakes the console's save storage with plain directories
 * (linux/plat_mock.c), so the same engine can be tested end to end on a PC. */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t tid;       /* application id, e.g. 0x0100F2C0115B6000 */
    char name[128];     /* game title, for the screen */
    uint64_t journal;   /* bytes that may be written between two commits */
} NativeTitle;

/* Where hozon.ini, state.txt and backups/ live ("sdmc:/switch/hozon"). */
const char *plat_data_dir(void);

/* Saves of the selected user that exist on this console. Caller frees *out. */
int plat_native_list(NativeTitle **out, size_t *n);

/* Mount one title's save; on success *root is the path prefix to use
 * (e.g. "save:"), with no trailing slash. Only one mount at a time. */
int plat_native_mount(uint64_t tid, char *root, size_t rootsz);
int plat_native_commit(void);
void plat_native_unmount(void);

/* Output + the one question the engine ever asks. */
void ui_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ui_progress(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

enum { CHOICE_SKIP = 0, CHOICE_LOCAL = 1, CHOICE_REMOTE = 2, CHOICE_NEWER = 3 };
/* Both sides changed since the last sync. `local_desc`/`remote_desc` describe
 * each side (size, date). Returns a CHOICE_*; *for_all is set when the user
 * wants the same answer for every remaining conflict in this run. */
int ui_conflict(const char *what, const char *local_desc, const char *remote_desc, int *for_all);

/* What happened to one title during this run, so the screen can show it. */
enum {
    TITLE_IN_SYNC = 0, /* nothing to do */
    TITLE_SENT,        /* console -> PC */
    TITLE_RECEIVED,    /* PC -> console */
    TITLE_CONFLICT,    /* left for the user */
    TITLE_SKIPPED,     /* nothing was changed on purpose */
    TITLE_FAILED,      /* read/write problem */
};
void ui_title_status(uint64_t tid, int status);

/* 0 when the user turned this title off on the settings screen; the engine
 * skips it and says so. */
int ui_title_enabled(uint64_t tid);
