/* LGPE port: lgpe_open.h. funopen64 (bionic) presents a byte range of a descriptor as a FILE. */
#define _GNU_SOURCE
#include "lgpe_open.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__ANDROID__)
typedef struct {
    int fd;
    int64_t base, size, pos;
} lgpe_range_t;

static int range_read(void *cookie, char *buf, int n) {
    lgpe_range_t *r = cookie;
    if (n <= 0 || r->pos >= r->size) return 0;
    if ((int64_t)n > r->size - r->pos) n = (int)(r->size - r->pos);
    ssize_t got;
    do got = pread(r->fd, buf, (size_t)n, r->base + r->pos); while (got < 0 && errno == EINTR);
    if (got < 0) return -1;
    r->pos += got;
    return (int)got;
}

static fpos64_t range_seek(void *cookie, fpos64_t offset, int whence) {
    lgpe_range_t *r = cookie;
    int64_t to = whence == SEEK_SET ? offset : whence == SEEK_CUR ? r->pos + offset : whence == SEEK_END ? r->size + offset : -1;
    if (to < 0) { errno = EINVAL; return -1; }
    r->pos = to;
    return to;
}

static int range_close(void *cookie) {
    free(cookie);  /* (the descriptor belongs to the parent: other runs read it too) */
    return 0;
}

FILE *lgpe_fopen(const char *name, const char *mode) {
    if (strncmp(name, "fd:", 3)) return fopen(name, mode);
    if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) { errno = EACCES; return NULL; }
    char *end;
    long fd = strtol(name + 3, &end, 10);
    int64_t base = 0, size = -1;
    if (*end == '@') {
        base = strtoll(end + 1, &end, 10);
        if (*end != '+') { errno = EINVAL; return NULL; }
        size = strtoll(end + 1, &end, 10);
    }
    struct stat st;
    if (*end || fd < 0 || base < 0 || fstat((int)fd, &st) != 0) { errno = EINVAL; return NULL; }
    if (size < 0) size = st.st_size - base;
    if (size < 0 || (S_ISREG(st.st_mode) && base + size > st.st_size)) { errno = EINVAL; return NULL; }
    lgpe_range_t *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->fd = (int)fd, r->base = base, r->size = size;
    FILE *f = funopen64(r, range_read, NULL, range_seek, range_close);
    if (!f) free(r);
    return f;
}
#else
FILE *lgpe_fopen(const char *name, const char *mode) { return fopen(name, mode); }
#endif
