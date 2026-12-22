/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "exim.h"
#include "service.h"
#include <dirent.h>
#include <endian.h>
#include <inttypes.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>

enum { PAGE_LIMIT = 128, CHUNK_LIMIT = 32768 };
typedef struct {
    exob_frame frame;
    uint64_t number;
    uint8_t frozen;
    uint8_t bytes[CHUNK_LIMIT];
} reply;

static uint64_t read_number(const exob_field *field) {
    uint64_t value;
    memcpy(&value, field->value, sizeof(value));
    return be64toh(value);
}

static void add_field(reply *out, uint16_t tag, const void *value, size_t length) {
    out->frame.fields[out->frame.field_count++] = (exob_field){tag, (uint16_t)length, value};
}

static void send_error(int peer, const exob_field *request, uint16_t code) {
    exob_frame err = {.version = {EXOB_MAJOR, EXOB_MINOR}, .type = EXOB_MSG_ERROR};
    if (request)
        err.fields[err.field_count++] = *request;
    uint16_t wire = htobe16(code);
    err.fields[err.field_count++] = (exob_field){EXOB_FIELD_ERROR_CODE, 2, (const uint8_t *)&wire};
    (void)observer_send(peer, &err);
}

static bool read_packet(int peer, uint8_t *wire, exob_frame *frame) {
    if (!observer_readable(peer, 2000))
        return false;
    size_t cap = EXOB_HEADER_SIZE + EXOB_MAX_PAYLOAD;
    ssize_t n = recv(peer, wire, cap, MSG_TRUNC | MSG_DONTWAIT);
    uint16_t rc =
        n <= 0 || (size_t)n > cap ? EXOB_ERROR_INVALID_FRAME : exob_decode(wire, (size_t)n, frame);
    if (!rc && frame->version.minor != EXOB_MINOR)
        rc = EXOB_ERROR_UNSUPPORTED_VERSION;
    if (rc)
        send_error(peer, NULL, rc);
    return !rc;
}

static bool handshake(int peer, uint64_t *caps) {
    uint8_t wire[EXOB_HEADER_SIZE + EXOB_MAX_PAYLOAD];
    exob_frame in;
    if (!read_packet(peer, wire, &in))
        return false;
    if (in.type != EXOB_MSG_HELLO) {
        send_error(peer, NULL, EXOB_ERROR_INVALID_REQUEST);
        return false;
    }
    const uint8_t *low = observer_field(&in, EXOB_FIELD_MIN_VERSION)->value;
    const uint8_t *high = observer_field(&in, EXOB_FIELD_MAX_VERSION)->value;
    exob_range offered = {{low[0], low[1]}, {high[0], high[1]}};
    exob_version version = {EXOB_MAJOR, EXOB_MINOR};
    exob_range local = {version, version};
    uint16_t rc =
        exob_negotiate(offered, local, read_number(observer_field(&in, EXOB_FIELD_CAPABILITIES)),
                       *caps, &version, caps);
    if (rc) {
        send_error(peer, NULL, rc);
        return false;
    }
    uint8_t selected[] = {version.major, version.minor};
    uint64_t bits = htobe64(*caps);
    exob_frame ack = {.version = version,
                      .type = EXOB_MSG_HELLO_ACK,
                      .field_count = 2,
                      .fields = {{EXOB_FIELD_SELECTED_VERSION, 2, selected},
                                 {EXOB_FIELD_CAPABILITIES, 8, (const uint8_t *)&bits}}};
    return observer_send(peer, &ack);
}

typedef struct {
    uint64_t messages, frozen, bytes, oldest, skipped;
} queue_stats;

typedef struct {
    queue_stats *stats;
    size_t count, limit;
    const char *after;
    char ids[PAGE_LIMIT][MESSAGE_ID_LENGTH + 1];
} queue_page;

