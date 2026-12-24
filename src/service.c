/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "service.h"
#include "event_socket.h"
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { LOCAL_OBSERVATION_LIMIT = 5120 };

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

/* Only the event producer may still have the privileged delivery UID.
   Control requests always require the worker's own UID. */
static int accept_peer(int listener, bool submission) {
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd >= 0 && !observer_peer_matches(fd, geteuid()) &&
        !(submission && observer_peer_matches(fd, 0))) {
        close(fd);
        return -1;
    }
    return fd;
}

int observer_accept(int listener) { return accept_peer(listener, false); }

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

static bool submit(const char *path, uid_t uid, const char *name, const char *id,
                   const char *tracking, const char *details, const char *audit) {
    struct sockaddr_un addr = {0};
    struct timespec now;
    if (!address_for(&addr, path, "submit.sock") || clock_gettime(CLOCK_REALTIME, &now) < 0)
        return false;
    uint64_t stamp =
        htobe64((uint64_t)now.tv_sec * UINT64_C(1000000) + (uint64_t)now.tv_nsec / 1000u);
    exob_frame f = {.version = {EXOB_MAJOR, EXOB_MINOR}, .type = EXOB_MSG_LOCAL_OBSERVATION};
    if (tracking && *tracking)
        f.fields[f.field_count++] = text_field(EXOB_FIELD_TRACKING_ID, tracking);
    if (id && *id)
        f.fields[f.field_count++] = text_field(EXOB_FIELD_EXIM_ID, id);
    f.fields[f.field_count++] = (exob_field){EXOB_FIELD_TIMESTAMP, 8, (const uint8_t *)&stamp};
    f.fields[f.field_count++] = text_field(EXOB_FIELD_NATIVE_NAME, name);
    if (details && *details)
        f.fields[f.field_count++] = text_field(EXOB_FIELD_DETAILS, details);
    if (audit && *audit)
        f.fields[f.field_count++] = text_field(EXOB_FIELD_AUDIT, audit);
    uint8_t wire[LOCAL_OBSERVATION_LIMIT];
    size_t n = 0;
    if (exob_encode(&f, wire, sizeof(wire), &n) != EXOB_ERROR_OK)
        return false;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    bool sent = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
                observer_peer_matches(fd, uid) &&
                send(fd, wire, n, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)n;
    close(fd);
    return sent;
}

bool observer_submit(const char *path, uid_t uid, const char *name, const char *id,
                     const char *tracking, const char *details, const char *audit) {
    int saved = errno;
    bool sent = submit(path, uid, name, id, tracking, details, audit);
    errno = saved;
    return sent;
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

/* Replace name atomically through temp. A failed write removes only the file created
 * here, so a full disk cannot block later attempts. A crash still leaves temp behind. */
static bool publish_file(int dir, const char *temp, const char *name, const void *data, size_t size,
                         bool durable) {
    int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    bool ok = write(fd, data, size) == (ssize_t)size && (!durable || fsync(fd) == 0);
    if (close(fd) != 0 || !ok || renameat(dir, temp, dir, name) != 0) {
        (void)unlinkat(dir, temp, 0);
        return false;
    }
    return !durable || fsync(dir) == 0;
}

/* Publish the high-water mark before sending. A crash may leave a gap, never a reuse. */
static bool reserve(int dir, uint64_t seq) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRIu64 "\n", seq);
    return n > 0 && publish_file(dir, "sequence.new", "sequence", buf, (size_t)n, true);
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

/* REJECTED_LIMIT bounds the disk used if an incompatible agent rejects everything. */
enum { WAL_LIMIT = 16384, RECORD_MAX = 6144, REJECTED_LIMIT = 1024 };
typedef struct {
    uint64_t ids[WAL_LIMIT];
    size_t count, head, rejected;
    uint64_t dropped;
    time_t retry;
} backlog;

