/* Linux: files, log, clock and threads for the HAL, straight from the C library. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _FILE_OFFSET_BITS 64

#include "hal.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

struct hal_file {
    FILE *f;
    int64_t size;
    uint8_t *mem;           /* the whole file, once preloaded */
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
    if (f->mem) {
        if (offset > (uint64_t)f->size || len > (uint64_t)f->size - offset)
            return false;
        memcpy(buf, f->mem + offset, len);
        return true;
    }
    if (fseeko(f->f, (off_t)offset, SEEK_SET) != 0)
        return false;
    return fread(buf, 1, len, f->f) == len;
}

bool hal_file_preload(hal_file_t *f)
{
    if (!f || f->mem || f->size <= 0 || (uint64_t)f->size > SIZE_MAX)
        return false;
    uint8_t *m = malloc((size_t)f->size);
    if (!m)
        return false;
    int fd = fileno(f->f);
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    int64_t at = 0;
    while (at < f->size) {
        ssize_t n = pread(fd, m + at, (size_t)(f->size - at), (off_t)at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(m);
            return false;
        }
        at += n;
    }
    f->mem = m;
    return true;
}

void hal_file_close(hal_file_t *f)
{
    if (!f)
        return;
    fclose(f->f);
    free(f->mem);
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

/* SATON_DATE="YYYY-MM-DD HH:MM:SS" holds the clock still at that date,
 * so that runs made for comparison see the same one. */
void hal_date_now(hal_date_t *d)
{
    time_t now = time(NULL);
    struct tm tm;
    const char *fixed = getenv("SATON_DATE");

    if (fixed) {
        memset(&tm, 0, sizeof tm);
        if (sscanf(fixed, "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                   &tm.tm_hour, &tm.tm_min, &tm.tm_sec) == 6) {
            tm.tm_year -= 1900;
            tm.tm_mon -= 1;
            now = timegm(&tm);
            if (gmtime_r(&now, &tm)) {
                *d = (hal_date_t){ tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_wday,
                                   tm.tm_hour, tm.tm_min, tm.tm_sec };
                return;
            }
        }
    }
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

static volatile sig_atomic_t quit_signal;

static void on_quit_signal(int sig)
{
    (void)sig;
    quit_signal = 1;
}

bool hal_platform_init(void)
{
    /* SIGTERM, SIGINT and SIGHUP end the run in order, so the backup RAM
     * is written; the handler is reset after the first one, so a second
     * signal still stops a program that does not respond */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_quit_signal;
    sa.sa_flags = (int)SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    return true;
}

bool hal_quit_requested(void)
{
    return quit_signal != 0;
}

void hal_platform_exit(void)
{
}

/* $XDG_DATA_HOME/saton, or ~/.local/share/saton */
bool hal_data_path(const char *name, char *out, size_t cap)
{
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    char dir[1024];
    int n;
    if (xdg && *xdg == '/')
        n = snprintf(dir, sizeof dir, "%s/saton", xdg);
    else if (home && *home)
        n = snprintf(dir, sizeof dir, "%s/.local/share/saton", home);
    else
        return false;
    if (n < 0 || (size_t)n >= sizeof dir)
        return false;
    /* every directory on the way */
    for (char *p = dir + 1; *p; p++)
        if (*p == '/') {
            *p = '\0';
            if (mkdir(dir, 0755) != 0 && errno != EEXIST)
                return false;
            *p = '/';
        }
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return false;
    n = snprintf(out, cap, "%s/%s", dir, name);
    return n > 0 && (size_t)n < cap;
}

bool hal_file_save(const char *path, const void *buf, size_t len)
{
    char tmp[1100];
    int n = snprintf(tmp, sizeof tmp, "%s.new", path);
    if (n < 0 || (size_t)n >= sizeof tmp)
        return false;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return false;
    const unsigned char *p = buf;
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, p + done, len - done);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            close(fd);
            unlink(tmp);
            return false;
        }
        done += (size_t)w;
    }
    /* on the disk before it takes the old file's place */
    if (fsync(fd) != 0 || close(fd) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}
