/* Hozon (保存) — Switch 2 save sync.
 *
 * This file is the platform layer (libnx/libounce), the one place where the
 * engine's UI hooks are dispatched (graphical screen or the text console), and
 * the loop that runs the sync on a worker thread so the screen keeps drawing.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "ftp.h"
#include "gfx.h"
#include "hozon.h"
#include "plat.h"
#include "ui.h"

#define MOUNT "hzsave"
#define DEFAULT_JOURNAL 0x40000ULL
#define MAX_ICONS 12

static AccountUid g_uid;
static char g_nick[0x21];
static PadState g_pad;
static int g_mounted;
static int g_text_ui; /* 1 = no GL available, use the console UI */

/* -------------------------------------------------------------- platform */

const char *plat_data_dir(void) { return "sdmc:/switch/hozon"; }


/* Title metadata for a game. The console only has control data for installed
 * software; a cart-only game answers nothing even with the cartridge inserted
 * (there is no game-card source). Every attempt is logged, so the UI log says
 * which source (if any) works on this console. */
static int ctl_lookup(uint64_t tid, NsApplicationControlData *ctl, u64 *out_sz)
{
    static const NsApplicationControlSource sources[] = {
        NsApplicationControlSource_Storage,
        NsApplicationControlSource_StorageOnly,
        NsApplicationControlSource_CacheOnly,
    };
    static const char *const names[] = {"Storage", "StorageOnly", "CacheOnly"};
    for (int i = 0; i < 3; i++) {
        u64 sz = 0;
        Result rc = nsGetApplicationControlData(sources[i], tid, ctl, sizeof *ctl, &sz);
        printf("ctl %016lX src=%-11s rc=0x%08x size=%llu\n", (unsigned long)tid, names[i], rc,
               (unsigned long long)sz);
        if (R_SUCCEEDED(rc) && sz >= sizeof(NacpStruct)) {
            *out_sz = sz;
            return 0;
        }
    }
    return -1;
}

static int title_cmp(const void *a, const void *b)
{
    return strcasecmp(((const NativeTitle *)a)->name, ((const NativeTitle *)b)->name);
}

/* names.txt, applied to the engine's title list as well as the screen. */
static struct { uint64_t tid; char name[128]; } g_names[64];
static int g_nnames;

static void names_load(void)
{
    FILE *f = fopen("sdmc:/switch/hozon/names.txt", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f) && g_nnames < 64) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        uint64_t tid = strtoull(line, NULL, 16);
        char *name = eq + 1;
        while (*name == ' ' || *name == '\t') name++;
        size_t len = strlen(name);
        while (len && (name[len - 1] == '\n' || name[len - 1] == '\r' || name[len - 1] == ' '))
            name[--len] = 0;
        if (!len) continue;
        g_names[g_nnames].tid = tid;
        snprintf(g_names[g_nnames].name, sizeof g_names[0].name, "%s", name);
        g_nnames++;
    }
    fclose(f);
}

static void apply_name_override(uint64_t tid, char *name, size_t sz)
{
    for (int i = 0; i < g_nnames; i++)
        if (g_names[i].tid == tid) {
            snprintf(name, sz, "%s", g_names[i].name);
            return;
        }
}