static int compare_id(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static bool recover(int dir, backlog *pending, uint64_t last) {
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    DIR *stream = fdopendir(fd);
    if (!stream) {
        close(fd);
        return false;
    }
    bool ok;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(stream);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        const char *name = entry->d_name;
        if (!strncmp(name, "rejected-", 9))
            ++pending->rejected;
        if (strncmp(name, "wal-", 4) != 0)
            continue;
        if (pending->count >= WAL_LIMIT || strlen(name) != 24 ||
            strspn(name + 4, "0123456789") != 20) {
            ok = false;
            break;
        }
        uint64_t id = strtoull(name + 4, NULL, 10);
        if (errno || !id || id > last) {
            ok = false;
            break;
        }
        pending->ids[pending->count++] = id;
    }
    closedir(stream);
    qsort(pending->ids, pending->count, sizeof(uint64_t), compare_id);
    return ok;
}

static bool persist(int dir, backlog *pending, const exob_frame *frame) {
    uint8_t bytes[RECORD_MAX];
    size_t n = 0;
    if (exob_encode(frame, bytes, sizeof(bytes), &n) != EXOB_ERROR_OK)
        return false;
    char path[32];
    (void)snprintf(path, sizeof(path), "wal-%020" PRIu64, frame->sequence);
    if (!publish_file(dir, "wal.new", path, bytes, n, true))
        return false;
    pending->ids[(pending->head + pending->count) % WAL_LIMIT] = frame->sequence;
    ++pending->count;
    return true;
}

typedef enum { REPLY_NONE, REPLY_ACCEPTED, REPLY_REJECTED } event_reply;

static event_reply read_reply(int peer, const char *server, uint64_t seq) {
    uint8_t buf[EXOB_HEADER_SIZE + EXOB_MAX_PAYLOAD];
    ssize_t n =
        observer_readable(peer, 1000) ? recv(peer, buf, sizeof(buf), MSG_TRUNC | MSG_DONTWAIT) : -1;
    exob_frame ack;
    if (n <= 0 || (size_t)n > sizeof(buf) || exob_decode(buf, (size_t)n, &ack) != EXOB_ERROR_OK ||
        ack.version.minor != EXOB_MINOR)
        return REPLY_NONE;
    const exob_field *code = observer_field(&ack, EXOB_FIELD_ERROR_CODE);
    if (ack.type == EXOB_MSG_ERROR && !observer_field(&ack, EXOB_FIELD_REQUEST_ID) && code) {
        const uint16_t permanent = htobe16(EXOB_ERROR_INVALID_REQUEST);
        return memcmp(code->value, &permanent, sizeof(permanent)) ? REPLY_NONE : REPLY_REJECTED;
    }
    if (ack.type != EXOB_MSG_EVENT_ACK)
        return REPLY_NONE;
    const exob_field *name = observer_field(&ack, EXOB_FIELD_SERVER_ID);
    const exob_field *number = observer_field(&ack, EXOB_FIELD_ACK_SEQUENCE);
    uint64_t expected = htobe64(seq);
    return name && number && name->length == strlen(server) &&
                   !memcmp(name->value, server, name->length) &&
                   !memcmp(number->value, &expected, 8)
               ? REPLY_ACCEPTED
               : REPLY_NONE;
}

static bool is_report(const exob_field *name) {
    return name && name->length == 10 &&
           (!memcmp(name->value, "report:dsn", 10) || !memcmp(name->value, "report:arf", 10));
}

static void acknowledge_report(int peer, const char *server, uint64_t seq) {
    uint64_t value = htobe64(seq);
    exob_frame ack = {.version = {EXOB_MAJOR, EXOB_MINOR}, .type = EXOB_MSG_EVENT_ACK};
    ack.fields[ack.field_count++] = text_field(EXOB_FIELD_SERVER_ID, server);
    ack.fields[ack.field_count++] =
        (exob_field){EXOB_FIELD_ACK_SEQUENCE, 8, (const uint8_t *)&value};
    (void)observer_send(peer, &ack);
}