/* Like queue_list, inspect atomic header snapshots and release each parser pool. */
static void sample_message(queue_stats *stats, int fd, char subdir, const char *id) {
    uschar name[MESSAGE_ID_LENGTH + 3];
    struct stat st;
    ++stats->messages;
    (void)snprintf((char *)name, sizeof(name), "%s-D", id);
    unsigned start = spool_data_start_offset(CUS id);
    if (fstatat(fd, (const char *)name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)start) {
        ++stats->skipped;
        return;
    }
    uint64_t bytes = (uint64_t)st.st_size - start;
    name[strlen(id) + 1] = 'H';
    message_subdir[0] = (uschar)subdir;
    message_subdir[1] = 0;
    rmark mark = store_mark();
    if (fstatat(fd, (const char *)name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode) ||
        spool_read_header(name, FALSE, TRUE) != spool_read_OK)
        ++stats->skipped;
    else {
        stats->bytes += bytes;
        if (f.deliver_freeze)
            ++stats->frozen;
        if (message_age > 0 && (uint64_t)message_age > stats->oldest)
            stats->oldest = (uint64_t)message_age;
    }
    spool_clear_header_globals();
    store_reset(mark);
}

/* Keep just the first page after the cursor, regardless of spool size or readdir order. */
static void collect_id(queue_page *page, int fd, char subdir, const char *name) {
    size_t len = strlen(name);
    if ((len != MESSAGE_ID_LENGTH + 2 && len != MESSAGE_ID_LENGTH_OLD + 2) ||
        strcmp(name + len - 2, "-H"))
        return;
    char id[MESSAGE_ID_LENGTH + 1];
    memcpy(id, name, len - 2);
    id[len - 2] = 0;
    /* Exim regex_match allocates match data in its pool on every call. */
    size_t dash = MESSAGE_ID_TIME_LEN + 1 +
                  (len == MESSAGE_ID_LENGTH + 2 ? MESSAGE_ID_PID_LEN : MESSAGE_ID_PID_LEN_OLD);
    for (size_t i = 0; i < len - 2; ++i) {
        if (i == MESSAGE_ID_TIME_LEN || i == dash) {
            if (id[i] != '-')
                return;
        } else if (!isalnum((unsigned char)id[i]))
            return;
    }
    if (page->stats) {
        sample_message(page->stats, fd, subdir, id);
        return;
    }
    if (strcmp(id, page->after) <= 0)
        return;
    size_t pos = 0;
    while (pos < page->count && strcmp(page->ids[pos], id) < 0)
        ++pos;
    if (pos == page->limit || (pos < page->count && !strcmp(page->ids[pos], id)))
        return;
    if (page->count < page->limit)
        ++page->count;
    if (pos + 1 < page->count)
        memmove(page->ids[pos + 1], page->ids[pos], (page->count - pos - 1) * sizeof(page->ids[0]));
    memcpy(page->ids[pos], id, len - 1);
}

static bool scan_queue(int fd, queue_page *page, char subdir) {
    DIR *stream = fdopendir(fd);
    if (!stream) {
        close(fd);
        return false;
    }
    bool ok;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(stream);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        const char *name = entry->d_name;
        if (!subdir && strlen(name) == 1 && isalnum((unsigned char)name[0])) {
            int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (sub < 0 && errno == ENOENT)
                continue;
            if (sub < 0 || !scan_queue(sub, page, name[0])) {
                ok = false;
                break;
            }
        } else
            collect_id(page, fd, subdir, name);
    }
    closedir(stream);
    return ok;
}

static uint16_t list_queue(reply *out, const char *after, uint64_t limit) {
    if (limit > PAGE_LIMIT)
        return EXOB_ERROR_INVALID_REQUEST;
    queue_stats stats = {0};
    queue_page page = {.stats = out->frame.type == EXOB_MSG_QUEUE_STATS_RESPONSE ? &stats : NULL,
                       .limit = (size_t)limit,
                       .after = after};
    int fd = open((const char *)spool_sname(CUS "input", CUS ""),
                  O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 ? errno != ENOENT : !scan_queue(fd, &page, 0))
        return EXOB_ERROR_TEMPORARY_ERROR;
    if (page.stats) {
        struct statvfs space;
        if (statvfs((const char *)spool_directory, &space) < 0)
            return EXOB_ERROR_TEMPORARY_ERROR;
        int n = snprintf((char *)out->bytes, sizeof(out->bytes),
                         "{\"messages\":%" PRIu64 ",\"frozen\":%" PRIu64 ",\"body_bytes\":%" PRIu64
                         ",\"oldest_seconds\":%" PRIu64 ",\"skipped\":%" PRIu64
                         ",\"spool_free_bytes\":%" PRIu64 ",\"spool_free_inodes\":%" PRIu64 "}",
                         stats.messages, stats.frozen, stats.bytes, stats.oldest, stats.skipped,
                         (uint64_t)space.f_bavail * space.f_frsize, (uint64_t)space.f_favail);
        if (n < 0 || (size_t)n >= sizeof(out->bytes))
            return EXOB_ERROR_INTERNAL_ERROR;
        add_field(out, EXOB_FIELD_DATA, out->bytes, (size_t)n);
        return EXOB_ERROR_OK;
    }
    size_t len = 0, last = 0;
    for (size_t i = 0; i < page.count; ++i) {
        last = len;
        size_t size = strlen(page.ids[i]);
        memcpy(out->bytes + len, page.ids[i], size);
        len += size;
        out->bytes[len++] = '\n';
    }
    add_field(out, EXOB_FIELD_DATA, out->bytes, len);
    if (page.count == page.limit)
        add_field(out, EXOB_FIELD_CURSOR, out->bytes + last, len - last - 1);
    return EXOB_ERROR_OK;
}