int plat_native_list(NativeTitle **out, size_t *n)
{
    *out = NULL;
    *n = 0;
    FsSaveDataInfoReader rd;
    if (R_FAILED(fsOpenSaveDataInfoReader(&rd, FsSaveDataSpaceId_User))) return -1;
    NsApplicationControlData *ctl = malloc(sizeof *ctl);
    FsSaveDataInfo info;
    s64 got = 0;
    while (R_SUCCEEDED(fsSaveDataInfoReaderRead(&rd, &info, 1, &got)) && got == 1) {
        if (info.save_data_type != FsSaveDataType_Account) continue;
        if (memcmp(&info.uid, &g_uid, sizeof g_uid)) continue;
        *out = realloc(*out, (*n + 1) * sizeof **out);
        NativeTitle *t = &(*out)[(*n)++];
        t->tid = info.application_id;
        snprintf(t->name, sizeof t->name, "Unknown title");
        t->journal = DEFAULT_JOURNAL;
        u64 sz = 0;
        apply_name_override(t->tid, t->name, sizeof t->name);
        int have_ctl = 0;
        if (ctl && ctl_lookup(t->tid, ctl, &sz) == 0) have_ctl = 1;
        if (have_ctl) {
            NacpLanguageEntry *le = NULL;
            if (R_SUCCEEDED(nacpGetLanguageEntry(&ctl->nacp, &le)) && le && le->name[0])
                snprintf(t->name, sizeof t->name, "%s", le->name);
            apply_name_override(t->tid, t->name, sizeof t->name);
            u64 j = ctl->nacp.user_account_save_data_journal_size;
            if (j > 0x20000) t->journal = j - 0x10000 > 0x400000 ? 0x400000 : j - 0x10000;
            else if (j) t->journal = j / 2;
        }
    }
    fsSaveDataInfoReaderClose(&rd);
    free(ctl);
    if (*n) qsort(*out, *n, sizeof **out, title_cmp);
    return 0;
}

int plat_native_mount(uint64_t tid, char *root, size_t rootsz)
{
    if (g_mounted) plat_native_unmount();
    FsFileSystem fs;
    if (R_FAILED(fsOpen_SaveData(&fs, tid, g_uid))) return -1;
    if (fsdevMountDevice(MOUNT, fs) == -1) return -1; /* fsdev closes fs on failure */
    g_mounted = 1;
    snprintf(root, rootsz, MOUNT ":");
    return 0;
}

int plat_native_commit(void) { return R_SUCCEEDED(fsdevCommitDevice(MOUNT)) ? 0 : -1; }

void plat_native_unmount(void)
{
    if (g_mounted) fsdevUnmountDevice(MOUNT);
    g_mounted = 0;
}

/* ---------------------------------------------------------------- account */

static int pick_user(int force_dialog)
{
    AccountUid uids[ACC_USER_LIST_SIZE];
    s32 total = 0;
    if (R_FAILED(accountListAllUsers(uids, ACC_USER_LIST_SIZE, &total)) || total < 1) return -1;
    if (total == 1 && !force_dialog)
        g_uid = uids[0];
    else if (force_dialog || R_FAILED(accountGetPreselectedUser(&g_uid))) {
        PselUserSelectionSettings s = {0};
        if (R_FAILED(pselShowUserSelector(&g_uid, &s))) return -1;
    }
    AccountProfile prof;
    AccountProfileBase base;
    strcpy(g_nick, "?");
    Result rc = accountGetProfile(&prof, g_uid);
    printf("accountGetProfile rc=0x%08x\n", rc);
    if (R_SUCCEEDED(rc)) {
        Result rc2 = accountProfileGet(&prof, NULL, &base);
        printf("accountProfileGet rc=0x%08x nick='%s'\n", rc2, R_SUCCEEDED(rc2) ? base.nickname : "");
        if (R_SUCCEEDED(rc2)) snprintf(g_nick, sizeof g_nick, "%s", base.nickname);
        accountProfileClose(&prof);
    }
    printf("user nick '%s'\n", g_nick);
    fflush(stdout);
    return 0;
}

/* -------------------------------------------------------- text fallback UI */

#define CLR "\x1b[2K\r"
#define DIM "\x1b[90m"
#define YEL "\x1b[33m"
#define CYN "\x1b[36m"
#define GRN "\x1b[32m"
#define RED "\x1b[31m"
#define RST "\x1b[0m"

static u64 wait_buttons(u64 mask)
{
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        u64 k = padGetButtonsDown(&g_pad) & mask;
        if (k) return k;
        consoleUpdate(NULL);
    }
    return 0;
}

static void text_log(const char *line)
{
    const char *col = strstr(line, "!") == line + 2 || line[0] == '!' ? RED
                      : !strncmp(line, "==", 2)                      ? CYN
                      : !strncmp(line, "  ->", 4) || !strncmp(line, "  <-", 4) ? GRN
                                                                             : "";
    printf(CLR "%s%s" RST "\n", col, line);
    consoleUpdate(NULL);
}

