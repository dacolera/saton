/* Linux: files, log, clock and threads for the HAL, straight from the C library. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _FILE_OFFSET_BITS 64

#include "hal.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

struct hal_thread {
    pthread_t id;
    void (*fn)(void *);
    void *arg;
};

static void *thread_entry(void *p)
{
    hal_thread_t *t = p;

    t->fn(t->arg);
    return NULL;
}

hal_thread_t *hal_thread_start(void (*fn)(void *arg), void *arg)
{
    hal_thread_t *t = calloc(1, sizeof *t);

    if (!t)
        return NULL;
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&t->id, NULL, thread_entry, t)) {
        free(t);
        return NULL;
    }
    return t;
}

void hal_thread_join(hal_thread_t *t)
{
    if (!t)
        return;
    pthread_join(t->id, NULL);
    free(t);
}

void hal_thread_yield(void)
{
    sched_yield();
}

struct hal_sem {
    sem_t s;
};

hal_sem_t *hal_sem_create(void)
{
    hal_sem_t *s = calloc(1, sizeof *s);

    if (s && sem_init(&s->s, 0, 0)) {
        free(s);
        s = NULL;
    }
    return s;
}

void hal_sem_post(hal_sem_t *s)
{
    sem_post(&s->s);
}

void hal_sem_wait(hal_sem_t *s)
{
    while (sem_wait(&s->s) && errno == EINTR)
        ;
}

void hal_sem_destroy(hal_sem_t *s)
{
    if (!s)
        return;
    sem_destroy(&s->s);
    free(s);
}

struct hal_exec {
    void  *base;
    size_t size;
};

hal_exec_t *hal_exec_alloc(size_t size, void **write, void **exec)
{
    hal_exec_t *m = calloc(1, sizeof *m);

    if (!m)
        return NULL;
    m->base = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m->base == MAP_FAILED) {
        free(m);
        return NULL;
    }
    m->size = size;
    *write = *exec = m->base;
    return m;
}

void hal_exec_free(hal_exec_t *m)
{
    if (!m)
        return;
    munmap(m->base, m->size);
    free(m);
}

bool hal_platform_init(void)
{
    return true;
}

void hal_platform_exit(void)
{
}