static size_t read_headers(uint8_t *buf, uint64_t offset, size_t limit) {
    size_t used = 0;
    for (const header_line *h = header_list; h && used < limit; h = h->next) {
        if (h->type == htype_old || h->slen <= 0)
            continue;
        size_t len = (size_t)h->slen;
        if (offset >= len) {
            offset -= len;
            continue;
        }
        len -= (size_t)offset;
        if (len > limit - used)
            len = limit - used;
        memcpy(buf + used, h->text + offset, len);
        used += len;
        offset = 0;
    }
    return used;
}

/* Each request owns a fresh process. Keep the data lock through the response. */
static uint16_t inspect_message(reply *out, uint16_t kind, const uschar *id, uint64_t offset,
                                uint64_t limit) {
    if (limit > CHUNK_LIMIT)
        return EXOB_ERROR_INVALID_REQUEST;
    int fd = spool_open_datafile(id);
    if (fd < 0) {
        if (!errno)
            return EXOB_ERROR_MESSAGE_BUSY;
        return errno == ENOENT ? EXOB_ERROR_MESSAGE_NOT_FOUND : EXOB_ERROR_TEMPORARY_ERROR;
    }
    struct stat st;
    uint64_t start = spool_data_start_offset(id);
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)start)
        return EXOB_ERROR_TEMPORARY_ERROR;
    uschar name[MESSAGE_ID_LENGTH + 3];
    (void)snprintf((char *)name, sizeof(name), "%s-H", id);
    const uschar *path = spool_fname(CUS "input", message_subdir, name, CUS "");
    struct stat header_stat;
    if (lstat((const char *)path, &header_stat) < 0 || !S_ISREG(header_stat.st_mode) ||
        spool_read_header(name, kind == EXOB_MSG_MESSAGE_GET_HEADERS, TRUE) != spool_read_OK)
        return EXOB_ERROR_TEMPORARY_ERROR;
    if (kind == EXOB_MSG_MESSAGE_ENVELOPE || kind == EXOB_MSG_QUEUE_PENDING) {
        const uschar *journal = spool_fname(CUS "input", message_subdir, id, CUS "-J");
        if (lstat((const char *)journal, &header_stat) == 0 || errno != ENOENT)
            return EXOB_ERROR_MESSAGE_BUSY;
        if (!sender_address || strpbrk((const char *)sender_address, "\r\n"))
            return EXOB_ERROR_INVALID_REQUEST;
        int n = snprintf((char *)out->bytes, sizeof(out->bytes), "%lld\n%s\n",
                         (long long)received_time.tv_sec, sender_address);
        if (n < 0 || (size_t)n >= sizeof(out->bytes))
            return EXOB_ERROR_TEMPORARY_ERROR;
        size_t used = (size_t)n;
        for (int i = 0; i < recipients_count; ++i) {
            const uschar *recipient = recipients_list[i].address;
            if (strpbrk((const char *)recipient, "\r\n"))
                return EXOB_ERROR_INVALID_REQUEST;
            bool done = tree_search(tree_nonrecipients, recipient) != NULL;
            if (kind == EXOB_MSG_QUEUE_PENDING && done)
                continue;
            n = snprintf((char *)out->bytes + used, sizeof(out->bytes) - used, "%d%s\n",
                         done ? 1 : 0, recipient);
            if (n < 0 || (size_t)n >= sizeof(out->bytes) - used)
                return EXOB_ERROR_TEMPORARY_ERROR;
            used += (size_t)n;
        }
        add_field(out, EXOB_FIELD_DATA, out->bytes, used);
        if (kind == EXOB_MSG_MESSAGE_ENVELOPE)
            return EXOB_ERROR_OK;
    }
    if (kind == EXOB_MSG_QUEUE_GET || kind == EXOB_MSG_QUEUE_PENDING) {
        out->frozen = f.deliver_freeze ? 1 : 0;
        out->number = htobe64((uint64_t)st.st_size - start);
        add_field(out, EXOB_FIELD_FROZEN, &out->frozen, 1);
        add_field(out, EXOB_FIELD_BODY_SIZE, &out->number, 8);
        return EXOB_ERROR_OK;
    }
    size_t len = 0;
    if (kind == EXOB_MSG_MESSAGE_GET_HEADERS) {
        len = read_headers(out->bytes, offset, (size_t)limit);
    } else {
        if (kind == EXOB_MSG_MESSAGE_GET_LOG) {
            path = spool_fname(CUS "msglog", message_subdir, id, CUS "");
            fd = open((const char *)path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0)
                return errno == ENOENT ? EXOB_ERROR_MESSAGE_NOT_FOUND : EXOB_ERROR_TEMPORARY_ERROR;
            if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
                return EXOB_ERROR_TEMPORARY_ERROR;
            start = 0;
        }
        if (offset < (uint64_t)st.st_size - start) {
            ssize_t n = pread(fd, out->bytes, (size_t)limit, (off_t)(start + offset));
            if (n < 0)
                return EXOB_ERROR_TEMPORARY_ERROR;
            len = (size_t)n;
        }
    }
    add_field(out, EXOB_FIELD_DATA, out->bytes, len);
    return EXOB_ERROR_OK;
}

