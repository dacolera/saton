/* Control channel over a Unix domain socket: one connection per request.
 * The client writes the request and shuts down its side; the emulator
 * reads to the end, answers, and closes. */
#define _GNU_SOURCE
#include "hal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct hal_ctl {
    int listen_fd;
    int conn_fd;                /* the request being answered, -1 = none */
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
};

static bool make_addr(const char *path, struct sockaddr_un *a)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a->sun_path)
        return false;
    strcpy(a->sun_path, path);
    return true;
}

hal_ctl_t *hal_ctl_open(const char *path, char *err, size_t errcap)
{
    struct sockaddr_un a;
    if (!make_addr(path, &a)) {
        snprintf(err, errcap, "path too long");
        return NULL;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        snprintf(err, errcap, "socket: %s", strerror(errno));
        return NULL;
    }
    unlink(path); /* left over by a run that did not end cleanly */
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 4) < 0) {
        snprintf(err, errcap, "%s: %s", path, strerror(errno));
        close(fd);
        return NULL;
    }
    hal_ctl_t *c = calloc(1, sizeof *c);
    if (!c) {
        close(fd);
        unlink(path);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    c->listen_fd = fd;
    c->conn_fd = -1;
    snprintf(c->path, sizeof c->path, "%s", path);
    return c;
}

int hal_ctl_wait(hal_ctl_t *c, char *buf, size_t cap, int timeout_ms)
{
    if (!c || c->conn_fd >= 0 || cap < 2)
        return -1;
    struct pollfd p = { c->listen_fd, POLLIN, 0 };
    if (poll(&p, 1, timeout_ms) <= 0)
        return -1;
    int fd = accept4(c->listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    /* the whole request, up to the client closing its side */
    size_t len = 0;
    for (;;) {
        struct pollfd q = { fd, POLLIN, 0 };
        if (poll(&q, 1, 5000) <= 0)
            break;
        ssize_t n = read(fd, buf + len, cap - 1 - len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        len += (size_t)n;
        if (len == cap - 1)
            break;
    }
    buf[len] = 0;
    c->conn_fd = fd;
    return (int)len;
}

void hal_ctl_reply(hal_ctl_t *c, const char *text, size_t len)
{
    if (!c || c->conn_fd < 0)
        return;
    while (len > 0) {
        ssize_t n = write(c->conn_fd, text, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        text += n;
        len -= (size_t)n;
    }
    close(c->conn_fd);
    c->conn_fd = -1;
}

void hal_ctl_close(hal_ctl_t *c)
{
    if (!c)
        return;
    if (c->conn_fd >= 0)
        close(c->conn_fd);
    close(c->listen_fd);
    unlink(c->path);
    free(c);
}

bool hal_ctl_request(const char *path, const char *text, size_t len, char **reply, size_t *reply_len)
{
    struct sockaddr_un a;
    *reply = NULL;
    *reply_len = 0;
    if (!make_addr(path, &a))
        return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        close(fd);
        return false;
    }
    while (len > 0) {
        ssize_t n = write(fd, text, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            return false;
        }
        text += n;
        len -= (size_t)n;
    }
    shutdown(fd, SHUT_WR);
    size_t cap = 1 << 16, got = 0;
    char *buf = malloc(cap);
    while (buf) {
        if (cap - got < 4096) {
            char *nb = realloc(buf, cap * 2);
            if (!nb)
                break;
            buf = nb;
            cap *= 2;
        }
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    if (!buf)
        return false;
    buf[got] = 0;
    *reply = buf;
    *reply_len = got;
    return true;
}