static bool replay_one(int dir, backlog *pending, const char *server, observer_event_socket *state,
                       const char *agent) {
    uint64_t seq = pending->ids[pending->head];
    char path[32];
    (void)snprintf(path, sizeof(path), "wal-%020" PRIu64, seq);
    int fd = openat(dir, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    uint8_t buf[RECORD_MAX + 1];
    struct stat st;
    ssize_t n = read(fd, buf, sizeof(buf));
    bool ok = n > 0 && (size_t)n <= RECORD_MAX && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_uid == geteuid() && !(st.st_mode & 0077u) && st.st_size == n;
    close(fd);
    exob_frame frame;
    if (!ok || exob_decode(buf, (size_t)n, &frame) != EXOB_ERROR_OK ||
        frame.version.minor != EXOB_MINOR || frame.sequence != seq ||
        (frame.type != EXOB_MSG_NATIVE_EVENT && frame.type != EXOB_MSG_MESSAGE_ACCEPTED))
        return false;
    const exob_field *name = observer_field(&frame, EXOB_FIELD_SERVER_ID);
    if (!name || name->length != strlen(server) || memcmp(name->value, server, name->length) != 0)
        return false;
    uint64_t need = EXOB_CAP_EVENTS | EXOB_CAP_DURABLE_EVENTS;
    if (frame.type == EXOB_MSG_NATIVE_EVENT)
        need |= EXOB_CAP_NATIVE_EVENTS;
    if (observer_field(&frame, EXOB_FIELD_TRACKING_ID))
        need |= EXOB_CAP_TRACKING;
    if (observer_field(&frame, EXOB_FIELD_DETAILS))
        need |= EXOB_CAP_EVENT_DETAILS;
    if (observer_field(&frame, EXOB_FIELD_AUDIT))
        need |= EXOB_CAP_AUDIT_EVENTS;
    if (is_report(observer_field(&frame, EXOB_FIELD_NATIVE_NAME)))
        need |= EXOB_CAP_AUDIT_REPORTS;
    event_reply reply = REPLY_NONE;
    if (negotiate(state, agent) && (state->negotiated & need) == need &&
        observer_send(state->fd, &frame))
        reply = read_reply(state->fd, server, seq);
    if (reply != REPLY_ACCEPTED)
        observer_socket_close(state);
    if (reply == REPLY_NONE || (reply == REPLY_REJECTED && pending->rejected >= REJECTED_LIMIT)) {
        pending->retry = time(NULL) + 1;
        return true;
    }
    if (reply == REPLY_REJECTED) {
        /* Replay is ordered, so a record the agent never accepts would hold back the rest. */
        char aside[32];
        (void)snprintf(aside, sizeof(aside), "rejected-%020" PRIu64, seq);
        if (renameat(dir, path, dir, aside) < 0)
            return false;
        ++pending->rejected;
    } else if (unlinkat(dir, path, 0) < 0)
        return false;
    if (fsync(dir) < 0)
        return false;
    pending->head = (pending->head + 1) % WAL_LIMIT;
    --pending->count;
    return true;
}

static void report_backlog(int dir, const backlog *pending) {
    char status[96];
    int n = snprintf(status, sizeof(status), "%zu %" PRIu64 " %lld %zu\n", pending->count,
                     pending->dropped, (long long)time(NULL), pending->rejected);
    if (n > 0)
        (void)publish_file(dir, "events.tmp", "events.status", status, (size_t)n, false);
}

int observer_forward(const char *directory, const char *agent, bool durable, bool reports) {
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
    backlog pending = {0};
    if (!recover(dir, &pending, seq) || (!durable && pending.count))
        return 1;
    (void)unlinkat(dir, "events.tmp", 0);
    int listener = observer_listener(dir, directory, "submit.sock");
    if (listener < 0)
        return 1;
    observer_event_socket state = OBSERVER_EVENT_SOCKET_INIT;
    state.offered =
        EXOB_CAP_EVENTS | EXOB_CAP_NATIVE_EVENTS | EXOB_CAP_TRACKING | EXOB_CAP_EVENT_DETAILS;
    /* Previously accepted reports still need to drain after collection is disabled. */
    if (durable)
        state.offered |= EXOB_CAP_DURABLE_EVENTS | EXOB_CAP_AUDIT_EVENTS | EXOB_CAP_AUDIT_REPORTS;
    time_t last_report = 0;
    for (;;) {
        time_t now = time(NULL);
        if (now != last_report) {
            report_backlog(dir, &pending);
            last_report = now;
        }
        if (pending.count && now >= pending.retry &&
            !replay_one(dir, &pending, server, &state, agent))
            return 1;
        if (!observer_readable(listener, pending.count && now >= pending.retry ? 0 : 500))
            continue;
        int peer = accept_peer(listener, true);
        if (peer < 0)
            continue;
        uint8_t buf[LOCAL_OBSERVATION_LIMIT];
        ssize_t n = observer_readable(peer, 250)
                        ? recv(peer, buf, sizeof(buf), MSG_TRUNC | MSG_DONTWAIT)
                        : -1;
        exob_frame in;
        if (n <= 0 || (size_t)n > sizeof(buf) ||
            exob_decode(buf, (size_t)n, &in) != EXOB_ERROR_OK ||
            in.type != EXOB_MSG_LOCAL_OBSERVATION || in.version.minor != EXOB_MINOR) {
            close(peer);
            continue;
        }
        const exob_field *name = observer_field(&in, EXOB_FIELD_NATIVE_NAME);
        const exob_field *id = observer_field(&in, EXOB_FIELD_EXIM_ID);
        const exob_field *stamp = observer_field(&in, EXOB_FIELD_TIMESTAMP);
        if (!name || !stamp) {
            close(peer);
            continue;
        }
        const bool report = is_report(name);
        const bool accepted = name->length == sizeof("msg:accepted") - 1 &&
                              memcmp(name->value, "msg:accepted", name->length) == 0;
        uint64_t required = EXOB_CAP_EVENTS;
        if (!accepted)
            required |= EXOB_CAP_NATIVE_EVENTS;
        const exob_field *audit = observer_field(&in, EXOB_FIELD_AUDIT);
        if ((report && (!reports || !id || !audit)) || (audit && !durable) || (accepted && !id) ||
            pending.count == WAL_LIMIT ||
            (!durable &&
             (!negotiate(&state, agent) || (state.negotiated & required) != required))) {
            close(peer);
            ++pending.dropped;
            continue;
        }
        if (seq == UINT64_MAX || !reserve(dir, seq + 1)) {
            close(peer);
            return 1;
        }
        ++seq;
        char key[96];
        (void)snprintf(key, sizeof(key), "%s:%" PRIu64, server, seq);
        exob_frame out = {.version = {EXOB_MAJOR, EXOB_MINOR},
                          .type = accepted ? EXOB_MSG_MESSAGE_ACCEPTED : EXOB_MSG_NATIVE_EVENT,
                          .sequence = seq};
        out.fields[out.field_count++] = text_field(EXOB_FIELD_SERVER_ID, server);
        const exob_field *tracking = observer_field(&in, EXOB_FIELD_TRACKING_ID);
        if (accepted && tracking && (durable || (state.negotiated & EXOB_CAP_TRACKING)))
            out.fields[out.field_count++] = *tracking;
        if (id)
            out.fields[out.field_count++] = *id;
        out.fields[out.field_count++] = text_field(EXOB_FIELD_EVENT_ID, key);
        out.fields[out.field_count++] = *stamp;
        if (!accepted)
            out.fields[out.field_count++] = *name;
        const exob_field *details = observer_field(&in, EXOB_FIELD_DETAILS);
        if (details && (durable || (state.negotiated & EXOB_CAP_EVENT_DETAILS)))
            out.fields[out.field_count++] = *details;
        if (audit)
            out.fields[out.field_count++] = *audit;
        if (durable) {
            if (!persist(dir, &pending, &out)) {
                close(peer);
                return 1;
            }
            if (report)
                acknowledge_report(peer, server, seq);
        } else if (!observer_send(state.fd, &out)) {
            ++pending.dropped;
            observer_socket_close(&state);
        }
        close(peer);
    }
}