static bool daemon_snapshot(int *smtp, int *maximum, int *runners, long *pid, long long *started) {
    if (!notifier_socket || !*notifier_socket)
        return false;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    ssize_t len = daemon_notifier_sockname(&addr);
    if (len <= 0 || (size_t)len >= sizeof(addr))
        return false;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return false;
    unsigned char code = NOTIFY_OBSERVER_STATUS;
    /* Linux autobinds an abstract return address when SO_PASSCRED is enabled. */
    bool ok = setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0 &&
              connect(fd, (struct sockaddr *)&addr, (socklen_t)len) == 0 &&
              send(fd, &code, 1, MSG_NOSIGNAL) == 1 && observer_readable(fd, 300);
    char buf[128] = {0};
    union {
        struct cmsghdr align;
        unsigned char data[CMSG_SPACE(sizeof(struct ucred))];
    } cred;
    struct iovec vec = {buf, sizeof(buf) - 1};
    struct msghdr msg = {.msg_iov = &vec,
                         .msg_iovlen = 1,
                         .msg_control = cred.data,
                         .msg_controllen = sizeof(cred.data)};
    ok = ok && recvmsg(fd, &msg, MSG_DONTWAIT) > 0 && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
    close(fd);
    if (!ok)
        return false;
    struct cmsghdr *cp = CMSG_FIRSTHDR(&msg);
    if (!cp || cp->cmsg_level != SOL_SOCKET || cp->cmsg_type != SCM_CREDENTIALS ||
        cp->cmsg_len < CMSG_LEN(sizeof(struct ucred)))
        return false;
    struct ucred *peer = (struct ucred *)CMSG_DATA(cp);
    return peer->uid == exim_uid &&
           sscanf(buf, "%d %d %d %ld %lld", smtp, maximum, runners, pid, started) == 5 &&
           *pid == peer->pid;
}

static bool driver_names(char *buf, size_t cap, const driver_instance *driver) {
    size_t pos = 0;
    for (; driver; driver = driver->next) {
        const char *name = (const char *)driver->name;
        if (strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") !=
            strlen(name))
            return false;
        int n = snprintf(buf + pos, cap - pos, "%s\"%s\"", pos ? "," : "", name);
        if (n < 0 || (size_t)n >= cap - pos)
            return false;
        pos += (size_t)n;
    }
    return true;
}

