/* Hozon sync engine — three-way sync between this console and the server.
 *
 * Every "unit" (one game's whole save, or one emulator save file) is compared
 * three ways:  L = what is here now, R = what the server has now, B = what both
 * sides had at the end of the last successful sync (state.txt).
 *
 *   L == R              in sync
 *   R == B, L != B      only this side changed      -> push
 *   L == B, R != B      only the other side changed -> pull
 *   otherwise           both changed                -> ask
 *
 * A console save is treated as ONE unit, so a game never ends up with half its
 * files from one side and half from the other. Before anything on this side
 * is overwritten it is copied to backups/, and the server keeps its own copy
 * of whatever it overwrites, so a wrong answer to a conflict is recoverable.
 */
#include "hozon.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "http.h"
#include "plat.h"
#include "sha256.h"

#define NONE "none"
#define PATHMAX 1024
#define KEEP_NATIVE_BACKUPS 10

/* ------------------------------------------------------------------ lists */

typedef struct {
    char *path;
    uint64_t size;
    int64_t mtime;
    char sha[65];
} Ent;

typedef struct {
    Ent *v;
    size_t n, cap;
} List;

static void list_add(List *l, const char *path, uint64_t size, int64_t mtime, const char *sha) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = realloc(l->v, l->cap * sizeof *l->v);
    }
    Ent *e = &l->v[l->n++];
    e->path = strdup(path);
    e->size = size;
    e->mtime = mtime;
    snprintf(e->sha, sizeof e->sha, "%s", sha);
}

static void list_free(List *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i].path);
    free(l->v);
    memset(l, 0, sizeof *l);
}

static int ent_cmp(const void *a, const void *b) { return strcmp(((const Ent *)a)->path, ((const Ent *)b)->path); }
static void list_sort(List *l) {
    if (l->n) qsort(l->v, l->n, sizeof *l->v, ent_cmp);
}

static Ent *list_find(List *l, const char *path) {
    Ent key = {.path = (char *)path};
    return l->n ? bsearch(&key, l->v, l->n, sizeof *l->v, ent_cmp) : NULL;
}

/* -------------------------------------------------------------- utilities */

static int ignored(const char *name) {
    size_t n = strlen(name);
    return !strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, ".stfolder") ||
           !strcmp(name, ".stversions") || !strcmp(name, ".stignore") || !strncmp(name, ".syncthing.", 11) ||
           !strncmp(name, "~syncthing~", 11) || strstr(name, ".sync-conflict-") || !strncmp(name, ".hozon", 6) ||
           !strcmp(name, ".nx_save_meta.bin") || !strcmp(name, ".yuzu_save_size") ||
           (n > 11 && !strcmp(name + n - 11, ".hozon-part")) || strchr(name, '\t') || strchr(name, '\n');
}

static void join(char *out, size_t sz, const char *a, const char *b) {
    if (!b || !*b)
        snprintf(out, sz, "%s", a);
    else if (!*a)
        snprintf(out, sz, "%s", b);
    else
        snprintf(out, sz, "%s/%s", a, b);
}

static int hash_file(const char *path, char out[65], uint64_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    static unsigned char buf[1 << 16];
    Sha256 s;
    sha256_init(&s);
    size_t n;
    uint64_t total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        sha256_update(&s, buf, n);
        total += n;
    }
    int bad = ferror(f);
    fclose(f);
    if (bad) return -1;
    sha256_hex(&s, out);
    if (size) *size = total;
    return 0;
}

/* Every regular file under root/rel, paths relative to root, hashed. */
static int walk(const char *root, const char *rel, List *out) {
    char dir[PATHMAX];
    if (*rel)
        join(dir, sizeof dir, root, rel);
    else
        snprintf(dir, sizeof dir, "%s/", root); /* "save:/" — fsdev wants the slash */
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d))) {
        if (ignored(de->d_name)) continue;
        char sub[PATHMAX], full[PATHMAX];
        join(sub, sizeof sub, rel, de->d_name);
        join(full, sizeof full, root, sub);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (walk(root, sub, out) != 0) rc = -1;
        } else if (S_ISREG(st.st_mode)) {
            char sha[65];
            uint64_t size;
            if (hash_file(full, sha, &size) != 0) {
                ui_log("  ! cannot read %s", full);
                rc = -1;
                continue;
            }
            list_add(out, sub, size, (int64_t)st.st_mtime, sha);
        }
    }
    closedir(d);
    return rc;
}

/* Hash of a whole unit: sorted "path \t sha" lines. An empty unit is NONE. */
static void unit_hash(List *l, char out[65]) {
    if (!l->n) {
        strcpy(out, NONE);
        return;
    }
    list_sort(l);
    Sha256 s;
    sha256_init(&s);
    for (size_t i = 0; i < l->n; i++) {
        sha256_update(&s, l->v[i].path, strlen(l->v[i].path));
        sha256_update(&s, "\t", 1);
        sha256_update(&s, l->v[i].sha, 64);
        sha256_update(&s, "\n", 1);
    }
    sha256_hex(&s, out);
}

