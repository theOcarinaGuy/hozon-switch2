/* Hozon (保存) — Switch save sync. libnx platform layer + UI. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "hozon.h"
#include "plat.h"

#define MOUNT "hzsave"
#define DEFAULT_JOURNAL 0x40000ULL  /* used when the game's NACP is unavailable */

static AccountUid g_uid;
static char g_nick[0x21];
static PadState g_pad;
static int g_mounted;

/* -------------------------------------------------------------- platform */

const char *plat_data_dir(void) { return "sdmc:/switch/hozon"; }

static int title_cmp(const void *a, const void *b) {
    return strcasecmp(((const NativeTitle *)a)->name, ((const NativeTitle *)b)->name);
}

int plat_native_list(NativeTitle **out, size_t *n) {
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
        snprintf(t->name, sizeof t->name, "%016lX", info.application_id);
        t->journal = DEFAULT_JOURNAL;
        u64 sz = 0;
        if (ctl && R_SUCCEEDED(nsGetApplicationControlData(NsApplicationControlSource_Storage, t->tid, ctl,
                                                           sizeof *ctl, &sz))) {
            NacpLanguageEntry *le = NULL;
            if (R_SUCCEEDED(nacpGetLanguageEntry(&ctl->nacp, &le)) && le && le->name[0])
                snprintf(t->name, sizeof t->name, "%s", le->name);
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

int plat_native_mount(uint64_t tid, char *root, size_t rootsz) {
    if (g_mounted) plat_native_unmount();
    FsFileSystem fs;
    if (R_FAILED(fsOpen_SaveData(&fs, tid, g_uid))) return -1;
    if (fsdevMountDevice(MOUNT, fs) == -1) return -1; /* fsdev closes fs on failure */
    g_mounted = 1;
    snprintf(root, rootsz, MOUNT ":");
    return 0;
}

int plat_native_commit(void) { return R_SUCCEEDED(fsdevCommitDevice(MOUNT)) ? 0 : -1; }

void plat_native_unmount(void) {
    if (g_mounted) fsdevUnmountDevice(MOUNT);
    g_mounted = 0;
}

/* -------------------------------------------------------------------- ui */

#define CLR "\x1b[2K\r"
#define DIM "\x1b[90m"
#define YEL "\x1b[33m"
#define CYN "\x1b[36m"
#define GRN "\x1b[32m"
#define RED "\x1b[31m"
#define RST "\x1b[0m"

void ui_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    const char *col = strstr(line, "!") == line + 2 || line[0] == '!' ? RED
                      : !strncmp(line, "==", 2)                      ? CYN
                      : !strncmp(line, "  ->", 4) || !strncmp(line, "  <-", 4) ? GRN
                                                                            : "";
    printf(CLR "%s%s" RST "\n", col, line);
    consoleUpdate(NULL);
}

void ui_progress(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf(CLR DIM "%.78s" RST, line);
    consoleUpdate(NULL);
}

static u64 wait_buttons(u64 mask) {
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        u64 k = padGetButtonsDown(&g_pad) & mask;
        if (k) return k;
        consoleUpdate(NULL);
    }
    return 0;
}

int ui_conflict(const char *what, const char *ld, const char *rd, int *for_all) {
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

/* ------------------------------------------------------------------ main */

static int pick_user(int force_dialog) {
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
    if (R_SUCCEEDED(accountGetProfile(&prof, g_uid))) {
        if (R_SUCCEEDED(accountProfileGet(&prof, NULL, &base))) snprintf(g_nick, sizeof g_nick, "%s", base.nickname);
        accountProfileClose(&prof);
    }
    return 0;
}

static void header(const Config *cfg) {
    consoleClear();
    printf(CYN "Hozon " HOZON_VERSION RST "  -  save sync\n");
    printf(DIM "user %s   server %s" RST "\n", g_nick, cfg->server);
    printf(DIM "%s%d folder(s)" RST "\n\n", cfg->native_enabled ? "Switch saves + " : "", cfg->nfolders);
    printf("  A  Sync now\n  X  Preview (changes nothing)\n  Y  Change user\n  +  Quit\n\n");
    if (appletGetAppletType() != AppletType_Application && appletGetAppletType() != AppletType_SystemApplication)
        printf(DIM "  (album/applet mode - fine for saves; hold R on a game for full RAM)" RST "\n\n");
    consoleUpdate(NULL);
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    socketInitializeDefault();
    accountInitialize(AccountServiceType_Application);
    nsInitialize();

    Config cfg;
    int cfg_ok = hozon_load_config(&cfg) == 0;
    if (!cfg_ok) {
        printf("\nCopy hozon.ini to sdmc:/switch/hozon/hozon.ini\n(see README). Press + to quit.\n");
        consoleUpdate(NULL);
        wait_buttons(HidNpadButton_Plus);
        goto out;
    }
    if (pick_user(0) != 0) {
        printf("No user account selected. Press + to quit.\n");
        consoleUpdate(NULL);
        wait_buttons(HidNpadButton_Plus);
        goto out;
    }
    header(&cfg);
    while (appletMainLoop()) {
        u64 k = wait_buttons(HidNpadButton_A | HidNpadButton_X | HidNpadButton_Y | HidNpadButton_Plus);
        if (!k || (k & HidNpadButton_Plus)) break;
        if (k & HidNpadButton_Y) {
            pick_user(1);
            header(&cfg);
            continue;
        }
        consoleClear();
        cfg.dry_run = !!(k & HidNpadButton_X);
        printf(CYN "%s for %s ..." RST "\n\n", cfg.dry_run ? "Preview" : "Syncing", g_nick);
        consoleUpdate(NULL);
        appletBeginBlockingHomeButton(0); /* never suspend half-way through writing a save */
        Stats st;
        hozon_sync(&cfg, &st);
        appletEndBlockingHomeButton();
        printf("\n" DIM "B back to menu   + quit" RST "\n");
        consoleUpdate(NULL);
        k = wait_buttons(HidNpadButton_B | HidNpadButton_Plus);
        if (!k || (k & HidNpadButton_Plus)) break;
        header(&cfg);
    }
out:
    plat_native_unmount();
    nsExit();
    accountExit();
    socketExit();
    consoleExit(NULL);
    return 0;
}