static uint16_t diagnostics(reply *out) {
    int active = 0, maximum = 0, runners = 0;
    long pid = 0;
    long long started = 0;
    bool up = daemon_snapshot(&active, &maximum, &runners, &pid, &started);
    char r[4096] = {0}, t[4096] = {0}, a[4096] = {0};
    if (!driver_names(r, sizeof(r), routers ? &routers->drinst : NULL) ||
        !driver_names(t, sizeof(t), transports ? &transports->drinst : NULL) ||
        !driver_names(a, sizeof(a), auths ? &auths->drinst : NULL))
        return EXOB_ERROR_INTERNAL_ERROR;
#ifdef DISABLE_TLS
    const char *tls = "disabled";
#elif defined(USE_GNUTLS)
    const char *tls = "gnutls";
#else
    const char *tls = "openssl";
#endif
    int n = snprintf(
        (char *)out->bytes, sizeof(out->bytes),
        "{\"exim\":\"%s\",\"abi\":\"OBS3\",\"protocol\":\"%u.%u\",\"tls\":\"%s\","
        "\"daemon_up\":%s,\"pid\":%ld,\"started\":%lld,\"smtp_active\":%d,\"smtp_limit\":%d,"
        "\"queue_runners\":%d,\"routers\":[%s],\"transports\":[%s],\"authenticators\":[%s]}",
        version_string, EXOB_MAJOR, EXOB_MINOR, tls, up ? "true" : "false", pid, started, active,
        maximum, runners, r, t, a);
    if (n < 0 || (size_t)n >= sizeof(out->bytes))
        return EXOB_ERROR_INTERNAL_ERROR;
    add_field(out, EXOB_FIELD_DATA, out->bytes, (size_t)n);
    return EXOB_ERROR_OK;
}

static const char *allowed_queues;

static bool named_queue(const char *name) {
    size_t n = strlen(name);
    if (!allowed_queues || n == 0 || n > 32 ||
        strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != n ||
        !strcmp(name, "input") || !strcmp(name, "scan") || !strcmp(name, "db") ||
        !strcmp(name, "msglog") || !strcmp(name, "default"))
        return false;
    for (const char *p = allowed_queues; *p;) {
        size_t len = strcspn(p, ",");
        if (len == n && !memcmp(name, p, n))
            return true;
        p += len;
        if (*p)
            ++p;
    }
    return false;
}

static bool perform_action(uint16_t kind, const uschar *id, char *argument) {
    switch (kind) {
    case EXOB_MSG_MESSAGE_MOVE: {
        /* queue_action ignores the result of spool_move_message on these releases. */
        int datafd = spool_open_datafile(id);
        if (datafd < 0)
            return false;
        const uschar *journal = spool_fname(CUS "input", message_subdir, id, CUS "-J");
        struct stat st;
        if (lstat((const char *)journal, &st) == 0 || errno != ENOENT)
            return false;
        queue_name_dest = (uschar *)argument;
        return spool_move_message(id, message_subdir, CUS "", CUS "");
    }
    case EXOB_MSG_MESSAGE_ADD_RECIPIENT:
    case EXOB_MSG_MESSAGE_EDIT_SENDER: {
        const uschar *value = string_copy_taint(CUS argument, GET_TAINTED);
        return queue_action(
            id, kind == EXOB_MSG_MESSAGE_ADD_RECIPIENT ? MSG_ADD_RECIPIENT : MSG_EDIT_SENDER,
            &value, 1, 0);
    }
    case EXOB_MSG_MESSAGE_BOUNCE:
        return deliver_drop_privilege &&
               deliver_message(id, FALSE, TRUE) == DELIVER_ATTEMPTED_NORMAL;
    case EXOB_MSG_MESSAGE_FREEZE:
        return queue_action(id, MSG_FREEZE, NULL, 0, 0);
    case EXOB_MSG_MESSAGE_THAW:
        return queue_action(id, MSG_THAW, NULL, 0, 0);
    case EXOB_MSG_MESSAGE_REMOVE:
        return queue_action(id, MSG_REMOVE, NULL, 0, 0);
    case EXOB_MSG_MESSAGE_RETRY:
    case EXOB_MSG_MESSAGE_FORCE_DELIVERY:
        return deliver_drop_privilege &&
               deliver_message(id, kind == EXOB_MSG_MESSAGE_FORCE_DELIVERY, FALSE) ==
                   DELIVER_ATTEMPTED_NORMAL;
    default:
        return false;
    }
}