static void mkdirs_for(const char *path) {
    char tmp[PATHMAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (p[-1] != ':') mkdir(tmp, 0777);
            *p = '/';
        }
    }
}

static void mkdirs(const char *dir) {
    char tmp[PATHMAX];
    snprintf(tmp, sizeof tmp, "%s/", dir);
    mkdirs_for(tmp);
}

static int rm_contents(const char *dir) {
    char d0[PATHMAX];
    snprintf(d0, sizeof d0, "%s/", dir);
    DIR *d = opendir(d0);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    /* collect first: deleting while iterating is not safe on every fs */
    List names = {0};
    while ((de = readdir(d)))
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) list_add(&names, de->d_name, 0, 0, "");
    closedir(d);
    for (size_t i = 0; i < names.n; i++) {
        char full[PATHMAX];
        join(full, sizeof full, dir, names.v[i].path);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (rm_contents(full) != 0 || rmdir(full) != 0) rc = -1;
        } else if (unlink(full) != 0)
            rc = -1;
    }
    list_free(&names);
    return rc;
}

static void stamp(char out[32]) {
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    strftime(out, 32, "%Y%m%d-%H%M%S", tm);
}

static void when(int64_t t, char out[40]) {
    if (t <= 0) {
        strcpy(out, "date unknown");
        return;
    }
    time_t tt = (time_t)t;
    strftime(out, 40, "%Y-%m-%d %H:%M", localtime(&tt));
}

static void describe(List *l, char *out, size_t sz) {
    if (!l->n) {
        snprintf(out, sz, "no save");
        return;
    }
    uint64_t bytes = 0;
    int64_t newest = 0;
    for (size_t i = 0; i < l->n; i++) {
        bytes += l->v[i].size;
        if (l->v[i].mtime > newest) newest = l->v[i].mtime;
    }
    char w[40];
    when(newest, w);
    snprintf(out, sz, "%zu file%s, %.1f KB, %s", l->n, l->n == 1 ? "" : "s", bytes / 1024.0, w);
}

static int64_t newest(List *l) {
    int64_t t = 0;
    for (size_t i = 0; i < l->n; i++)
        if (l->v[i].mtime > t) t = l->v[i].mtime;
    return t;
}

/* ------------------------------------------------------------------ state */

typedef struct {
    char *key; /* "<map>\t<unit>" */
    char sha[65];
} StateEnt;

static StateEnt *g_state;
static size_t g_nstate;

static void state_path(char *out, size_t sz) { join(out, sz, plat_data_dir(), "state.txt"); }

static void state_load(void) {
    char path[PATHMAX];
    state_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[PATHMAX + 128];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *tab = strrchr(line, '\t');
        if (!tab || tab == line) continue;
        *tab = 0;
        g_state = realloc(g_state, (g_nstate + 1) * sizeof *g_state);
        g_state[g_nstate].key = strdup(line);
        snprintf(g_state[g_nstate].sha, 65, "%s", tab + 1);
        g_nstate++;
    }
    fclose(f);
}

static void state_save(void) {
    char path[PATHMAX], tmp[PATHMAX];
    state_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        ui_log("  ! cannot write %s", tmp);
        return;
    }
    for (size_t i = 0; i < g_nstate; i++)
        if (g_state[i].key) fprintf(f, "%s\t%s\n", g_state[i].key, g_state[i].sha);
    fclose(f);
    remove(path);
    rename(tmp, path);
}

static StateEnt *state_find(const char *map, const char *unit) {
    char key[PATHMAX + 80];
    snprintf(key, sizeof key, "%s\t%s", map, unit);
    for (size_t i = 0; i < g_nstate; i++)
        if (g_state[i].key && !strcmp(g_state[i].key, key)) return &g_state[i];
    return NULL;
}

static const char *state_get(const char *map, const char *unit) {
    StateEnt *e = state_find(map, unit);
    return e ? e->sha : NONE;
}

static void state_set(const char *map, const char *unit, const char *sha) {
    StateEnt *e = state_find(map, unit);
    if (!strcmp(sha, NONE)) {
        if (e) {
            free(e->key);
            e->key = NULL;
            state_save();
        }
        return;
    }
    if (e && !strcmp(e->sha, sha)) return;
    if (!e) {
        char key[PATHMAX + 80];
        snprintf(key, sizeof key, "%s\t%s", map, unit);
        g_state = realloc(g_state, (g_nstate + 1) * sizeof *g_state);
        e = &g_state[g_nstate++];
        e->key = strdup(key);
    }
    snprintf(e->sha, 65, "%s", sha);
    state_save();
}

