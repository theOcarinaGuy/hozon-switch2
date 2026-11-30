/* ui — the Hozon screen. See ui.h. */
#include "ui.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <time.h>

#include "ftp.h"
#include "plat.h"

#define MAX_TITLES 64
#define ROWS_VISIBLE 6

#define COL_BG 0x0f1115ffu
#define COL_CARD 0x171a21ffu
#define COL_LINE 0x252a34ffu
#define COL_TEXT 0xe8eaf0ffu
#define COL_DIM 0x8b93a7ffu
#define COL_ACC 0x4ea1ffu
#define COL_GREEN 0x46c46effu
#define COL_AMBER 0xe2a33cffu
#define COL_RED 0xe2564affu

typedef enum { ST_IDLE, ST_SYNC, ST_CONFLICT, ST_RESULT, ST_HELP, ST_SETTINGS } Screen;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static Screen g_screen = ST_IDLE;
static UiTitle g_titles[MAX_TITLES];
static int g_ntitles, g_scroll;
static char g_user[33] = "?";
static char g_server[64] = "";

static char g_line[256];
static int g_sent, g_got;

static int g_res_insync, g_res_sent, g_res_got, g_res_skip, g_res_warn, g_res_err;
static int g_res_pending;
static uint64_t g_res_ready_ns;
static int g_last_insync, g_last_sent, g_last_got;
static char g_last_time[16];
static int g_have_last;

static int g_conflict_live;
static char g_conf_what[224], g_conf_l[192], g_conf_r[192];
static int g_choice, g_for_all;

static char g_help_title[128], g_help_l1[224], g_help_l2[224];
static UiToggle g_toggles[UI_MAX_TOGGLES];
static int g_ntoggles, g_sel, g_set_scroll;
static uint16_t g_ftp_port = 5000;
static char g_ftp_pass[128];
static char g_toast[96];
static uint64_t g_toast_until_ns;
static int g_toast_arm;


static float g_scale = 1.0f;

// ---------------------------------------------------------------- engine hooks

void ui_ev_log(const char *line)
{
    pthread_mutex_lock(&g_lock);
    if (!strncmp(line, "  ->", 4) || !strncmp(line, "->", 2)) g_sent++;
    else if (!strncmp(line, "  <-", 4) || !strncmp(line, "<-", 2)) g_got++;
    if (strncmp(line, "== ", 3)) snprintf(g_line, sizeof g_line, "%s", line);
    pthread_mutex_unlock(&g_lock);
}

void ui_ev_progress(const char *line)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_line, sizeof g_line, "%s", line);
    if (!strncmp(line, "  ->", 4) || !strncmp(line, "->", 2)) g_sent++;
    else if (!strncmp(line, "  <-", 4) || !strncmp(line, "<-", 2)) g_got++;
    pthread_mutex_unlock(&g_lock);
}

int ui_ev_conflict(const char *what, const char *local_desc, const char *remote_desc, int *for_all)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_conf_what, sizeof g_conf_what, "%s", what);
    snprintf(g_conf_l, sizeof g_conf_l, "%s", local_desc);
    snprintf(g_conf_r, sizeof g_conf_r, "%s", remote_desc);
    g_conflict_live = 1;
    g_choice = CHOICE_SKIP;
    g_for_all = 0;
    g_screen = ST_CONFLICT;
    pthread_cond_broadcast(&g_cond);

    while (g_conflict_live)
        pthread_cond_wait(&g_cond, &g_lock);

    int choice = g_choice;
    if (for_all) *for_all = g_for_all;
    g_screen = ST_SYNC;
    pthread_mutex_unlock(&g_lock);
    return choice;
}

// ---------------------------------------------------------------- public

void ui_init(const char *user, const char *server)
{
    g_scale = (float)gfx_height() / 720.0f;
    if (g_scale < 0.5f) g_scale = 0.5f;
    snprintf(g_user, sizeof g_user, "%s", user ? user : "?");
    snprintf(g_server, sizeof g_server, "%s", server ? server : "");
}

void ui_set_user(const char *user)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_user, sizeof g_user, "%s", user ? user : "?");
    pthread_mutex_unlock(&g_lock);
}

void ui_set_ftp(uint16_t port, const char *password)
{
    pthread_mutex_lock(&g_lock);
    g_ftp_port = port;
    snprintf(g_ftp_pass, sizeof g_ftp_pass, "%s", password ? password : "");
    pthread_mutex_unlock(&g_lock);
}