static uint16_t replay(int dir, const char *path, const char *binding, size_t length) {
    int fd = openat(dir, path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return EXOB_ERROR_TEMPORARY_ERROR;
    struct stat st;
    char record[420];
    ssize_t n = read(fd, record, sizeof(record));
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0777u) != 0600u || n != st.st_size || n < 1)
        return EXOB_ERROR_TEMPORARY_ERROR;
    if ((size_t)n < length && !memchr(record, '\n', (size_t)n))
        return EXOB_ERROR_TEMPORARY_ERROR;
    if ((size_t)n < length || memcmp(record, binding, length) != 0)
        return EXOB_ERROR_INVALID_REQUEST;
    return (size_t)n == length + 1 && record[length] == '+' ? EXOB_ERROR_OK
                                                            : EXOB_ERROR_TEMPORARY_ERROR;
}

/* Publish the binding before invoking Exim. A missing result is never safe to retry. */
static uint16_t mutate(int dir, int peer, const exob_frame *in, reply *out, const uschar *id) {
    const exob_field *token = observer_field(in, EXOB_FIELD_OPERATION_ID);
    char path[36] = "op-";
    memcpy(path + 3, token->value, 32);
    char binding[416];
    char argument[321] = {0};
    const exob_field *arg = observer_field(in, EXOB_FIELD_ARGUMENT);
    if (arg) {
        memcpy(argument, arg->value, arg->length);
        if (in->type == EXOB_MSG_MESSAGE_MOVE) {
            if (!strcmp(argument, "default"))
                argument[0] = 0;
            else if (!named_queue(argument))
                return EXOB_ERROR_PERMISSION_DENIED;
            if (!strcmp(argument, (const char *)queue_name))
                return EXOB_ERROR_INVALID_REQUEST;
        } else if (!*argument || !strchr(argument, '@') || strpbrk(argument, "\r\n\t ,<>:;") ||
                   strspn(
                       argument,
                       "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.+@%=") !=
                       arg->length)
            return EXOB_ERROR_INVALID_REQUEST;
    }
    int length = snprintf(binding, sizeof(binding), "%u %s%s%s%s%s\n", (unsigned)in->type, id,
                          *queue_name ? " queue=" : "", queue_name, arg ? " arg=" : "", argument);
    if (length < 1 || (size_t)length >= sizeof(binding))
        return EXOB_ERROR_INTERNAL_ERROR;
    out->frame.fields[out->frame.field_count++] = *token;
    int fd = openat(dir, path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST)
            return replay(dir, path, binding, (size_t)length);
        return EXOB_ERROR_TEMPORARY_ERROR;
    }
    if (write(fd, binding, (size_t)length) != length || fsync(fd) < 0 || fsync(dir) < 0)
        return EXOB_ERROR_TEMPORARY_ERROR;
    /* Native delivery may fork transports or exit. Keep control descriptors out of that tree. */
    enum { ACTION_OK = 90, ACTION_FAILED = 91 };
    pid_t pid = exim_fork(CUS "observer queue action");
    if (pid < 0)
        return EXOB_ERROR_TEMPORARY_ERROR;
    if (!pid) {
        close(fd);
        close(dir);
        close(peer);
        if (!freopen("/dev/null", "w", stdout))
            _exit(1);
        _exit(perform_action(in->type, id, argument) ? ACTION_OK : ACTION_FAILED);
    }
    int status;
    pid_t done;
    do {
        done = waitpid(pid, &status, 0);
    } while (done < 0 && errno == EINTR);
    if (done != pid || !WIFEXITED(status) ||
        (WEXITSTATUS(status) != ACTION_OK && WEXITSTATUS(status) != ACTION_FAILED))
        return EXOB_ERROR_TEMPORARY_ERROR;
    bool ok = WEXITSTATUS(status) == ACTION_OK;
    if (write(fd, ok ? "+" : "-", 1) != 1 || fsync(fd) < 0 || close(fd) < 0)
        return EXOB_ERROR_TEMPORARY_ERROR;
    return ok ? EXOB_ERROR_OK : EXOB_ERROR_TEMPORARY_ERROR;
}

