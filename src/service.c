/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "service.h"
#include "event_socket.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

int observer_directory(const char *path) {
    if (!path || path[0] != '/')
        return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0 || st.st_uid != geteuid() || (st.st_mode & 0777u) != 0700u) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool address_for(struct sockaddr_un *addr, const char *path, const char *name) {
    addr->sun_family = AF_UNIX;
    int n = snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/%s", path, name);
    return n > 0 && (size_t)n < sizeof(addr->sun_path) &&
           observer_socket_path_valid(addr->sun_path);
}

int observer_listener(int dir, const char *path, const char *name) {
    struct sockaddr_un addr = {0};
    if (!address_for(&addr, path, name))
        return -1;
    struct stat st;
    /* The caller holds the service lock for the lifetime of this listener. */
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || unlinkat(dir, name, 0) < 0)
            return -1;
    } else if (errno != ENOENT)
        return -1;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    mode_t mask = umask(0177);
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(mask);
    if (rc < 0 || listen(fd, 64) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int observer_accept(int listener) {
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd >= 0 && !observer_peer_matches(fd, geteuid())) {
        close(fd);
        return -1;
    }
    return fd;
}

bool observer_readable(int fd, int timeout) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, timeout) > 0 && ((unsigned)p.revents & (unsigned)POLLIN) != 0;
}

const exob_field *observer_field(const exob_frame *frame, uint16_t tag) {
    for (size_t i = 0; i < frame->field_count; i++)
        if (frame->fields[i].id == tag)
            return &frame->fields[i];
    return NULL;
}

bool observer_send(int fd, const exob_frame *frame) {
    uint8_t wire[EXOB_HEADER_SIZE + EXOB_MAX_PAYLOAD];
    size_t n = 0;
    return fd >= 0 && exob_encode(frame, wire, sizeof(wire), &n) == EXOB_ERROR_OK &&
           send(fd, wire, n, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)n;
}

static exob_field text_field(uint16_t tag, const char *value) {
    return (exob_field){tag, (uint16_t)strlen(value), (const uint8_t *)value};
}

static void submit(const char *path, uid_t uid, const char *name, const char *id,
                   const char *tracking) {
    struct sockaddr_un addr = {0};
    struct timespec now;
    if (!address_for(&addr, path, "submit.sock") || clock_gettime(CLOCK_REALTIME, &now) < 0)
        return;
    uint64_t stamp =
        htobe64((uint64_t)now.tv_sec * UINT64_C(1000000) + (uint64_t)now.tv_nsec / 1000u);
    exob_frame f = {.version = {EXOB_MAJOR, EXOB_MINOR}, .type = EXOB_MSG_LOCAL_OBSERVATION};
    if (tracking && *tracking)
        f.fields[f.field_count++] = text_field(EXOB_FIELD_TRACKING_ID, tracking);
    if (id && *id)
        f.fields[f.field_count++] = text_field(EXOB_FIELD_EXIM_ID, id);
    f.fields[f.field_count++] = (exob_field){EXOB_FIELD_TIMESTAMP, 8, (const uint8_t *)&stamp};
    f.fields[f.field_count++] = text_field(EXOB_FIELD_NATIVE_NAME, name);
    uint8_t wire[512];
    size_t n = 0;
    if (exob_encode(&f, wire, sizeof(wire), &n) != EXOB_ERROR_OK)
        return;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && observer_peer_matches(fd, uid))
        (void)send(fd, wire, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    close(fd);
}

void observer_submit(const char *path, uid_t uid, const char *name, const char *id,
                     const char *tracking) {
    int saved = errno;
    submit(path, uid, name, id, tracking);
    errno = saved;
}

static bool read_counter(int dir, uint64_t *seq) {
    int fd = openat(dir, "sequence", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    char buf[32];
    struct stat st;
    ssize_t n = read(fd, buf, sizeof(buf));
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
              (st.st_mode & 0077u) == 0 && n > 1 && n <= 21 && n == st.st_size &&
              buf[n - 1] == '\n';
    close(fd);
    if (!ok)
        return false;
    *seq = 0;
    for (ssize_t i = 0; i < n - 1; i++) {
        unsigned digit = (unsigned)(buf[i] - '0');
        if (digit > 9 || *seq > (UINT64_MAX - digit) / 10u)
            return false;
        *seq = *seq * 10u + digit;
    }
    return true;
}

/* Publish the high-water mark before sending. A crash may leave a gap, never a reuse. */
static bool reserve(int dir, uint64_t seq) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRIu64 "\n", seq);
    int fd =
        openat(dir, "sequence.new", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    bool ok = n > 0 && write(fd, buf, (size_t)n) == n && fsync(fd) == 0;
    return close(fd) == 0 && ok && renameat(dir, "sequence.new", dir, "sequence") == 0 &&
           fsync(dir) == 0;
}