void ui_set_toggles(const UiToggle *toggles, int n)
{
    pthread_mutex_lock(&g_lock);
    if (n > UI_MAX_TOGGLES) n = UI_MAX_TOGGLES;
    memcpy(g_toggles, toggles, (size_t)n * sizeof *toggles);
    g_ntoggles = n;
    g_sel = 0;
    g_set_scroll = 0;
    pthread_mutex_unlock(&g_lock);
}

/* Is this title switched off? */
static int title_off(uint64_t tid)
{
    char key[40];
    snprintf(key, sizeof key, "native:%016llX", (unsigned long long)tid);
    for (int i = 0; i < g_ntoggles; i++)
        if (!strcmp(g_toggles[i].key, key)) return !g_toggles[i].on;
    return 0;
}

void ui_set_titles(const UiTitle *titles, int n)
{
    pthread_mutex_lock(&g_lock);
    if (n > MAX_TITLES) n = MAX_TITLES;
    memcpy(g_titles, titles, (size_t)n * sizeof *titles);
    g_ntitles = n;
    g_scroll = 0;
    pthread_mutex_unlock(&g_lock);
}

void ui_set_title_status(uint64_t tid, int status)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_ntitles; i++) {
        if (g_titles[i].tid != tid) continue;
        switch (status) {
        case TITLE_IN_SYNC: g_titles[i].status = UI_ST_SYNC; break;
        case TITLE_SENT: g_titles[i].status = UI_ST_SYNC; break;
        case TITLE_RECEIVED: g_titles[i].status = UI_ST_SYNC; break;
        case TITLE_CONFLICT: g_titles[i].status = UI_ST_CONFLICT; break;
        case TITLE_SKIPPED: g_titles[i].status = UI_ST_CHANGED; break;
        default: g_titles[i].status = UI_ST_ERROR; break;
        }
        break;
    }
    pthread_mutex_unlock(&g_lock);
}

void ui_set_last(int in_sync, int sent, int got, const char *hhmm)
{
    pthread_mutex_lock(&g_lock);
    g_last_insync = in_sync;
    g_last_sent = sent;
    g_last_got = got;
    snprintf(g_last_time, sizeof g_last_time, "%s", hhmm ? hhmm : "");
    g_have_last = hhmm && hhmm[0];
    pthread_mutex_unlock(&g_lock);
}

void ui_sync_begin(void)
{
    pthread_mutex_lock(&g_lock);
    g_screen = ST_SYNC;
    g_res_pending = 0;
    g_sent = g_got = 0;
    g_line[0] = 0;
    pthread_mutex_unlock(&g_lock);
}

void ui_sync_end(int in_sync, int sent, int got, int skipped, int warnings, int errors)
{
    pthread_mutex_lock(&g_lock);
    g_res_pending = 1;
    g_res_ready_ns = armTicksToNs(armGetSystemTick()) + 600000000ull;
    g_last_insync = in_sync;
    g_last_sent = sent;
    g_last_got = got;
    g_have_last = 1;
    {
        time_t now = time(NULL);
        struct tm *tmv = localtime(&now);
        if (tmv) strftime(g_last_time, sizeof g_last_time, "%H:%M", tmv);
    }
    g_res_insync = in_sync;
    g_res_sent = sent;
    g_res_got = got;
    g_res_skip = skipped;
    g_res_warn = warnings;
    g_res_err = errors;
    g_screen = ST_RESULT;
    pthread_mutex_unlock(&g_lock);
}

void ui_show_help(const char *title, const char *line1, const char *line2)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_help_title, sizeof g_help_title, "%s", title ? title : "");
    snprintf(g_help_l1, sizeof g_help_l1, "%s", line1 ? line1 : "");
    snprintf(g_help_l2, sizeof g_help_l2, "%s", line2 ? line2 : "");
    g_screen = ST_HELP;
    pthread_mutex_unlock(&g_lock);
}

// ---------------------------------------------------------------- drawing

static void chip(float x, float y, const char *label, uint32_t col)
{
    float w = gfx_text_width(F_REG18, label) + 24 * g_scale;
    float h = 26 * g_scale;
    gfx_rect(x, y, w, h, (col & 0xffffff00u) | 0x22u);
    gfx_border(x, y, w, h, 1 * g_scale, col);
    gfx_text(F_REG18, x + 12 * g_scale, y + 3 * g_scale, label, col);
}