static const struct {
    uint16_t request, response;
    uint64_t gate;
} commands[] = {
    {EXOB_MSG_MESSAGE_ENVELOPE, EXOB_MSG_MESSAGE_ENVELOPE_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_ENVELOPE},
    {EXOB_MSG_MESSAGE_MOVE, EXOB_MSG_MESSAGE_MOVE_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_MOVE},
    {EXOB_MSG_MESSAGE_ADD_RECIPIENT, EXOB_MSG_MESSAGE_ADD_RECIPIENT_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_ADD_RECIPIENT},
    {EXOB_MSG_MESSAGE_EDIT_SENDER, EXOB_MSG_MESSAGE_EDIT_SENDER_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_EDIT_SENDER},
    {EXOB_MSG_MESSAGE_BOUNCE, EXOB_MSG_MESSAGE_BOUNCE_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_BOUNCE},
    {EXOB_MSG_DIAGNOSTICS, EXOB_MSG_DIAGNOSTICS_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_DIAGNOSTICS},
    {EXOB_MSG_QUEUE_STATS, EXOB_MSG_QUEUE_STATS_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_STATS},
    {EXOB_MSG_QUEUE_PENDING, EXOB_MSG_QUEUE_PENDING_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_PENDING},
    {EXOB_MSG_QUEUE_COUNT, EXOB_MSG_QUEUE_COUNT_RESPONSE, EXOB_CAP_QUEUE_COUNT},
    {EXOB_MSG_QUEUE_LIST, EXOB_MSG_QUEUE_LIST_RESPONSE, EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_LIST},
    {EXOB_MSG_QUEUE_GET, EXOB_MSG_QUEUE_GET_RESPONSE, EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_LIST},
    {EXOB_MSG_MESSAGE_GET_HEADERS, EXOB_MSG_MESSAGE_GET_HEADERS_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_MESSAGE_HEADERS},
    {EXOB_MSG_MESSAGE_GET_BODY, EXOB_MSG_MESSAGE_GET_BODY_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_MESSAGE_BODY},
    {EXOB_MSG_MESSAGE_GET_LOG, EXOB_MSG_MESSAGE_GET_LOG_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_MESSAGE_LOG},
    {EXOB_MSG_MESSAGE_FREEZE, EXOB_MSG_MESSAGE_FREEZE_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_FREEZE},
    {EXOB_MSG_MESSAGE_THAW, EXOB_MSG_MESSAGE_THAW_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_THAW},
    {EXOB_MSG_MESSAGE_REMOVE, EXOB_MSG_MESSAGE_REMOVE_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_REMOVE},
    {EXOB_MSG_MESSAGE_RETRY, EXOB_MSG_MESSAGE_RETRY_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_RETRY},
    {EXOB_MSG_MESSAGE_FORCE_DELIVERY, EXOB_MSG_MESSAGE_FORCE_DELIVERY_RESPONSE,
     EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_FORCE_DELIVERY},
};

static uint16_t dispatch(int dir, int peer, const exob_frame *in, reply *out, uint64_t caps) {
    size_t i = 0;
    while (i < sizeof(commands) / sizeof(commands[0]) && commands[i].request != in->type)
        ++i;
    if (i == sizeof(commands) / sizeof(commands[0]))
        return EXOB_ERROR_UNSUPPORTED_MESSAGE;
    if ((caps & commands[i].gate) != commands[i].gate)
        return EXOB_ERROR_UNSUPPORTED_CAPABILITY;
    static char selected[33];
    const exob_field *q = observer_field(in, EXOB_FIELD_QUEUE_NAME);
    if (q) {
        if (!(caps & EXOB_CAP_NAMED_QUEUE))
            return EXOB_ERROR_UNSUPPORTED_CAPABILITY;
        memcpy(selected, q->value, q->length);
        if (!named_queue(selected))
            return EXOB_ERROR_PERMISSION_DENIED;
        queue_name = CUS selected;
    }
    out->frame.type = commands[i].response;
    if (in->type == EXOB_MSG_DIAGNOSTICS)
        return diagnostics(out);
    if (in->type == EXOB_MSG_QUEUE_COUNT) {
        out->number = htobe64(queue_count());
        add_field(out, EXOB_FIELD_QUEUE_COUNT, &out->number, 8);
        return EXOB_ERROR_OK;
    }
    const exob_field *field = observer_field(
        in, in->type == EXOB_MSG_QUEUE_LIST ? EXOB_FIELD_CURSOR : EXOB_FIELD_EXIM_ID);
    char id[MESSAGE_ID_LENGTH + 1] = {0};
    if (field) {
        if (field->length > MESSAGE_ID_LENGTH)
            return EXOB_ERROR_INVALID_MESSAGE_ID;
        memcpy(id, field->value, field->length);
        if (!mac_ismsgid(CUS id))
            return EXOB_ERROR_INVALID_MESSAGE_ID;
    }
    if (commands[i].gate & EXOB_CAP_QUEUE_CONTROL)
        return mutate(dir, peer, in, out, CUS id);
    const exob_field *bound = observer_field(in, EXOB_FIELD_LIMIT);
    uint64_t limit = bound ? read_number(bound) : 0;
    if (in->type == EXOB_MSG_QUEUE_LIST || in->type == EXOB_MSG_QUEUE_STATS)
        return list_queue(out, id, limit);
    const exob_field *offset = observer_field(in, EXOB_FIELD_OFFSET);
    return inspect_message(out, in->type, CUS id, offset ? read_number(offset) : 0, limit);
}