static size_t state_count(const char *map) {
    size_t n = 0, ml = strlen(map);
    for (size_t i = 0; i < g_nstate; i++)
        if (g_state[i].key && !strncmp(g_state[i].key, map, ml) && g_state[i].key[ml] == '\t') n++;
    return n;
}

/* ----------------------------------------------------------------- config */

int hozon_load_config(Config *cfg) {
    memset(cfg, 0, sizeof *cfg);
    char path[PATHMAX];
    join(path, sizeof path, plat_data_dir(), "hozon.ini");
    FILE *f = fopen(path, "r");
    if (!f) {
        ui_log("No config at %s", path);
        return -1;
    }
    char line[1024];
    enum { TOP, NATIVE, FOLDER, OTHER } sec = TOP;
    FolderMap *fm = NULL;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char *end = strchr(s, ']');
            if (end) *end = 0;
            s++;
            if (!strcmp(s, "native")) {
                sec = NATIVE;
                cfg->native_enabled = 1;
                strcpy(cfg->native_remote, "eden");
            } else if (!strncmp(s, "folder ", 7) && cfg->nfolders < MAX_FOLDERS) {
                sec = FOLDER;
                fm = &cfg->folders[cfg->nfolders++];
                snprintf(fm->name, sizeof fm->name, "%s", s + 7);
            } else
                sec = OTHER;
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) continue;
        char *k = s, *v = eq + 1;
        char *ke = eq;
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        while (*v == ' ' || *v == '\t') v++;
        char *ve = v + strlen(v);
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) *--ve = 0;
        if (sec == TOP) {
            if (!strcmp(k, "server")) snprintf(cfg->server, sizeof cfg->server, "%s", v);
            if (!strcmp(k, "token")) snprintf(cfg->token, sizeof cfg->token, "%s", v);
        } else if (sec == NATIVE) {
            if (!strcmp(k, "remote")) snprintf(cfg->native_remote, sizeof cfg->native_remote, "%s", v);
            if (!strcmp(k, "enabled")) cfg->native_enabled = !(v[0] == 'n' || v[0] == '0' || v[0] == 'f');
        } else if (sec == FOLDER && fm) {
            if (!strcmp(k, "local")) {
                snprintf(fm->local, sizeof fm->local, "%s", v);
                size_t n = strlen(fm->local);
                while (n > 1 && fm->local[n - 1] == '/') fm->local[--n] = 0;
            }
            if (!strcmp(k, "remote")) snprintf(fm->remote, sizeof fm->remote, "%s", v);
        }
    }
    fclose(f);
    if (!cfg->server[0] || !cfg->token[0]) {
        ui_log("hozon.ini needs server = ... and token = ...");
        return -1;
    }
    for (int i = 0; i < cfg->nfolders; i++)
        if (!cfg->folders[i].local[0] || !cfg->folders[i].remote[0]) {
            ui_log("[folder %s] needs local = and remote =", cfg->folders[i].name);
            return -1;
        }
    return 0;
}

/* ------------------------------------------------------------ transfers */

typedef struct {
    Config *cfg;
    Stats *st;
    int sticky;      /* conflict answer chosen "for all", or -1 */
    uint64_t since;  /* bytes written into the save since the last commit */
    uint64_t journal;
    int native;
} Ctx;

static int fetch_manifest(const char *root, List *out) {
    char path[160];
    snprintf(path, sizeof path, "/v1/manifest/%s", root);
    Buf b;
    long code = http_get_buf(path, &b);
    if (code != 200) {
        ui_log("  ! manifest %s: %s", root, code < 0 ? http_error() : (b.data ? b.data : "?"));
        free(b.data);
        return -1;
    }
    char *p = b.data;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *f[4] = {0};
        int k = 0;
        f[k++] = p;
        for (char *q = p; *q && k < 4; q++)
            if (*q == '\t') {
                *q = 0;
                f[k++] = q + 1;
            }
        int skip = 0; /* same filter as the local walk, on every path component */
        if (k == 4) {
            char comp[PATHMAX];
            for (const char *a = f[3]; *a && !skip;) {
                const char *e = strchr(a, '/');
                size_t len = e ? (size_t)(e - a) : strlen(a);
                snprintf(comp, sizeof comp, "%.*s", (int)len, a);
                skip = ignored(comp);
                a = e ? e + 1 : a + len;
            }
        }
        if (k == 4 && !skip && strlen(f[0]) == 64)
            list_add(out, f[3], strtoull(f[1], NULL, 10), strtoll(f[2], NULL, 10), f[0]);
        p = nl ? nl + 1 : NULL;
    }
    free(b.data);
    list_sort(out);
    return 0;
}