static void status_chip(float x, float y, int status)
{
    switch (status) {
    case UI_ST_SYNC: chip(x, y, "in sync", COL_GREEN); break;
    case UI_ST_CHANGED: chip(x, y, "changed", COL_AMBER); break;
    case UI_ST_CONFLICT: chip(x, y, "conflict", COL_RED); break;
    case UI_ST_ERROR: chip(x, y, "error", COL_RED); break;
    case UI_ST_OFF: chip(x, y, "off", COL_DIM); break;
    default: chip(x, y, "not synced", COL_DIM); break;
    }
}

static void draw_header(float W)
{
    float pad = 40 * g_scale;
    gfx_rect(0, 0, W, 96 * g_scale, COL_CARD);
    gfx_rect(0, 94 * g_scale, W, 2 * g_scale, COL_ACC);
    if (gfx_logo()) gfx_image(gfx_logo(), pad, 22 * g_scale, 52 * g_scale, 52 * g_scale, 0xffffffffu);
    gfx_text(F_BOLD40, pad + 70 * g_scale, 16 * g_scale, "hozon", COL_TEXT);
    gfx_text(F_REG18, pad + 72 * g_scale, 60 * g_scale, "switch 2 save sync", COL_DIM);

    float right = W - pad;
    float uw = gfx_text_width(F_BOLD24, g_user);
    gfx_text(F_BOLD24, right - uw, 26 * g_scale, g_user, COL_TEXT);
    int ok = g_server[0] != 0;
    char addr[80];
    snprintf(addr, sizeof addr, "%s", g_server);
    float aw = gfx_text_width(F_REG18, addr);
    gfx_text(F_REG18, right - aw, 58 * g_scale, addr, COL_DIM);
    gfx_rect(right - aw - 18 * g_scale, 64 * g_scale, 10 * g_scale, 10 * g_scale,
             ok ? COL_GREEN : COL_RED);
}

static void draw_list(float W, float H)
{
    float pad = 40 * g_scale;
    float y = 130 * g_scale;
    float row_h = 84 * g_scale;
    int first = g_scroll;
    int shown = 0;
    for (int i = first; i < g_ntitles && shown < ROWS_VISIBLE; i++, shown++) {
        UiTitle *t = &g_titles[i];
        gfx_rect(pad, y, W - 2 * pad, row_h - 8 * g_scale, COL_CARD);
        gfx_rect(pad, y, 4 * g_scale, row_h - 8 * g_scale, COL_ACC);
        if (t->icon) gfx_image(t->icon, pad + 20 * g_scale, y + 10 * g_scale, 56 * g_scale, 56 * g_scale, 0xffffffffu);
        else gfx_rect(pad + 20 * g_scale, y + 10 * g_scale, 56 * g_scale, 56 * g_scale, COL_LINE);
        gfx_text(F_REG24, pad + 96 * g_scale, y + 12 * g_scale, t->name, COL_TEXT);
        gfx_text(F_REG18, pad + 96 * g_scale, y + 46 * g_scale, t->tid_str, COL_DIM);
        status_chip(W - pad - 170 * g_scale, y + 24 * g_scale,
                    title_off(t->tid) ? UI_ST_OFF : t->status);
        y += row_h;
    }
    if (g_ntitles == 0) {
        gfx_text(F_REG24, pad, 200 * g_scale, "No saves found on this console.", COL_DIM);
    }
}

static void draw_footer(float W, float H)
{
    float pad = 40 * g_scale;
    gfx_rect(0, H - 72 * g_scale, W, 72 * g_scale, COL_CARD);
        char hints[160];
    if (g_ntitles > ROWS_VISIBLE)
        snprintf(hints, sizeof hints, "A Sync   X Preview   Y User   L/R Scroll   - Shot   + Quit");
    else
        snprintf(hints, sizeof hints, "A Sync   X Preview   Y User   - Shot   + Quit");
    gfx_text(F_BOLD24, pad, H - 52 * g_scale, hints, COL_TEXT);
    char line[160];
    if (g_have_last)
        snprintf(line, sizeof line, "last sync %s  ·  %d in sync, %d sent, %d received", g_last_time,
                 g_last_insync, g_last_sent, g_last_got);
    else
        snprintf(line, sizeof line, "%d title%s", g_ntitles, g_ntitles == 1 ? "" : "s");
    gfx_text(F_REG24, W - pad - gfx_text_width(F_REG24, line), H - 52 * g_scale, line, COL_TEXT);
}

