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
    /* Exim cannot wait. The events of a burst queue here while the worker syncs each one. */
    if (rc < 0 || listen(fd, SOMAXCONN) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Only the event producer may still have the privileged delivery UID.
   Control requests always require the worker's own UID. */
static int accept_peer(int listener, bool submission) {
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) {
        /* Without free descriptors the peer stays queued, and accept4 fails again at once. */
        (void)poll(NULL, 0, 100);
        return -1;
    }
    if (!observer_peer_matches(fd, geteuid()) && !(submission && observer_peer_matches(fd, 0))) {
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

static bool field_is(const exob_field *field, const char *value) {
    return field && field->length == strlen(value) && !memcmp(field->value, value, field->length);
}

uint16_t observer_receive(int fd, uint8_t *wire, size_t cap, exob_frame *frame) {
    ssize_t n = recv(fd, wire, cap, MSG_TRUNC | MSG_DONTWAIT);
    if (n <= 0 || (size_t)n > cap)
        return EXOB_ERROR_INVALID_FRAME;
    uint16_t rc = exob_decode(wire, (size_t)n, frame);
    return !rc && frame->version.minor != EXOB_MINOR ? EXOB_ERROR_UNSUPPORTED_VERSION : rc;
}

bool observer_send(int fd, const exob_frame *frame) {
    uint8_t wire[EXOB_MAX_FRAME];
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
    uint8_t wire[EXOB_LOCAL_AUDIT_MAX_FRAME];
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

/* Read a whole file that only the worker's account can access, or return -1. */
static ssize_t read_private(int dir, const char *name, void *buf, size_t cap) {
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return -1;
    struct stat st;
    ssize_t n = read(fd, buf, cap);
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
              (st.st_mode & 0077u) == 0 && n == st.st_size;
    close(fd);
    return ok ? n : -1;
}

static bool read_counter(int dir, uint64_t *seq) {
    char buf[32];
    ssize_t n = read_private(dir, "sequence", buf, sizeof(buf));
    if (n < 2 || n > 21 || buf[n - 1] != '\n')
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
    const bool open = state->ready;
    observer_socket_step(state, agent);
    /* The agent may have closed an idle session after the last event. */
    if (open && !state->ready)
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
enum { WAL_LIMIT = 16384, RECORD_MAX = 6144, REJECTED_LIMIT = 1024, RECORD_NAME = 32 };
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

static void record_name(char name[RECORD_NAME], const char *state, uint64_t seq) {
    (void)snprintf(name, RECORD_NAME, "%s-%020" PRIu64, state, seq);
}

static bool persist(int dir, backlog *pending, const exob_frame *frame) {
    uint8_t bytes[RECORD_MAX];
    size_t n = 0;
    if (exob_encode(frame, bytes, sizeof(bytes), &n) != EXOB_ERROR_OK)
        return false;
    char path[RECORD_NAME];
    record_name(path, "wal", frame->sequence);
    if (!publish_file(dir, "wal.new", path, bytes, n, true))
        return false;
    pending->ids[(pending->head + pending->count) % WAL_LIMIT] = frame->sequence;
    ++pending->count;
    return true;
}

typedef enum { REPLY_NONE, REPLY_ACCEPTED, REPLY_REJECTED } event_reply;

static event_reply read_reply(int peer, const char *server, uint64_t seq) {
    uint8_t buf[EXOB_MAX_FRAME];
    exob_frame ack;
    if (!observer_readable(peer, 1000) ||
        observer_receive(peer, buf, sizeof(buf), &ack) != EXOB_ERROR_OK)
        return REPLY_NONE;
    const exob_field *code = observer_field(&ack, EXOB_FIELD_ERROR_CODE);
    if (ack.type == EXOB_MSG_ERROR && !observer_field(&ack, EXOB_FIELD_REQUEST_ID) && code) {
        const uint16_t permanent = htobe16(EXOB_ERROR_INVALID_REQUEST);
        return memcmp(code->value, &permanent, sizeof(permanent)) ? REPLY_NONE : REPLY_REJECTED;
    }
    if (ack.type != EXOB_MSG_EVENT_ACK)
        return REPLY_NONE;
    const exob_field *number = observer_field(&ack, EXOB_FIELD_ACK_SEQUENCE);
    uint64_t expected = htobe64(seq);
    return field_is(observer_field(&ack, EXOB_FIELD_SERVER_ID), server) && number &&
                   !memcmp(number->value, &expected, 8)
               ? REPLY_ACCEPTED
               : REPLY_NONE;
}

static bool is_report(const exob_field *name) {
    return field_is(name, "report:dsn") || field_is(name, "report:arf");
}

static void acknowledge_report(int peer, const char *server, uint64_t seq) {
    uint64_t value = htobe64(seq);
    exob_frame ack = {.version = {EXOB_MAJOR, EXOB_MINOR}, .type = EXOB_MSG_EVENT_ACK};
    ack.fields[ack.field_count++] = text_field(EXOB_FIELD_SERVER_ID, server);
    ack.fields[ack.field_count++] =
        (exob_field){EXOB_FIELD_ACK_SEQUENCE, 8, (const uint8_t *)&value};
    (void)observer_send(peer, &ack);
}

/* The original record needs every capability that its fields use. */
static uint64_t durable_capabilities(const exob_frame *frame) {
    uint64_t need = EXOB_CAP_EVENTS | EXOB_CAP_DURABLE_EVENTS;
    if (frame->type == EXOB_MSG_NATIVE_EVENT)
        need |= EXOB_CAP_NATIVE_EVENTS;
    if (observer_field(frame, EXOB_FIELD_TRACKING_ID))
        need |= EXOB_CAP_TRACKING;
    if (observer_field(frame, EXOB_FIELD_DETAILS))
        need |= EXOB_CAP_EVENT_DETAILS;
    if (observer_field(frame, EXOB_FIELD_AUDIT))
        need |= EXOB_CAP_AUDIT_EVENTS;
    if (is_report(observer_field(frame, EXOB_FIELD_NATIVE_NAME)))
        need |= EXOB_CAP_AUDIT_REPORTS;
    return need;
}

/* Seconds that no clock step can change. */
static time_t uptime(void) {
    struct timespec now = {0};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static bool replay_one(int dir, backlog *pending, const char *server, observer_event_socket *state,
                       const char *agent) {
    uint64_t seq = pending->ids[pending->head];
    char path[RECORD_NAME];
    record_name(path, "wal", seq);
    uint8_t buf[RECORD_MAX + 1];
    ssize_t n = read_private(dir, path, buf, sizeof(buf));
    exob_frame frame;
    if (n < 1 || n > RECORD_MAX || exob_decode(buf, (size_t)n, &frame) != EXOB_ERROR_OK ||
        frame.version.minor != EXOB_MINOR || frame.sequence != seq ||
        (frame.type != EXOB_MSG_NATIVE_EVENT && frame.type != EXOB_MSG_MESSAGE_ACCEPTED) ||
        !field_is(observer_field(&frame, EXOB_FIELD_SERVER_ID), server))
        return false;
    const uint64_t need = durable_capabilities(&frame);
    event_reply reply = REPLY_NONE;
    if (negotiate(state, agent) && (state->negotiated & need) == need &&
        observer_send(state->fd, &frame))
        reply = read_reply(state->fd, server, seq);
    if (reply != REPLY_ACCEPTED)
        observer_socket_close(state);
    if (reply == REPLY_NONE || (reply == REPLY_REJECTED && pending->rejected >= REJECTED_LIMIT)) {
        pending->retry = uptime() + 1;
        return true;
    }
    if (reply == REPLY_REJECTED) {
        /* Replay is ordered, so a record the agent never accepts would hold back the rest. */
        char aside[RECORD_NAME];
        record_name(aside, "rejected", seq);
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

/* An identifier of up to 64 bytes and its line feed, with room to notice a longer one. */
enum { SERVER_SIZE = 66 };

static bool read_server(int dir, char server[SERVER_SIZE]) {
    int fd = openat(dir, "server_id", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return false;
    ssize_t len = read(fd, server, SERVER_SIZE);
    close(fd);
    if (len < 2 || len == SERVER_SIZE || server[len - 1] != '\n')
        return false;
    server[len - 1] = '\0';
    return strspn(server, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._:@+-") ==
           (size_t)len - 1;
}

typedef struct {
    int dir;
    const char *agent;
    bool durable, reports;
    char server[SERVER_SIZE];
    uint64_t seq;
    backlog pending;
    observer_event_socket state;
} worker;

/* Whether the worker can store or forward this submission now. */
static bool admit(worker *w, const exob_field *name, const exob_field *id, bool audit) {
    const bool accepted = field_is(name, "msg:accepted");
    if (w->pending.count == WAL_LIMIT || (accepted && !id) || (audit && !w->durable) ||
        (is_report(name) && (!w->reports || !id || !audit)))
        return false;
    if (w->durable)
        return true;
    const uint64_t required = EXOB_CAP_EVENTS | (accepted ? 0 : EXOB_CAP_NATIVE_EVENTS);
    return negotiate(&w->state, w->agent) && (w->state.negotiated & required) == required;
}

/* Take one submission from peer. Return false only when the worker cannot go on. */
static bool collect(worker *w, int peer) {
    uint8_t buf[EXOB_LOCAL_AUDIT_MAX_FRAME];
    exob_frame in;
    if (!observer_readable(peer, 250) ||
        observer_receive(peer, buf, sizeof(buf), &in) != EXOB_ERROR_OK ||
        in.type != EXOB_MSG_LOCAL_OBSERVATION)
        return true;
    const exob_field *name = observer_field(&in, EXOB_FIELD_NATIVE_NAME);
    const exob_field *id = observer_field(&in, EXOB_FIELD_EXIM_ID);
    const exob_field *stamp = observer_field(&in, EXOB_FIELD_TIMESTAMP);
    if (!name || !stamp)
        return true;
    const exob_field *audit = observer_field(&in, EXOB_FIELD_AUDIT);
    if (!admit(w, name, id, audit != NULL)) {
        ++w->pending.dropped;
        return true;
    }
    if (w->seq == UINT64_MAX || !reserve(w->dir, w->seq + 1))
        return false;
    ++w->seq;
    char key[96];
    (void)snprintf(key, sizeof(key), "%s:%" PRIu64, w->server, w->seq);
    const bool accepted = field_is(name, "msg:accepted");
    exob_frame out = {.version = {EXOB_MAJOR, EXOB_MINOR},
                      .type = accepted ? EXOB_MSG_MESSAGE_ACCEPTED : EXOB_MSG_NATIVE_EVENT,
                      .sequence = w->seq};
    out.fields[out.field_count++] = text_field(EXOB_FIELD_SERVER_ID, w->server);
    const exob_field *tracking = observer_field(&in, EXOB_FIELD_TRACKING_ID);
    if (accepted && tracking && (w->durable || (w->state.negotiated & EXOB_CAP_TRACKING)))
        out.fields[out.field_count++] = *tracking;
    if (id)
        out.fields[out.field_count++] = *id;
    out.fields[out.field_count++] = text_field(EXOB_FIELD_EVENT_ID, key);
    out.fields[out.field_count++] = *stamp;
    if (!accepted)
        out.fields[out.field_count++] = *name;
    const exob_field *details = observer_field(&in, EXOB_FIELD_DETAILS);
    if (details && (w->durable || (w->state.negotiated & EXOB_CAP_EVENT_DETAILS)))
        out.fields[out.field_count++] = *details;
    if (audit)
        out.fields[out.field_count++] = *audit;
    if (w->durable) {
        if (!persist(w->dir, &w->pending, &out))
            return false;
        if (is_report(name))
            acknowledge_report(peer, w->server, w->seq);
    } else if (!observer_send(w->state.fd, &out)) {
        ++w->pending.dropped;
        observer_socket_close(&w->state);
    }
    return true;
}

int observer_forward(const char *directory, const char *agent, bool durable, bool reports) {
    worker w = {.dir = observer_directory(directory),
                .agent = agent,
                .durable = durable,
                .reports = reports,
                .state = OBSERVER_EVENT_SOCKET_INIT};
    backlog *pending = &w.pending;
    if (w.dir < 0 || flock(w.dir, LOCK_EX | LOCK_NB) < 0 || !read_counter(w.dir, &w.seq) ||
        !read_server(w.dir, w.server) || !recover(w.dir, pending, w.seq) ||
        (!durable && pending->count))
        return 1;
    (void)unlinkat(w.dir, "events.tmp", 0);
    int listener = observer_listener(w.dir, directory, "submit.sock");
    if (listener < 0)
        return 1;
    w.state.offered =
        EXOB_CAP_EVENTS | EXOB_CAP_NATIVE_EVENTS | EXOB_CAP_TRACKING | EXOB_CAP_EVENT_DETAILS;
    /* Previously accepted reports still need to drain after collection is disabled. */
    if (durable)
        w.state.offered |= EXOB_CAP_DURABLE_EVENTS | EXOB_CAP_AUDIT_EVENTS | EXOB_CAP_AUDIT_REPORTS;
    time_t last_report = 0;
    for (;;) {
        time_t now = uptime();
        if (now != last_report) {
            report_backlog(w.dir, pending);
            last_report = now;
        }
        if (pending->count && now >= pending->retry &&
            !replay_one(w.dir, pending, w.server, &w.state, agent))
            return 1;
        if (!observer_readable(listener, pending->count && now >= pending->retry ? 0 : 500))
            continue;
        int peer = accept_peer(listener, true);
        if (peer < 0)
            continue;
        bool healthy = collect(&w, peer);
        close(peer);
        if (!healthy)
            return 1;
    }
}
