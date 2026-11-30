/* Linux stand-in for the Switch: console saves are directories
 * $HOZON_NAND/<16-hex-TID>/, the data dir is $HOZON_DATA, and conflicts are
 * answered by $HOZON_CONFLICT (skip|local|remote|newer). Used by tests/. */
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "../core/hozon.h"
#include "../core/plat.h"

static const char *env(const char *k, const char *d) {
    const char *v = getenv(k);
    return v && *v ? v : d;
}

const char *plat_data_dir(void) { return env("HOZON_DATA", "./hozon-data"); }

int plat_native_list(NativeTitle **out, size_t *n) {
    *out = NULL;
    *n = 0;
    DIR *d = opendir(env("HOZON_NAND", "./nand"));
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strlen(de->d_name) != 16) continue;
        char *end;
        unsigned long long tid = strtoull(de->d_name, &end, 16);
        if (*end) continue;
        *out = realloc(*out, (*n + 1) * sizeof **out);
        NativeTitle *t = &(*out)[(*n)++];
        t->tid = tid;
        snprintf(t->name, sizeof t->name, "Game %s", de->d_name);
        t->journal = strtoull(env("HOZON_JOURNAL", "65536"), NULL, 10);
    }
    closedir(d);
    return 0;
}

static int g_mounted;
int plat_native_mount(uint64_t tid, char *root, size_t rootsz) {
    if (g_mounted) {
        fprintf(stderr, "BUG: double mount\n");
        abort();
    }
    snprintf(root, rootsz, "%s/%016llX", env("HOZON_NAND", "./nand"), (unsigned long long)tid);
    g_mounted = 1;
    return 0;
}
int plat_native_commit(void) {
    if (!g_mounted) {
        fprintf(stderr, "BUG: commit while unmounted\n");
        abort();
    }
    return 0;
}
void plat_native_unmount(void) { g_mounted = 0; }

void ui_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}
void ui_progress(const char *fmt, ...) { (void)fmt; }

int ui_conflict(const char *what, const char *ld, const char *rd, int *for_all) {
    const char *c = env("HOZON_CONFLICT", "skip");
    printf("  CONFLICT %s | switch: %s | pc: %s -> %s\n", what, ld, rd, c);
    *for_all = 0;
    if (!strcmp(c, "local")) return CHOICE_LOCAL;
    if (!strcmp(c, "remote")) return CHOICE_REMOTE;
    if (!strcmp(c, "newer")) return CHOICE_NEWER;
    return CHOICE_SKIP;
}

int main(int argc, char **argv) {
    Config cfg;
    if (hozon_load_config(&cfg) != 0) return 2;
    cfg.dry_run = argc > 1 && !strcmp(argv[1], "--dry-run");
    Stats st;
    return hozon_sync(&cfg, &st) < 0 ? 2 : (st.errors ? 1 : 0);
}

void ui_title_status(uint64_t tid, int status)
{
    (void)tid;
    (void)status;
}

int ui_title_enabled(uint64_t tid)
{
    /* HOZON_TITLE_OFF=<16-hex TID> switches one title off, like the settings
     * screen does on the console. */
    const char *off = getenv("HOZON_TITLE_OFF");
    if (!off || !*off) return 1;
    char buf[17];
    snprintf(buf, sizeof buf, "%016llX", (unsigned long long)tid);
    return strcasecmp(off, buf) != 0;
}