static void draw_sync_modal(float W, float H)
{
    float cw = 620 * g_scale, ch = 220 * g_scale;
    float x = (W - cw) / 2, y = (H - ch) / 2;
    gfx_rect(x, y, cw, ch, COL_CARD);
    gfx_border(x, y, cw, ch, 2 * g_scale, COL_ACC);
    gfx_text(F_BOLD24, x + 32 * g_scale, y + 26 * g_scale, "Syncing", COL_TEXT);

    // indeterminate bar
    float bx = x + 32 * g_scale, by = y + 84 * g_scale, bw = cw - 64 * g_scale;
    gfx_rect(bx, by, bw, 16 * g_scale, COL_LINE);
    float t = (float)(clock() % 2000) / 2000.0f;
    float fw = bw * 0.3f;
    gfx_rect(bx + (bw - fw) * t, by, fw, 16 * g_scale, COL_ACC);

    char counters[128];
    snprintf(counters, sizeof counters, "%d sent   ·   %d received", g_sent, g_got);
    gfx_text(F_REG18, x + 32 * g_scale, y + 116 * g_scale, counters, COL_TEXT);
    gfx_text(F_REG18, x + 32 * g_scale, y + 150 * g_scale, g_line, COL_DIM);
    gfx_text(F_REG18, x + 32 * g_scale, y + 182 * g_scale, "HOME is blocked while saving", COL_DIM);
}

static void draw_conflict_modal(float W, float H)
{
    float cw = 900 * g_scale, ch = 380 * g_scale;
    float x = (W - cw) / 2, y = (H - ch) / 2;
    gfx_rect(x, y, cw, ch, COL_CARD);
    gfx_border(x, y, cw, ch, 2 * g_scale, COL_AMBER);
    gfx_text(F_BOLD24, x + 32 * g_scale, y + 24 * g_scale, "Changed on both sides since the last sync", COL_TEXT);
    gfx_text(F_REG18, x + 32 * g_scale, y + 60 * g_scale, g_conf_what, COL_DIM);

    float pw = (cw - 96 * g_scale) / 2;
    float py = y + 100 * g_scale;
    for (int i = 0; i < 2; i++) {
        float px = x + 32 * g_scale + (float)i * (pw + 32 * g_scale);
        gfx_rect(px, py, pw, 150 * g_scale, COL_BG);
        gfx_border(px, py, pw, 150 * g_scale, 1 * g_scale, COL_LINE);
        gfx_text(F_BOLD24, px + 18 * g_scale, py + 14 * g_scale, i ? "PC" : "Switch", COL_ACC);
        gfx_text(F_REG18, px + 18 * g_scale, py + 56 * g_scale, i ? g_conf_r : g_conf_l, COL_TEXT);
    }
    gfx_text(F_REG18, x + 32 * g_scale, y + 290 * g_scale,
             "A keep Switch   Y keep PC   B skip   ZL/ZR/X all", COL_DIM);
}

static void draw_result_modal(float W, float H)
{
    float cw = 560 * g_scale, ch = 260 * g_scale;
    float x = (W - cw) / 2, y = (H - ch) / 2;
    gfx_rect(x, y, cw, ch, COL_CARD);
    gfx_border(x, y, cw, ch, 2 * g_scale, COL_GREEN);
    gfx_text(F_BOLD24, x + 32 * g_scale, y + 24 * g_scale, "Done", COL_GREEN);
    char l1[192], l2[192];
    snprintf(l1, sizeof l1, "%d in sync   ·   %d sent   ·   %d received", g_res_insync, g_res_sent, g_res_got);
    snprintf(l2, sizeof l2, "%d skipped   ·   %d warnings   ·   %d errors", g_res_skip, g_res_warn, g_res_err);
    gfx_text(F_REG18, x + 32 * g_scale, y + 70 * g_scale, l1, COL_TEXT);
    gfx_text(F_REG18, x + 32 * g_scale, y + 100 * g_scale, l2, COL_TEXT);
    gfx_text(F_REG18, x + 32 * g_scale, y + 160 * g_scale, "B back to the list", COL_DIM);
}

