#include "http.h"

#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

static CURL *g_curl;
static char g_server[256];
static char g_token_hdr[256];
static char g_err[CURL_ERROR_SIZE + 64];

int http_init(const char *server, const char *token) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return -1;
    g_curl = curl_easy_init();
    if (!g_curl) return -1;
    snprintf(g_server, sizeof g_server, "%s", server);
    size_t n = strlen(g_server);
    while (n && g_server[n - 1] == '/') g_server[--n] = 0;
    snprintf(g_token_hdr, sizeof g_token_hdr, "X-Hozon-Token: %s", token);
    return 0;
}

void http_cleanup(void) {
    if (g_curl) curl_easy_cleanup(g_curl);
    g_curl = NULL;
    curl_global_cleanup();
}

const char *http_error(void) { return g_err; }

static size_t buf_write(char *p, size_t sz, size_t nm, void *ud) {
    Buf *b = ud;
    size_t n = sz * nm;
    char *d = realloc(b->data, b->len + n + 1);
    if (!d) return 0;
    b->data = d;
    memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = 0;
    return n;
}

typedef struct {
    SinkFn fn;
    void *ctx;
    long status_checked;
} SinkWrap;

static size_t sink_write(char *p, size_t sz, size_t nm, void *ud) {
    SinkWrap *w = ud;
    long code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    if (code != 200) return sz * nm; /* swallow error bodies */
    return w->fn(w->ctx, p, sz * nm) ? sz * nm : 0;
}

static struct curl_slist *base_headers(void) {
    struct curl_slist *h = curl_slist_append(NULL, g_token_hdr);
    h = curl_slist_append(h, "Expect:"); /* no 100-continue round trip */
    return h;
}

static long perform(const char *path, struct curl_slist *hdr) {
    char url[2048];
    snprintf(url, sizeof url, "%s%s", g_server, path);
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(g_curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(g_curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(g_curl, CURLOPT_USERAGENT, "hozon/1");
    static char ebuf[CURL_ERROR_SIZE];
    ebuf[0] = 0;
    curl_easy_setopt(g_curl, CURLOPT_ERRORBUFFER, ebuf);
    CURLcode rc = curl_easy_perform(g_curl);
    long code = -1;
    if (rc == CURLE_OK) {
        curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
        g_err[0] = 0;
    } else {
        snprintf(g_err, sizeof g_err, "%s", ebuf[0] ? ebuf : curl_easy_strerror(rc));
    }
    curl_easy_reset(g_curl);
    curl_slist_free_all(hdr);
    return code;
}

long http_get_buf(const char *path, Buf *out) {
    out->data = NULL;
    out->len = 0;
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, buf_write);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, out);
    return perform(path, base_headers());
}

long http_get_sink(const char *path, SinkFn sink, void *ctx) {
    SinkWrap w = {sink, ctx, 0};
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, sink_write);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, &w);
    return perform(path, base_headers());
}

long http_put_file(const char *path, const char *local_file, const char *base_sha,
                   const char *sha, int64_t mtime, Buf *resp) {
    FILE *f = fopen(local_file, "rb");
    if (!f) {
        snprintf(g_err, sizeof g_err, "cannot open %s", local_file);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    struct curl_slist *h = base_headers();
    char line[160];
    snprintf(line, sizeof line, "X-Hozon-Base: %s", base_sha);
    h = curl_slist_append(h, line);
    snprintf(line, sizeof line, "X-Hozon-Sha256: %s", sha);
    h = curl_slist_append(h, line);
    if (mtime > 0) {
        snprintf(line, sizeof line, "X-Hozon-Mtime: %lld", (long long)mtime);
        h = curl_slist_append(h, line);
    }
    resp->data = NULL;
    resp->len = 0;
    curl_easy_setopt(g_curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(g_curl, CURLOPT_READDATA, f);
    curl_easy_setopt(g_curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)size);
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, buf_write);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, resp);
    long code = perform(path, h);
    fclose(f);
    return code;
}

long http_delete(const char *path, const char *base_sha, Buf *resp) {
    struct curl_slist *h = base_headers();
    char line[160];
    snprintf(line, sizeof line, "X-Hozon-Base: %s", base_sha);
    h = curl_slist_append(h, line);
    resp->data = NULL;
    resp->len = 0;
    curl_easy_setopt(g_curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, buf_write);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, resp);
    return perform(path, h);
}

char *http_file_path(const char *root, const char *rel) {
    size_t cap = 16 + strlen(root) * 3 + strlen(rel) * 3 + 8;
    char *out = malloc(cap), *o = out;
    o += sprintf(o, "/v1/file/");
    const char *parts[2] = {root, rel};
    for (int k = 0; k < 2; k++) {
        for (const unsigned char *p = (const unsigned char *)parts[k]; *p; p++) {
            if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                *p == '-' || *p == '_' || *p == '.' || *p == '~' || (*p == '/' && k == 1))
                *o++ = (char)*p;
            else
                o += sprintf(o, "%%%02X", *p);
        }
        if (k == 0) *o++ = '/';
    }
    *o = 0;
    return out;
}