typedef struct {
    Ctx *c;
    FILE *f;
    const char *path;
    Sha256 sh;
    int err;
} Sink;

/* Console saves have a journal: only so many bytes may be written before a
 * commit, so long files are closed, committed and reopened as we go. */
static int journal_tick(Ctx *c, Sink *s, size_t n) {
    if (!c->native) return 1;
    c->since += n;
    if (c->since < c->journal) return 1;
    fclose(s->f);
    s->f = NULL;
    if (plat_native_commit() != 0) return 0;
    c->since = 0;
    s->f = fopen(s->path, "ab");
    return s->f != NULL;
}

static int sink_fn(void *ctx, const void *data, size_t n) {
    Sink *s = ctx;
    if (fwrite(data, 1, n, s->f) != n) {
        s->err = 1;
        return 0;
    }
    sha256_update(&s->sh, data, n);
    if (!journal_tick(s->c, s, n)) {
        s->err = 1;
        return 0;
    }
    return 1;
}

/* GET <root>/<rel> into local_path, checking it arrives with hash `want`. */
static int download(Ctx *c, const char *root, const char *rel, const char *local_path, const char *want) {
    mkdirs_for(local_path);
    Sink s = {.c = c, .path = local_path};
    s.f = fopen(local_path, "wb");
    if (!s.f) {
        ui_log("  ! cannot create %s", local_path);
        return -1;
    }
    sha256_init(&s.sh);
    char *url = http_file_path(root, rel);
    long code = http_get_sink(url, sink_fn, &s);
    free(url);
    if (s.f) fclose(s.f);
    char got[65];
    sha256_hex(&s.sh, got);
    if (code != 200 || s.err || strcmp(got, want)) {
        ui_log("  ! download %s failed (%s)", rel,
               code < 0 ? http_error() : s.err ? "write error / save full" : code != 200 ? "http" : "hash mismatch");
        return -1;
    }
    if (c->native && plat_native_commit() != 0) return -1;
    if (c->native) c->since = 0;
    return 0;
}

static int copy_file(Ctx *c, const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    mkdirs_for(dst);
    Sink s = {.c = c, .path = dst};
    s.f = fopen(dst, "wb");
    if (!s.f) {
        fclose(in);
        return -1;
    }
    sha256_init(&s.sh);
    static unsigned char buf[1 << 16];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (!sink_fn(&s, buf, n)) {
            rc = -1;
            break;
        }
    fclose(in);
    if (s.f) fclose(s.f);
    if (rc == 0 && c->native) {
        if (plat_native_commit() != 0) rc = -1;
        c->since = 0;
    }
    return rc;
}

static int copy_tree(Ctx *c, const char *src_root, const char *dst_root) {
    List l = {0};
    walk(src_root, "", &l);
    int rc = 0;
    for (size_t i = 0; i < l.n; i++) {
        char s[PATHMAX], d[PATHMAX];
        join(s, sizeof s, src_root, l.v[i].path);
        join(d, sizeof d, dst_root, l.v[i].path);
        if (copy_file(c, s, d) != 0) rc = -1;
    }
    list_free(&l);
    return rc;
}

/* --------------------------------------------------- interrupted pulls */

/* A console save is wiped and then rewritten file by file, so a power cut in
 * the middle leaves it half-written. The backup taken just before the wipe is
 * then the only whole copy. pull_native() writes a marker naming that backup
 * before it wipes anything; the next run finds the marker and puts the backup
 * back before anything else touches the save. */

static void backup_root(uint64_t tid, char *out, size_t sz) {
    char tid_s[17];
    snprintf(tid_s, sizeof tid_s, "%016llX", (unsigned long long)tid);
    snprintf(out, sz, "%s/backups/native/%s", plat_data_dir(), tid_s);
}

static void pending_path(uint64_t tid, char *out, size_t sz) {
    char d[PATHMAX];
    backup_root(tid, d, sizeof d);
    join(out, sz, d, "pending");
}

static int pending_mark(uint64_t tid, const char *stamp_s) {
    char p[PATHMAX], home[PATHMAX], tmp[PATHMAX];
    backup_root(tid, home, sizeof home);
    mkdirs(home);
    pending_path(tid, p, sizeof p);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "%s\n", stamp_s);
    fclose(f);
    return rename(tmp, p);
}

static void pending_clear(uint64_t tid) {
    char p[PATHMAX];
    pending_path(tid, p, sizeof p);
    remove(p);
}