static bool negotiate(observer_event_socket *state, const char *agent) {
    observer_socket_step(state, agent);
    if (state->fd >= 0 && !state->ready) {
        if (observer_readable(state->fd, 500))
            observer_socket_step(state, agent);
        if (!state->ready)
            observer_socket_close(state);
    }
    return state->ready;
}

int observer_forward(const char *directory, const char *agent) {
    int dir = observer_directory(directory);
    uint64_t seq;
    if (dir < 0 || flock(dir, LOCK_EX | LOCK_NB) < 0 || !read_counter(dir, &seq))
        return 1;
    int fd = openat(dir, "server_id", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return 1;
    char server[66];
    ssize_t len = read(fd, server, sizeof(server));
    close(fd);
    if (len < 2 || len > 65 || server[len - 1] != '\n')
        return 1;
    server[len - 1] = '\0';
    if (strspn(server, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._:@+-") !=
        (size_t)len - 1)
        return 1;
    int listener = observer_listener(dir, directory, "submit.sock");
    if (listener < 0)
        return 1;
    observer_event_socket state = OBSERVER_EVENT_SOCKET_INIT;
    state.offered = EXOB_CAP_EVENTS | EXOB_CAP_NATIVE_EVENTS | EXOB_CAP_TRACKING;
    for (;;) {
        int peer = observer_accept(listener);
        if (peer < 0)
            continue;
        uint8_t buf[512];
        ssize_t n = observer_readable(peer, 250)
                        ? recv(peer, buf, sizeof(buf), MSG_TRUNC | MSG_DONTWAIT)
                        : -1;
        close(peer);
        exob_frame in;
        if (n <= 0 || (size_t)n > sizeof(buf) ||
            exob_decode(buf, (size_t)n, &in) != EXOB_ERROR_OK ||
            in.type != EXOB_MSG_LOCAL_OBSERVATION || in.version.minor != EXOB_MINOR)
            continue;
        const exob_field *name = observer_field(&in, EXOB_FIELD_NATIVE_NAME);
        const exob_field *id = observer_field(&in, EXOB_FIELD_EXIM_ID);
        const exob_field *stamp = observer_field(&in, EXOB_FIELD_TIMESTAMP);
        if (!name || !stamp)
            continue;
        const bool accepted = name->length == sizeof("msg:accepted") - 1 &&
                              memcmp(name->value, "msg:accepted", name->length) == 0;
        uint64_t required = EXOB_CAP_EVENTS;
        if (!accepted)
            required |= EXOB_CAP_NATIVE_EVENTS;
        if ((accepted && !id) || !negotiate(&state, agent) ||
            (state.negotiated & required) != required)
            continue;
        if (seq == UINT64_MAX || !reserve(dir, seq + 1))
            return 1;
        ++seq;
        char key[96];
        (void)snprintf(key, sizeof(key), "%s:%" PRIu64, server, seq);
        exob_frame out = {.version = {EXOB_MAJOR, EXOB_MINOR},
                          .type = accepted ? EXOB_MSG_MESSAGE_ACCEPTED : EXOB_MSG_NATIVE_EVENT,
                          .sequence = seq};
        out.fields[out.field_count++] = text_field(EXOB_FIELD_SERVER_ID, server);
        const exob_field *tracking = observer_field(&in, EXOB_FIELD_TRACKING_ID);
        if (accepted && tracking && (state.negotiated & EXOB_CAP_TRACKING))
            out.fields[out.field_count++] = *tracking;
        if (id)
            out.fields[out.field_count++] = *id;
        out.fields[out.field_count++] = text_field(EXOB_FIELD_EVENT_ID, key);
        out.fields[out.field_count++] = *stamp;
        if (!accepted)
            out.fields[out.field_count++] = *name;
        if (!observer_send(state.fd, &out))
            observer_socket_close(&state);
    }
}
