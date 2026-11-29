#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    char *data;
    size_t len;
} Buf;

/* Called for each downloaded chunk; return 0 to abort. */
typedef int (*SinkFn)(void *ctx, const void *data, size_t n);

int http_init(const char *server, const char *token);
void http_cleanup(void);

/* All return the HTTP status, or -1 on a network error (message in http_error()). */
long http_get_buf(const char *path, Buf *out);
long http_get_sink(const char *path, SinkFn sink, void *ctx);
long http_put_file(const char *path, const char *local_file, const char *base_sha,
                   const char *sha, int64_t mtime, Buf *resp);
long http_delete(const char *path, const char *base_sha, Buf *resp);
const char *http_error(void);

/* "/v1/file/<root>/<rel>" with every segment percent-encoded. Caller frees. */
char *http_file_path(const char *root, const char *rel);