static void text_progress(const char *line)
{
    printf(CLR DIM "%.78s" RST, line);
    consoleUpdate(NULL);
}

static int text_conflict(const char *what, const char *ld, const char *rd, int *for_all)
{
    *for_all = 0;
    printf(CLR "\n" YEL "Changed on BOTH sides since the last sync:" RST "\n  %s\n", what);
    printf("  Switch: %s\n  PC:     %s\n", ld, rd);
    printf(DIM "  A keep Switch   Y keep PC   B skip\n"
               "  ZL Switch for all   ZR PC for all   X newer for all" RST "\n");
    consoleUpdate(NULL);
    u64 k = wait_buttons(HidNpadButton_A | HidNpadButton_Y | HidNpadButton_B | HidNpadButton_ZL |
                         HidNpadButton_ZR | HidNpadButton_X);
    if (k & HidNpadButton_A) return CHOICE_LOCAL;
    if (k & HidNpadButton_Y) return CHOICE_REMOTE;
    *for_all = !(k & HidNpadButton_B) && k;
    if (k & HidNpadButton_ZL) return CHOICE_LOCAL;
    if (k & HidNpadButton_ZR) return CHOICE_REMOTE;
    if (k & HidNpadButton_X) return CHOICE_NEWER;
    *for_all = 0;
    return CHOICE_SKIP;
}


/* -------------------------------------------------------- toggles (settings) */

/* sdmc:/switch/hozon/toggles.txt turns single saves or folders off without
 * editing hozon.ini:
 *   native:0400486024DEC000=0
 *   folder:retroarch-saves=1
 * Anything missing counts as on. */
#define TOGGLES_FILE "sdmc:/switch/hozon/toggles.txt"

static struct { char key[64]; int on; } g_toggles[64];
static int g_ntoggles;

static int toggle_get(const char *key)
{
    for (int i = 0; i < g_ntoggles; i++)
        if (!strcmp(g_toggles[i].key, key)) return g_toggles[i].on;
    return 1;
}

static void toggles_save(void)
{
    FILE *f = fopen(TOGGLES_FILE, "w");
    if (!f) return;
    fprintf(f, "# 1 = sync, 0 = skip\n");
    for (int i = 0; i < g_ntoggles; i++)
        fprintf(f, "%s=%d\n", g_toggles[i].key, g_toggles[i].on);
    fclose(f);
}

static void toggles_load(void)
{
    FILE *f = fopen(TOGGLES_FILE, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f) && g_ntoggles < 64) {
        if (line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *nl = strchr(eq + 1, '\n');
        if (nl) *nl = 0;
        snprintf(g_toggles[g_ntoggles].key, sizeof g_toggles[0].key, "%s", line);
        g_toggles[g_ntoggles].on = atoi(eq + 1) != 0;
        g_ntoggles++;
    }
    fclose(f);
}

static void toggle_set(const char *key, int on)
{
    for (int i = 0; i < g_ntoggles; i++)
        if (!strcmp(g_toggles[i].key, key)) {
            g_toggles[i].on = on;
            toggles_save();
            return;
        }
    if (g_ntoggles < 64) {
        snprintf(g_toggles[g_ntoggles].key, sizeof g_toggles[0].key, "%s", key);
        g_toggles[g_ntoggles].on = on;
        g_ntoggles++;
        toggles_save();
    }
}

int ui_title_enabled(uint64_t tid)
{
    char key[40];
    snprintf(key, sizeof key, "native:%016llX", (unsigned long long)tid);
    return toggle_get(key);
}

void ui_toggle_changed(const char *key, int on)
{
    toggle_set(key, on);
    printf("toggle %s=%d\n", key, on);
    fflush(stdout);
}

/* -------------------------------------------------- last-run status file */

/* sdmc:/switch/hozon/status.txt keeps the outcome of the last sync, so the
 * list shows "in sync" right after a launch instead of "not synced". */
#define STATUS_FILE "sdmc:/switch/hozon/status.txt"

static struct { uint64_t tid; int status; } g_tstat[64];
static int g_ntstat;
static int g_last_insync, g_last_sent, g_last_got;
static char g_last_hhmm[8];