static void draw_settings(float W, float H)
{
    float pad = 40 * g_scale;
    gfx_rect(0, 96 * g_scale, W, H - 96 * g_scale, COL_BG);
    gfx_text(F_BOLD24, pad, 118 * g_scale, "Sync settings", COL_TEXT);
    gfx_text(F_REG18, pad, 152 * g_scale, "These are kept in sdmc:/switch/hozon/toggles.txt",
             COL_DIM);

    float y = 196 * g_scale;
    float row_h = 52 * g_scale;
    int visible = (int)((H - 260 * g_scale) / row_h);
    if (visible < 1) visible = 1;
    int total = g_ntoggles + 1;
    for (int i = g_set_scroll; i < total && i < g_set_scroll + visible; i++) {
        int selected = i == g_sel;
        if (selected) gfx_rect(pad, y - 4 * g_scale, W - 2 * pad, row_h - 4 * g_scale, COL_CARD);
        if (i == 0) {
            int on = ftp_running();
            char st[160];
            ftp_status(st, sizeof st);
            gfx_text(F_REG24, pad + 12 * g_scale, y, "FTP server", selected ? COL_TEXT : COL_DIM);
            char sub[200];
            snprintf(sub, sizeof sub, "port %u, password is the hozon.ini token - %s", g_ftp_port, st);
            gfx_text(F_REG18, pad + 12 * g_scale, y + 24 * g_scale, sub, COL_DIM);
            const char *box = on ? "[x]" : "[ ]";
            gfx_text(F_BOLD24, W - pad - gfx_text_width(F_BOLD24, box), y, box,
                     on ? COL_GREEN : COL_DIM);
        } else {
            UiToggle *t = &g_toggles[i - 1];
            gfx_text(F_REG24, pad + 12 * g_scale, y, t->label, selected ? COL_TEXT : COL_DIM);
            const char *box = t->on ? "[x]" : "[ ]";
            gfx_text(F_BOLD24, W - pad - gfx_text_width(F_BOLD24, box), y, box,
                     t->on ? COL_GREEN : COL_DIM);
        }
        y += row_h;
    }
    gfx_text(F_REG18, pad, H - 46 * g_scale, "A toggle   D-pad move   B back", COL_DIM);
}

static void draw_help_modal(float W, float H)
{
    float cw = 760 * g_scale, ch = 280 * g_scale;
    float x = (W - cw) / 2, y = (H - ch) / 2;
    gfx_rect(x, y, cw, ch, COL_CARD);
    gfx_border(x, y, cw, ch, 2 * g_scale, COL_RED);
    gfx_text(F_BOLD24, x + 32 * g_scale, y + 24 * g_scale, g_help_title, COL_RED);
    gfx_text(F_REG18, x + 32 * g_scale, y + 80 * g_scale, g_help_l1, COL_TEXT);
    gfx_text(F_REG18, x + 32 * g_scale, y + 116 * g_scale, g_help_l2, COL_DIM);
    gfx_text(F_REG18, x + 32 * g_scale, y + 200 * g_scale, "B back to the list", COL_DIM);
}

// ---------------------------------------------------------------- frame