/* 1 = nothing pending, 0 = the backup was put back, -1 = could not restore. */
static int pending_restore(Ctx *c, NativeTitle *t) {
    char p[PATHMAX], stamp_s[64], home[PATHMAX], bdir[PATHMAX], mroot[64];
    pending_path(t->tid, p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return 1;
    if (!fgets(stamp_s, sizeof stamp_s, f)) stamp_s[0] = 0;
    fclose(f);
    stamp_s[strcspn(stamp_s, "\r\n")] = 0;
    backup_root(t->tid, home, sizeof home);
    join(bdir, sizeof bdir, home, stamp_s);

    struct stat st;
    if (!stamp_s[0] || stat(bdir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ui_log("  ! interrupted-sync marker without a backup - cleared");
        remove(p);
        return 1;
    }
    if (plat_native_mount(t->tid, mroot, sizeof mroot) != 0) return -1;
    c->native = 1;
    c->since = 0;
    c->journal = t->journal;
    int rc = rm_contents(mroot);
    if (rc == 0) rc = plat_native_commit();
    if (rc == 0) rc = copy_tree(c, bdir, mroot);
    if (rc == 0) rc = plat_native_commit();
    plat_native_unmount();
    c->native = 0;
    if (rc != 0) {
        ui_log("  ! could not restore %s from %s - marker kept", t->name, bdir);
        return -1;
    }
    remove(p);
    return 0;
}

/* PUT local files that differ, DELETE remote files that are gone here. */
static int push_files(Ctx *c, const char *root, const char *remote_prefix, const char *local_root, List *L, List *R,
                      int allow_delete) {
    int rc = 0;
    for (size_t i = 0; i < L->n; i++) {
        Ent *l = &L->v[i], *r = list_find(R, l->path);
        if (r && !strcmp(r->sha, l->sha)) continue;
        char rel[PATHMAX], lp[PATHMAX];
        join(rel, sizeof rel, remote_prefix, l->path);
        join(lp, sizeof lp, local_root, l->path);
        char *url = http_file_path(root, rel);
        Buf resp;
        ui_progress("  up   %s", rel);
        long code = http_put_file(url, lp, r ? r->sha : NONE, l->sha, l->mtime, &resp);
        free(url);
        if (code != 200) {
            ui_log("  ! upload %s: %s", rel,
                   code < 0 ? http_error() : code == 409 ? "changed on the PC meanwhile, sync again" : "server error");
            rc = -1;
        }
        free(resp.data);
    }
    for (size_t i = 0; allow_delete && i < R->n; i++) {
        Ent *r = &R->v[i];
        if (list_find(L, r->path)) continue;
        char rel[PATHMAX];
        join(rel, sizeof rel, remote_prefix, r->path);
        char *url = http_file_path(root, rel);
        Buf resp;
        long code = http_delete(url, r->sha, &resp);
        free(url);
        if (code != 200) {
            ui_log("  ! delete %s on PC: %s", rel, code < 0 ? http_error() : "conflict");
            rc = -1;
        }
        free(resp.data);
    }
    return rc;
}

static void prune_backups(const char *dir) {
    char d0[PATHMAX];
    snprintf(d0, sizeof d0, "%s/", dir);
    DIR *d = opendir(d0);
    if (!d) return;
    List names = {0};
    struct dirent *de;
    while ((de = readdir(d)))
        if (de->d_name[0] != '.') list_add(&names, de->d_name, 0, 0, "");
    closedir(d);
    list_sort(&names);
    for (size_t i = 0; i + KEEP_NATIVE_BACKUPS < names.n; i++) {
        char full[PATHMAX];
        join(full, sizeof full, dir, names.v[i].path);
        rm_contents(full);
        rmdir(full);
    }
    list_free(&names);
}

/* -------------------------------------------------------------- deciding */

enum { ACT_NOOP, ACT_PUSH, ACT_PULL, ACT_CONFLICT };

static int decide(const char *L, const char *R, const char *B) {
    if (!strcmp(L, R)) return ACT_NOOP;
    if (!strcmp(B, R)) return ACT_PUSH;
    if (!strcmp(B, L)) return ACT_PULL;
    return ACT_CONFLICT;
}

static int resolve_conflict(Ctx *c, const char *what, List *L, List *R) {
    char ld[160], rd[160];
    describe(L, ld, sizeof ld);
    describe(R, rd, sizeof rd);
    int choice = c->sticky;
    if (choice < 0) {
        int all = 0;
        choice = ui_conflict(what, ld, rd, &all);
        if (all) c->sticky = choice;
    } else
        ui_log("  conflict: %s  (Switch: %s | PC: %s)", what, ld, rd);
    if (choice == CHOICE_NEWER) {
        int64_t tl = newest(L), tr = newest(R);
        if (tl > 0 && tr > 0 && tl != tr) return tl > tr ? ACT_PUSH : ACT_PULL;
        if (!L->n) return ACT_PULL;
        if (!R->n) return ACT_PUSH;
        int all = 0; /* dates unknown on this side: ask after all */
        choice = ui_conflict(what, ld, rd, &all);
        if (choice == CHOICE_NEWER) choice = CHOICE_SKIP;
    }
    if (choice == CHOICE_LOCAL) return ACT_PUSH;
    if (choice == CHOICE_REMOTE) return ACT_PULL;
    return ACT_NOOP;
}

/* ------------------------------------------------------- console saves */

static int pull_native(Ctx *c, NativeTitle *t, const char *root, const char *prefix, List *L, List *R) {
    char mroot[64], bdir[PATHMAX], ts[32], tid[17];
    snprintf(tid, sizeof tid, "%016llX", (unsigned long long)t->tid);
    stamp(ts);
    char tdir[PATHMAX];
    snprintf(tdir, sizeof tdir, "%s/backups/native/%s", plat_data_dir(), tid);
    join(bdir, sizeof bdir, tdir, ts);
    c->native = 0;

    if (L->n) { /* 1. copy the current save to the SD card */
        if (plat_native_mount(t->tid, mroot, sizeof mroot) != 0) return -1;
        mkdirs(bdir);
        int rc = copy_tree(c, mroot, bdir);
        plat_native_unmount();
        if (rc != 0) {
            ui_log("  ! backup failed, save left untouched");
            return -1;
        }
    }

    /* 2. replace the save's contents with the server's. Mark the backup first, so
     *    a power cut between the wipe and the verified write is repaired on
     *    the next run instead of leaving a half-written save. */
    if (L->n && pending_mark(t->tid, ts) != 0) {
        ui_log("  ! cannot write the sync marker, save left untouched");
        return -1;
    }
    if (plat_native_mount(t->tid, mroot, sizeof mroot) != 0) return -1;
    c->native = 1;
    c->since = 0;
    c->journal = t->journal;
    int rc = rm_contents(mroot);
    if (rc == 0) rc = plat_native_commit();
    for (size_t i = 0; rc == 0 && i < R->n; i++) {
        char rel[PATHMAX], lp[PATHMAX];
        join(rel, sizeof rel, prefix, R->v[i].path);
        join(lp, sizeof lp, mroot, R->v[i].path);
        ui_progress("  down %s", rel);
        rc = download(c, root, rel, lp, R->v[i].sha);
    }
    if (rc == 0) rc = plat_native_commit();
    plat_native_unmount();

    /* 3. read it back and make sure it is exactly the server's */
    char want[65], got[65];
    unit_hash(R, want);
    List check = {0};
    if (rc == 0 && plat_native_mount(t->tid, mroot, sizeof mroot) == 0) {
        walk(mroot, "", &check);
        plat_native_unmount();
        unit_hash(&check, got);
        if (strcmp(got, want)) rc = -1;
    }
    list_free(&check);

    if (rc != 0) {
        ui_log("  ! writing the save failed%s", L->n ? " - restoring the backup" : "");
        if (L->n && plat_native_mount(t->tid, mroot, sizeof mroot) == 0) {
            c->since = 0;
            rm_contents(mroot);
            plat_native_commit();
            int r2 = copy_tree(c, bdir, mroot);
            plat_native_commit();
            plat_native_unmount();
            ui_log(r2 == 0 ? "  backup restored" : "  !! RESTORE FAILED - backup is in %s", bdir);
            if (r2 == 0) pending_clear(t->tid);
        }
    }
    if (rc == 0) pending_clear(t->tid);
    c->native = 0;
    if (L->n) prune_backups(tdir);
    return rc;
}

static void sync_native(Ctx *c) {
    Config *cfg = c->cfg;
    ui_log("== Switch saves  <->  %s", cfg->native_remote);
    List all = {0};
    if (fetch_manifest(cfg->native_remote, &all) != 0) {
        c->st->errors++;
        return;
    }
    NativeTitle *titles = NULL;
    size_t nt = 0;
    if (plat_native_list(&titles, &nt) != 0) {
        ui_log("  ! cannot list saves");
        c->st->errors++;
        list_free(&all);
        return;
    }
    for (size_t i = 0; i < nt; i++) {
        NativeTitle *t = &titles[i];
        if (!ui_title_enabled(t->tid)) {
            ui_log("  -  %s [%016llX]  off in settings", t->name, (unsigned long long)t->tid);
            ui_title_status(t->tid, TITLE_SKIPPED);
            continue;
        }
        char tid[17], prefix[20];
        snprintf(tid, sizeof tid, "%016llX", (unsigned long long)t->tid);
        snprintf(prefix, sizeof prefix, "%s/", tid);
        List R = {0}, L = {0};
        for (size_t k = 0; k < all.n; k++)
            if (!strncmp(all.v[k].path, prefix, 17))
                list_add(&R, all.v[k].path + 17, all.v[k].size, all.v[k].mtime, all.v[k].sha);
        list_sort(&R);

        char mroot[64];
        ui_progress("  %s", t->name);
        int pr = pending_restore(c, t);
        if (pr == 0) {
            ui_log("  ! %s: restored after an interrupted sync", t->name);
        } else if (pr < 0) {
            c->st->errors++;
            goto next;
        }
        if (plat_native_mount(t->tid, mroot, sizeof mroot) != 0) {
            ui_log("  ! %s: cannot open save", t->name);
            c->st->errors++;
            goto next;
        }
        int wrc = walk(mroot, "", &L);
        plat_native_unmount();
        if (wrc != 0) {
            ui_log("  ! %s: cannot read save", t->name);
            c->st->errors++;
            goto next;
        }
        list_sort(&L);

        char hL[65], hR[65];
        unit_hash(&L, hL);
        unit_hash(&R, hR);
        const char *hB = state_get("native", tid);
        int act = decide(hL, hR, hB);
        char what[200];
        snprintf(what, sizeof what, "%s [%s]", t->name, tid);
        if (act == ACT_CONFLICT) {
            if (cfg->dry_run) {
                ui_log("  ?  %s - changed on both sides", what);
                c->st->conflicts_skipped++;
                goto next;
            }
            act = resolve_conflict(c, what, &L, &R);
            if (act == ACT_NOOP) {
                ui_log("  -  %s skipped", what);
                c->st->conflicts_skipped++;
                goto next;
            }
        }
        if (act == ACT_NOOP) {
            state_set("native", tid, hL);
            c->st->in_sync++;
            ui_title_status(t->tid, TITLE_IN_SYNC);
        } else if (act == ACT_PUSH && !L.n) {
            ui_log("  !  %s: save is empty here - not deleting the PC copy", what);
            c->st->warnings++;
            ui_title_status(t->tid, TITLE_SKIPPED);
        } else if (act == ACT_PULL && !R.n) {
            ui_log("  !  %s: gone on the PC - keeping this save", what);
            c->st->warnings++;
            ui_title_status(t->tid, TITLE_SKIPPED);
        } else if (cfg->dry_run) {
            ui_log("  %s %s", act == ACT_PUSH ? "->" : "<-", what);
        } else if (act == ACT_PUSH) {
            if (plat_native_mount(t->tid, mroot, sizeof mroot) != 0) {
                c->st->errors++;
                goto next;
            }
            int rc = push_files(c, cfg->native_remote, tid, mroot, &L, &R, 1);
            plat_native_unmount();
            if (rc == 0) {
                state_set("native", tid, hL);
                ui_log("  -> %s  sent to PC", what);
                c->st->pushed++;
                ui_title_status(t->tid, TITLE_SENT);
            } else {
                c->st->errors++;
                ui_title_status(t->tid, TITLE_FAILED);
            }
        } else {
            if (pull_native(c, t, cfg->native_remote, tid, &L, &R) == 0) {
                state_set("native", tid, hR);
                ui_log("  <- %s  got PC save", what);
                c->st->pulled++;
                ui_title_status(t->tid, TITLE_RECEIVED);
            } else {
                c->st->errors++;
                ui_title_status(t->tid, TITLE_FAILED);
            }
        }
    next:
        list_free(&L);
        list_free(&R);
    }
    free(titles);
    list_free(&all);
}

/* ------------------------------------------------------- folder saves */

static void sync_folder(Ctx *c, FolderMap *fm) {
    Config *cfg = c->cfg;
    char map[80];
    snprintf(map, sizeof map, "folder:%s", fm->name);
    ui_log("== %s  <->  %s", fm->local, fm->remote);

    struct stat st;
    if (stat(fm->local, &st) != 0 || !S_ISDIR(st.st_mode)) {
        /* A missing folder must never read as "every file was deleted". */
        if (state_count(map) > 0) {
            ui_log("  ! %s is missing - skipped (it synced before)", fm->local);
            c->st->errors++;
            return;
        }
        mkdirs(fm->local);
    }
    List R = {0}, L = {0};
    if (fetch_manifest(fm->remote, &R) != 0) {
        c->st->errors++;
        return;
    }
    if (walk(fm->local, "", &L) != 0) ui_log("  ! some files could not be read");
    list_sort(&L);

    /* Safety valve: lots of tracked files vanished at once = wrong card / folder. */
    size_t tracked = state_count(map), vanished = 0;
    for (size_t i = 0; i < g_nstate; i++) {
        StateEnt *e = &g_state[i];
        size_t ml = strlen(map);
        if (!e->key || strncmp(e->key, map, ml) || e->key[ml] != '\t') continue;
        if (!list_find(&L, e->key + ml + 1)) vanished++;
    }
    int allow_delete = !(vanished > 20 && vanished * 2 > tracked);
    if (!allow_delete)
        ui_log("  ! %zu of %zu files missing here - NOT deleting them on the PC", vanished, tracked);

    /* walk the union of both sorted lists */
    size_t i = 0, j = 0;
    while (i < L.n || j < R.n) {
        int cmp = i >= L.n ? 1 : j >= R.n ? -1 : strcmp(L.v[i].path, R.v[j].path);
        Ent *l = cmp <= 0 ? &L.v[i] : NULL, *r = cmp >= 0 ? &R.v[j] : NULL;
        const char *path = l ? l->path : r->path;
        const char *hL = l ? l->sha : NONE, *hR = r ? r->sha : NONE;
        const char *hB = state_get(map, path);
        if (l) i++;
        if (r) j++;

        List one_l = {0}, one_r = {0};
        if (l) list_add(&one_l, l->path, l->size, l->mtime, l->sha);
        if (r) list_add(&one_r, r->path, r->size, r->mtime, r->sha);

        int act = decide(hL, hR, hB);
        if (act == ACT_CONFLICT) {
            if (cfg->dry_run) {
                ui_log("  ?  %s", path);
                c->st->conflicts_skipped++;
                goto next;
            }
            act = resolve_conflict(c, path, &one_l, &one_r);
            if (act == ACT_NOOP) {
                c->st->conflicts_skipped++;
                goto next;
            }
        }
        if (act == ACT_NOOP) {
            state_set(map, path, hL);
            c->st->in_sync++;
            goto next;
        }
        if (act == ACT_PUSH && !l && !allow_delete) {
            c->st->warnings++;
            goto next;
        }
        if (cfg->dry_run) {
            ui_log("  %s %s%s", act == ACT_PUSH ? "->" : "<-", path,
                   (act == ACT_PUSH && !l) || (act == ACT_PULL && !r) ? " (delete)" : "");
            goto next;
        }
        if (act == ACT_PUSH) {
            List none = {0};
            int rc = push_files(c, fm->remote, "", fm->local, l ? &one_l : &none, &one_r, 1);
            if (rc == 0) {
                state_set(map, path, hL);
                ui_log("  -> %s%s", path, l ? "" : " (deleted)");
                c->st->pushed++;
            } else
                c->st->errors++;
        } else {
            char lp[PATHMAX], part[PATHMAX], bk[PATHMAX], ts[32];
            join(lp, sizeof lp, fm->local, path);
            stamp(ts);
            snprintf(bk, sizeof bk, "%s/backups/folders/%s/%s.%s", plat_data_dir(), fm->name, path, ts);
            if (l) { /* keep what we are about to replace */
                Ctx plain = *c;
                plain.native = 0;
                copy_file(&plain, lp, bk);
            }
            int rc = 0;
            if (r) {
                snprintf(part, sizeof part, "%s.hozon-part", lp);
                c->native = 0;
                rc = download(c, fm->remote, path, part, r->sha);
                if (rc == 0) {
                    remove(lp);
                    rc = rename(part, lp);
                } else
                    remove(part);
            } else
                rc = remove(lp);
            if (rc == 0) {
                state_set(map, path, hR);
                ui_log("  <- %s%s", path, r ? "" : " (deleted)");
                c->st->pulled++;
            } else
                c->st->errors++;
        }
    next:
        list_free(&one_l);
        list_free(&one_r);
    }
    list_free(&L);
    list_free(&R);
}

/* ---------------------------------------------------------------- entry */

int hozon_sync(Config *cfg, Stats *st) {
    memset(st, 0, sizeof *st);
    for (size_t i = 0; i < g_nstate; i++) free(g_state[i].key);
    free(g_state);
    g_state = NULL;
    g_nstate = 0;
    state_load();

    if (http_init(cfg->server, cfg->token) != 0) {
        ui_log("network init failed");
        return -1;
    }
    Buf b;
    long code = http_get_buf("/v1/ping", &b);
    free(b.data);
    if (code != 200) {
        ui_log("Cannot reach %s: %s", cfg->server, code < 0 ? http_error() : code == 401 ? "wrong token" : "bad reply");
        http_cleanup();
        return -1;
    }
    Ctx c = {.cfg = cfg, .st = st, .sticky = -1};
    if (cfg->native_enabled) sync_native(&c);
    for (int i = 0; i < cfg->nfolders; i++) sync_folder(&c, &cfg->folders[i]);
    http_cleanup();
    ui_log("");
    ui_log("Done%s: %d in sync, %d sent, %d received, %d skipped, %d warnings, %d errors", cfg->dry_run ? " (preview)" : "",
           st->in_sync, st->pushed, st->pulled, st->conflicts_skipped, st->warnings, st->errors);
    return st->errors ? 1 : 0;
}
