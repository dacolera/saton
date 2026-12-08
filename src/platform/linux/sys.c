/* Linux: files, log and clock for the HAL, straight from the C library. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "hal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

struct hal_file {
    FILE *f;
    int64_t size;
};

hal_file_t *hal_file_open(const char *path, char *err, size_t errcap)
{
    hal_file_t *h = calloc(1, sizeof *h);

    if (!h) { snprintf(err, errcap, "out of memory"); return NULL; }
    h->f = fopen(path, "rb");
    if (!h->f || fseeko(h->f, 0, SEEK_END) != 0) {
        snprintf(err, errcap, "cannot open the file (%s)", strerror(errno));
        if (h->f) fclose(h->f);
        free(h);
        return NULL;
    }
    h->size = (int64_t)ftello(h->f);
    return h;
}

int64_t hal_file_size(hal_file_t *f)
{
    return f->size;
}

bool hal_file_read(hal_file_t *f, uint64_t offset, void *buf, size_t len)
{
    if (fseeko(f->f, (off_t)offset, SEEK_SET) != 0)
        return false;
    return fread(buf, 1, len, f->f) == len;
}

void hal_file_close(hal_file_t *f)
{
    if (!f)
        return;
    fclose(f->f);
    free(f);
}

void hal_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void hal_date_now(hal_date_t *d)
{
    time_t now = time(NULL);
    struct tm tm;

    if (!localtime_r(&now, &tm)) {
        *d = (hal_date_t){ 1995, 1, 1, 0, 0, 0, 0 };
        return;
    }
    *d = (hal_date_t){ tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_wday,
                       tm.tm_hour, tm.tm_min, tm.tm_sec };
}

bool hal_platform_init(void)
{
    return true;
}

void hal_platform_exit(void)
{
}