int ui_frame(uint64_t buttons_down)
{
    u64 down = buttons_down;
    if (g_toast_arm) {
        g_toast_arm = 0;
        g_toast_until_ns = armTicksToNs(armGetSystemTick()) + 1800000000ull;
    }
    if (down & HidNpadButton_Minus) { /* Minus: save a screenshot */
        static int shot_no;
        char path[96];
        snprintf(path, sizeof path, "sdmc:/switch/hozon/shot-%02d.png", ++shot_no);
        gfx_request_screenshot(path);
        const char *base = strrchr(path, '/');
        snprintf(g_toast, sizeof g_toast, "Screenshot saved: %s", base ? base + 1 : path);
        g_toast_arm = 1; /* shown on the next frame, never inside the capture */
        printf("screenshot %s\n", path);
        fflush(stdout);
    }
    if (down) { printf("ui: down=0x%llx screen=%d\n", (unsigned long long)down, (int)g_screen); fflush(stdout); }
    int act = UI_ACT_NONE;

    pthread_mutex_lock(&g_lock);
    if (g_conflict_live) {
        int choice = -1, all = 0;
        if (down & HidNpadButton_A) { choice = CHOICE_LOCAL; all = !!(down & HidNpadButton_ZL); }
        else if (down & HidNpadButton_Y) { choice = CHOICE_REMOTE; all = !!(down & HidNpadButton_ZR); }
        else if (down & HidNpadButton_B) { choice = CHOICE_SKIP; }
        else if (down & HidNpadButton_ZL) { choice = CHOICE_LOCAL; all = 1; }
        else if (down & HidNpadButton_ZR) { choice = CHOICE_REMOTE; all = 1; }
        else if (down & HidNpadButton_X) { choice = CHOICE_NEWER; all = 1; }
        if (choice >= 0) {
            g_choice = choice;
            g_for_all = all;
            g_conflict_live = 0;
            pthread_cond_broadcast(&g_cond);
        }
    } else if (g_screen == ST_RESULT || g_screen == ST_HELP) {
        if (down & HidNpadButton_B) g_screen = ST_IDLE;
    } else if (g_screen == ST_SYNC && g_res_pending &&
               armTicksToNs(armGetSystemTick()) >= g_res_ready_ns) {
        g_res_pending = 0;
        g_screen = ST_RESULT;
    } else if (g_screen == ST_SETTINGS) {
        if (down & HidNpadButton_B) {
            g_screen = ST_IDLE;
        } else if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) {
            if (g_sel + 1 < g_ntoggles + 1) g_sel++;
        } else if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) {
            if (g_sel > 0) g_sel--;
        } else if (down & HidNpadButton_A) {
            if (g_sel == 0) {
                if (ftp_running())
                    ftp_stop();
                else
                    ftp_start(g_ftp_port, g_ftp_pass);
            } else if (g_sel - 1 < g_ntoggles) {
                UiToggle *t = &g_toggles[g_sel - 1];
                t->on = !t->on;
                ui_toggle_changed(t->key, t->on);
            }
        }
        int total = g_ntoggles + 1;
        int visible = (int)(((float)gfx_height() - 260 * g_scale) / (52 * g_scale));
        if (visible < 1) visible = 1;
        if (g_sel >= total) g_sel = total - 1;
        if (g_sel < g_set_scroll) g_set_scroll = g_sel;
        if (g_sel >= g_set_scroll + visible) g_set_scroll = g_sel - visible + 1;
    } else if (g_screen == ST_IDLE) {
        if (down & HidNpadButton_A) act = UI_ACT_SYNC;
        else if (down & HidNpadButton_X) act = UI_ACT_PREVIEW;
        else if (down & HidNpadButton_Y) act = UI_ACT_USER;
        else if (down & HidNpadButton_Plus) act = UI_ACT_QUIT;
        else if (down & HidNpadButton_ZL) { g_screen = ST_SETTINGS; g_sel = 0; g_set_scroll = 0; }
        if (down & HidNpadButton_L) g_scroll = g_scroll > 0 ? g_scroll - 1 : 0;
        if (down & HidNpadButton_R) {
            int max = g_ntitles - ROWS_VISIBLE;
            if (max < 0) max = 0;
            if (g_scroll < max) g_scroll++;
        }
    }

    float W = (float)gfx_width(), H = (float)gfx_height();
    gfx_begin();
    draw_header(W);
    draw_list(W, H);
    draw_footer(W, H);
    if (g_screen == ST_SYNC) draw_sync_modal(W, H);
    if (g_screen == ST_CONFLICT) draw_conflict_modal(W, H);
    if (g_screen == ST_RESULT) draw_result_modal(W, H);
    if (g_screen == ST_HELP) draw_help_modal(W, H);
    if (g_screen == ST_SETTINGS) draw_settings(W, H);
    if (g_toast[0] && armTicksToNs(armGetSystemTick()) < g_toast_until_ns) {
        float tw = gfx_text_width(F_REG18, g_toast) + 40 * g_scale;
        float tx = (W - tw) / 2, ty = H - 130 * g_scale;
        gfx_rect(tx, ty, tw, 44 * g_scale, COL_CARD);
        gfx_border(tx, ty, tw, 44 * g_scale, 1 * g_scale, COL_GREEN);
        gfx_text(F_REG18, tx + 20 * g_scale, ty + 9 * g_scale, g_toast, COL_GREEN);
    }
    gfx_end();
    pthread_mutex_unlock(&g_lock);
    return act;
}