static void status_load(void)
{
    FILE *f = fopen(STATUS_FILE, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "last ", 5)) {
            int insync = 0, sent = 0, got = 0;
            if (sscanf(line + 5, "%d %d %d %7s", &insync, &sent, &got, g_last_hhmm) == 4) {
                g_last_insync = insync;
                g_last_sent = sent;
                g_last_got = got;
            }
            continue;
        }
        unsigned long long tid = 0;
        int st = 0;
        if (sscanf(line, "%llx %d", &tid, &st) == 2 && g_ntstat < 64) {
            g_tstat[g_ntstat].tid = (uint64_t)tid;
            g_tstat[g_ntstat].status = st;
            g_ntstat++;
        }
    }
    fclose(f);
}

static void status_save(void)
{
    FILE *f = fopen(STATUS_FILE, "w");
    if (!f) return;
    for (int i = 0; i < g_ntstat; i++)
        fprintf(f, "%016llX %d\n", (unsigned long long)g_tstat[i].tid, g_tstat[i].status);
    if (g_last_hhmm[0])
        fprintf(f, "last %d %d %d %s\n", g_last_insync, g_last_sent, g_last_got, g_last_hhmm);
    fclose(f);
}

static int engine_to_ui_status(int st)
{
    switch (st) {
    case TITLE_IN_SYNC: return UI_ST_SYNC;
    case TITLE_SENT: return UI_ST_SYNC;
    case TITLE_RECEIVED: return UI_ST_SYNC;
    case TITLE_CONFLICT: return UI_ST_CONFLICT;
    case TITLE_SKIPPED: return UI_ST_CHANGED;
    case TITLE_FAILED: return UI_ST_ERROR;
    default: return UI_ST_UNKNOWN;
    }
}

static int status_lookup(uint64_t tid)
{
    for (int i = 0; i < g_ntstat; i++)
        if (g_tstat[i].tid == tid) return g_tstat[i].status;
    return -1;
}

/* ---------------------------------------------------------- engine hooks */

void ui_log(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (g_text_ui) text_log(line);
    else ui_ev_log(line);
}

void ui_progress(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (g_text_ui) text_progress(line);
    else ui_ev_progress(line);
}

int ui_conflict(const char *what, const char *ld, const char *rd, int *for_all)
{
    return g_text_ui ? text_conflict(what, ld, rd, for_all)
                     : ui_ev_conflict(what, ld, rd, for_all);
}

void ui_title_status(uint64_t tid, int status)
{
    printf("status %016llX -> %d\n", (unsigned long long)tid, status);
    fflush(stdout);
    for (int i = 0; i < g_ntstat; i++)
        if (g_tstat[i].tid == tid) {
            g_tstat[i].status = status;
            if (!g_text_ui) ui_set_title_status(tid, status);
            return;
        }
    if (g_ntstat < 64) {
        g_tstat[g_ntstat].tid = tid;
        g_tstat[g_ntstat].status = status;
        g_ntstat++;
    }
    if (!g_text_ui) ui_set_title_status(tid, status);
}

/* -------------------------------------------------------------- engine */

static Config g_cfg;
static Stats g_st;
static volatile int g_running;
static int g_cfg_ok;

static void *sync_thread(void *arg)
{
    (void)arg;
    Config run = g_cfg;
    int kept = 0;
    for (int i = 0; i < run.nfolders; i++) {
        char key[80];
        snprintf(key, sizeof key, "folder:%s", run.folders[i].name);
        if (!toggle_get(key)) {
            ui_log("  -  %s  off in settings", run.folders[i].name);
            continue;
        }
        run.folders[kept++] = run.folders[i];
    }
    run.nfolders = kept;
    hozon_sync(&run, &g_st);
    g_last_insync = g_st.in_sync;
    g_last_sent = g_st.pushed;
    g_last_got = g_st.pulled;
    {
        time_t now = time(NULL);
        struct tm *tmv = localtime(&now);
        if (tmv) strftime(g_last_hhmm, sizeof g_last_hhmm, "%H:%M", tmv);
    }
    status_save();
    ui_sync_end(g_st.in_sync, g_st.pushed, g_st.pulled, g_st.conflicts_skipped, g_st.warnings,
                g_st.errors);
    g_running = 0;
    return NULL;
}