static void serve(int dir, int peer, uint64_t caps) {
    if (!handshake(peer, &caps))
        return;
    uint8_t wire[EXOB_HEADER_SIZE + EXOB_MAX_PAYLOAD];
    exob_frame in;
    if (!read_packet(peer, wire, &in))
        return;
    const exob_field *request = observer_field(&in, EXOB_FIELD_REQUEST_ID);
    if (!request) {
        send_error(peer, NULL, EXOB_ERROR_INVALID_REQUEST);
        return;
    }
    reply out = {
        .frame = {.version = {EXOB_MAJOR, EXOB_MINOR}, .field_count = 1, .fields = {*request}}};
    uint16_t rc = dispatch(dir, peer, &in, &out, caps);
    if (rc)
        send_error(peer, request, rc);
    else
        (void)observer_send(peer, &out.frame);
}

int observer_control_service(const char *directory, bool inspection, bool mutations, bool changes,
                             bool pending, const char *queues) {
    int dir = observer_directory(directory);
    if (dir < 0)
        return 1;
    int lockfd = openat(dir, "control.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB) < 0)
        return 1;
    int listener = observer_listener(dir, directory, "control.sock");
    if (listener < 0)
        return 1;
    uint64_t caps = EXOB_CAP_CONTROL_V1 | EXOB_CAP_QUEUE_LIST | EXOB_CAP_QUEUE_COUNT |
                    EXOB_CAP_QUEUE_STATS | EXOB_CAP_DIAGNOSTICS;
    if (pending)
        caps |= EXOB_CAP_QUEUE_PENDING;
    allowed_queues = queues;
    if (queues && *queues)
        caps |= EXOB_CAP_NAMED_QUEUE;
    if (mutations) {
        if (changes) {
            caps |= EXOB_CAP_ADD_RECIPIENT | EXOB_CAP_EDIT_SENDER;
            if (queues && *queues)
                caps |= EXOB_CAP_MOVE;
            if (deliver_drop_privilege)
                caps |= EXOB_CAP_BOUNCE;
        }
        caps |= EXOB_CAP_QUEUE_CONTROL | EXOB_CAP_FREEZE | EXOB_CAP_THAW | EXOB_CAP_REMOVE;
        if (deliver_drop_privilege)
            caps |= EXOB_CAP_RETRY | EXOB_CAP_FORCE_DELIVERY;
    }
    if (inspection) {
        caps |= EXOB_CAP_ENVELOPE | EXOB_CAP_MESSAGE_HEADERS | EXOB_CAP_MESSAGE_BODY;
        if (message_logs)
            caps |= EXOB_CAP_MESSAGE_LOG;
    }
    for (;;) {
        int peer = observer_accept(listener);
        if (peer < 0)
            continue;
        pid_t child = exim_fork(CUS "observer control");
        if (!child) {
            close(listener);
            close(lockfd);
            serve(dir, peer, caps);
            _exit(0);
        }
        close(peer);
        if (child > 0) {
            while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {
            }
        }
    }
}