static void start_sync(int dry_run)
{
    static pthread_t th;
    printf("start_sync dry=%d running=%d cfg_ok=%d\n", dry_run, g_running, g_cfg_ok);
    fflush(stdout);
    if (g_running || !g_cfg_ok) return;
    g_cfg.dry_run = dry_run;
    g_running = 1;
    ui_sync_begin();
    appletBeginBlockingHomeButton(0);
    if (pthread_create(&th, NULL, sync_thread, NULL) != 0) {
        g_running = 0;
        appletEndBlockingHomeButton();
    }
}

/* ---------------------------------------------------------------- titles */


/* Titles whose cart is not inserted have no control data, so their names can
 * come from an optional override file:
 *   sdmc:/switch/hozon/names.txt
 *   0400486024DEC000 = Ocarina of Time
 */
static void load_name_overrides(UiTitle *titles, size_t n)
{
    FILE *f = fopen("sdmc:/switch/hozon/names.txt", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#' || line[0] == '\n') continue;
        *eq = 0;
        uint64_t tid = strtoull(line, NULL, 16);
        char *name = eq + 1;
        while (*name == ' ' || *name == '\t') name++;
        size_t len = strlen(name);
        while (len && (name[len - 1] == '\n' || name[len - 1] == '\r' || name[len - 1] == ' '))
            name[--len] = 0;
        if (!len) continue;
        for (size_t i = 0; i < n; i++)
            if (titles[i].tid == tid) snprintf(titles[i].name, sizeof titles[i].name, "%s", name);
    }
    fclose(f);
}

static UiTitle g_ui_titles[64];
static int g_nui_titles;

/* The settings screen lists folders first, then every save on the console. */
static void build_toggles(void)
{
    UiToggle t[UI_MAX_TOGGLES];
    int n = 0;
    for (int i = 0; i < g_cfg.nfolders && n < UI_MAX_TOGGLES; i++) {
        snprintf(t[n].key, sizeof t[n].key, "folder:%s", g_cfg.folders[i].name);
        snprintf(t[n].label, sizeof t[n].label, "%s (folder)", g_cfg.folders[i].name);
        t[n].on = toggle_get(t[n].key);
        n++;
    }
    for (int i = 0; i < g_nui_titles && n < UI_MAX_TOGGLES; i++) {
        snprintf(t[n].key, sizeof t[n].key, "native:%016llX", (unsigned long long)g_ui_titles[i].tid);
        snprintf(t[n].label, sizeof t[n].label, "%s", g_ui_titles[i].name);
        t[n].on = toggle_get(t[n].key);
        n++;
    }
    printf("toggles: %d (folders %d, titles %d)\n", n, g_cfg.nfolders, g_nui_titles);
    fflush(stdout);
    ui_set_toggles(t, n);
}

static void build_titles(void)
{
    NativeTitle *titles = NULL;
    size_t n = 0;
    if (plat_native_list(&titles, &n) != 0) return;

    UiTitle *ui = calloc(n ? n : 1, sizeof *ui);
    int decoded = 0;
    NsApplicationControlData *ctl = malloc(sizeof *ctl);
    for (size_t i = 0; i < n; i++) {
        UiTitle *u = &ui[i];
        u->tid = titles[i].tid;
        snprintf(u->name, sizeof u->name, "%s", titles[i].name);
        snprintf(u->tid_str, sizeof u->tid_str, "%016lX", titles[i].tid);
        u->status = UI_ST_UNKNOWN;
        {
            int st = status_lookup(u->tid);
            if (st >= 0) u->status = engine_to_ui_status(st);
        }
        u->icon = 0;
        if (ctl && decoded < MAX_ICONS) {
            u64 sz = 0;
            int ok = ctl_lookup(u->tid, ctl, &sz) == 0;
            if (ok && sz > sizeof(NacpStruct)) {
                int iw = 0, ih = 0;
                size_t icon_len = (size_t)(sz - sizeof(NacpStruct));
                if (icon_len > sizeof ctl->icon) icon_len = sizeof ctl->icon;
                u->icon = gfx_texture_jpeg(ctl->icon, icon_len, &iw, &ih);
                if (u->icon) decoded++;
            }
        }
    }
    free(ctl);
    free(titles);
    load_name_overrides(ui, n);
    {
        int copy = (int)n;
        if (copy > (int)(sizeof g_ui_titles / sizeof g_ui_titles[0]))
            copy = (int)(sizeof g_ui_titles / sizeof g_ui_titles[0]);
        memcpy(g_ui_titles, ui, (size_t)copy * sizeof *ui);
        g_nui_titles = copy;
    }
    ui_set_titles(ui, (int)n);
    build_toggles();
    free(ui);
}

/* ---------------------------------------------------------------- text UI */

static int run_text_ui(void)
{
    consoleInit(NULL);
    consoleClear();
    printf(CYN "Hozon " HOZON_VERSION RST "  -  save sync\n");
    printf(DIM "user %s   server %s" RST "\n\n", g_nick, g_cfg.server);

    while (appletMainLoop()) {
        padUpdate(&g_pad);
        u64 k = padGetButtonsDown(&g_pad);
        if (k & HidNpadButton_Plus) break;
        if (k & HidNpadButton_A) {
            consoleClear();
            g_cfg.dry_run = 0;
            appletBeginBlockingHomeButton(0);
            hozon_sync(&g_cfg, &g_st);
            appletEndBlockingHomeButton();
            printf("\n" DIM "A again to sync   + quit" RST "\n");
            consoleUpdate(NULL);
        }
    }
    consoleExit(NULL);
    return 0;
}

/* ------------------------------------------------------------------ main */

int main(void)
{
    freopen("sdmc:/hozon-ui.log", "w", stdout);
    setvbuf(stdout, NULL, _IOLBF, 0);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    socketInitializeDefault();
    accountInitialize(AccountServiceType_Application);
    nsInitialize();

    if (pick_user(0) != 0) {
        consoleInit(NULL);
        printf("No user account selected.\n");
        consoleUpdate(NULL);
        wait_buttons(HidNpadButton_Plus);
        consoleExit(NULL);
        goto out;
    }

    g_cfg_ok = hozon_load_config(&g_cfg) == 0;

    status_load();
    names_load();
    toggles_load();

    if (gfx_init() != 0) {
        g_text_ui = 1;
        if (!g_cfg_ok) {
            consoleInit(NULL);
            printf("\nNo hozon.ini in sdmc:/switch/hozon/.\n");
            printf("Run hozon-server --setup on the PC and copy hozon.ini there.\n");
            consoleUpdate(NULL);
            wait_buttons(HidNpadButton_Plus);
            consoleExit(NULL);
            goto out;
        }
        run_text_ui();
        goto out;
    }

    ui_init(g_nick, g_cfg_ok ? g_cfg.server : "");
    ui_set_ftp(5000, g_cfg.token);
    if (g_last_hhmm[0]) ui_set_last(g_last_insync, g_last_sent, g_last_got, g_last_hhmm);
    if (g_cfg_ok) {
        build_titles();
    } else {
        ui_show_help("No hozon.ini", "Copy hozon.ini to sdmc:/switch/hozon/hozon.ini",
                     "Run hozon-server --setup on the PC to make one.");
    }

    while (appletMainLoop()) {
        if (!g_running) appletEndBlockingHomeButton();
        padUpdate(&g_pad);
        int act = ui_frame(padGetButtonsDown(&g_pad));
        if (act != UI_ACT_NONE) {
            printf("action %d\n", act);
            fflush(stdout);
        }
        if (act == UI_ACT_QUIT)
            break;
        else if (act == UI_ACT_SYNC)
            start_sync(0);
        else if (act == UI_ACT_PREVIEW)
            start_sync(1);
        else if (act == UI_ACT_USER) {
            pick_user(1);
            ui_set_user(g_nick);
        }
    }
    ftp_stop();
    gfx_shutdown();

out:
    plat_native_unmount();
    nsExit();
    accountExit();
    socketExit();
    return 0;
}
