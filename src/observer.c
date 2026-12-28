/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "exim.h" /* Must establish platform feature macros before system headers. */

#include "compat/compat.h"
#include "event_socket.h"
#include "service.h"
#include <sys/random.h>

static uschar *observer_directory_path;
static BOOL observer_control = FALSE;
static BOOL observer_inspection = FALSE;
static BOOL observer_mutations = FALSE;
static uschar *observer_queues;
static BOOL observer_envelope_changes = FALSE;
static BOOL observer_wal = FALSE;
static BOOL observer_tracking = FALSE;
static char tracking_id[33];
static BOOL observer_enabled = FALSE;
static uschar default_events_socket[] = "/run/exim-observer/events.sock";
static uschar *observer_events_socket = default_events_socket;
static observer_event_socket events = OBSERVER_EVENT_SOCKET_INIT;

static void encode_hex(char *out, const unsigned char *bytes, size_t size) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        out[2 * i] = hex[bytes[i] >> 4];
        out[2 * i + 1] = hex[bytes[i] & 15u];
    }
    out[2 * size] = 0;
}

static const address_item *original_address(const address_item *addr) {
    while (addr->parent)
        addr = addr->parent;
    return addr;
}

static BOOL observer_init(void *info) {
    (void)info;
    /* Config assignment follows this callback; no socket or spool access here. */
    OBSERVER_DEBUG debug_printf("Observer: module initialized\n");
    return TRUE;
}

static void observer_before_spool(void) {
    if (!observer_enabled || !observer_tracking)
        return;
    header_remove(0, CUS "X-Observer-Tracking");
    unsigned char bytes[16];
    if (getrandom(bytes, sizeof(bytes), GRND_NONBLOCK) != (ssize_t)sizeof(bytes))
        return;
    encode_hex(tracking_id, bytes, sizeof(bytes));
    header_add(htype_other, "X-Observer-Tracking: %s\n", tracking_id);
}

static int observer_msg_init(void) {
    tracking_id[0] = 0;
    if (observer_enabled && !observer_directory_path)
        observer_socket_step(&events, (const char *)observer_events_socket);
    return OK;
}

static int observer_conn_init(const uschar *helo, const uschar *address, const uschar **error) {
    (void)helo;
    (void)address;
    (void)error;
    return observer_msg_init();
}

static const char *token(const uschar *raw) {
    const char *value = (const char *)raw;
    if (!value || !*value || strnlen(value, 65) > 64 ||
        value[strspn(value, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_.:")])
        return "unknown";
    return value;
}

/* Observe only loaded modules and resolved status pointers, without expanding mail input. */
static const char *module_status(const uschar *module, const char *name) {
    const misc_module_info *mi = misc_mod_findonly(module);
    if (mi) {
        const var_entry *vars = mi->variables;
        for (unsigned i = 0; i < mi->variables_count; ++i)
            if (vars[i].type == vtype_stringptr && !strcmp(vars[i].name, name)) {
                const uschar *value = NULL;
                memcpy(&value, vars[i].value, sizeof(value));
                return token(value);
            }
    }
    return "unknown";
}

#if defined(SHA_OPENSSL) || defined(SHA_GNUTLS)
/* Correlation is advisory. Never expand, copy or replace a supplied header. */
static void append_message_digest(char *buf, size_t cap) {
    static const char prefix[] = " mid_sha256=";
    size_t used = strlen(buf);
    if (!used || used + sizeof(prefix) + 64 > cap)
        return;
    for (const header_line *h = header_list; h; h = h->next) {
        if (h->type != htype_id || h->slen < 1 || h->slen > 1024 || !h->text)
            continue;
        const uschar *start = memchr(h->text, '<', (size_t)h->slen);
        const uschar *end = h->text + h->slen;
        if (!start)
            return;
        const uschar *id = ++start;
        while (start < end && *start != '>') {
            if (*start <= 32 || *start >= 127 || *start == '<')
                return;
            start++;
        }
        size_t len = (size_t)(start - id);
        /* Match the report parser's requirement for a nonempty ID on both sides. */
        if (start == end || len < 3 || !memchr(id + 1, '@', len - 2))
            return;
        unsigned char digest[32];
#ifdef SHA_OPENSSL
        if (!SHA256(id, len, digest))
            return;
#else
        if (gnutls_hash_fast(GNUTLS_DIG_SHA256, id, len, digest) != 0)
            return;
#endif
        memcpy(buf + used, prefix, sizeof(prefix) - 1);
        encode_hex(buf + used + sizeof(prefix) - 1, digest, sizeof(digest));
        return;
    }
}
#endif

static void describe(char *buf, size_t cap, const char *event, const uschar *data) {
    const address_item *addr = observer_delivery_address;
    int n = 0;
    if (!strcmp(event, "msg:accepted") && data) {
        n = snprintf(buf, cap,
                     "bytes=%s recipients=%d auth=%d spf=%.16s dkim=%.32s dmarc=%.16s tls=%.16s "
                     "cipher=%.64s",
                     token(data), recipients_count, sender_host_authenticated ? 1 : 0,
                     module_status(CUS "spf", "spf_result"),
                     module_status(CUS "dkim", "dkim_verify_status"),
                     module_status(CUS "dmarc", "dmarc_status"), token(tls_in.ver),
                     token(tls_in.cipher_stdname));
    } else if (!strcmp(event, "msg:retry") && data)
        n = snprintf(buf, cap, "next_try=%s", token(data));
    else if ((!strcmp(event, "smtp:defer") || !strcmp(event, "smtp:reject")) && data &&
             strspn((const char *)data, "0123456789") >= 3)
        n = snprintf(buf, cap, "code=%.3s", data);
    else if (addr && !strncmp(event, "msg:", 4)) {
        const address_item *root = original_address(addr);
        int position = 0;
        for (int i = 0; i < recipients_count; ++i)
            if (root->address &&
                !strcmp((const char *)root->address, (const char *)recipients_list[i].address)) {
                position = i + 1;
                break;
            }
        const char *tls = "unknown", *cipher = "unknown";
#ifndef DISABLE_TLS
        tls = token(addr->tlsver);
        cipher = token(addr->cipher);
#endif
        const uschar *ip = addr->host_used ? addr->host_used->address : NULL;
        int code = 0;
        if (addr->basic_errno == ERRNO_MAIL4XX || addr->basic_errno == ERRNO_RCPT4XX ||
            addr->basic_errno == ERRNO_DATA4XX)
            code = 400 + ((addr->more_errno >> 8) & 255);
        n = snprintf(buf, cap,
                     "recipient=%d bytes=%d elapsed_us=%lld family=%d transport=%.48s errno=%d "
                     "code=%d tls=%.16s cipher=%.64s",
                     position, message_size,
                     (long long)addr->delivery_time.tv_sec * 1000000 + addr->delivery_time.tv_usec,
                     ip ? (strchr((const char *)ip, ':') ? 6 : 4) : 0,
                     addr->transport ? token(addr->transport->drinst.name) : "unknown",
                     addr->basic_errno, code, tls, cipher);
    }
    if (n < 0 || (size_t)n >= cap)
        buf[0] = 0;
}

static BOOL observer_audit, observer_audit_delivery, observer_audit_envelope, observer_audit_queue,
    observer_audit_reports, observer_audit_smtp;

typedef struct {
    char text[4097];
    size_t used;
    bool incomplete;
} audit_record;

static void put_attr(audit_record *r, const char *key, const char *val) {
    if (!val || !*val)
        return;
    size_t len = strnlen(val, 321);
    if (len > 320 || r->used + strlen(key) + len + 2 > sizeof(r->text) - 20) {
        r->incomplete = true;
        return;
    }
    /* One value that the codec refuses would lose the whole event. */
    bool valid = exob_valid_text((const uint8_t *)val, len);
    for (size_t i = 0; i < len; i++)
        valid = valid && (unsigned char)val[i] >= 32 && val[i] != 127;
    if (!valid) {
        r->incomplete = true;
        return;
    }
    int written = snprintf(r->text + r->used, sizeof(r->text) - r->used, "%s=%s\n", key, val);
    if (written > 0)
        r->used += (size_t)written;
}

static void put_number(audit_record *r, const char *key, long long n) {
    char val[32];
    (void)snprintf(val, sizeof(val), "%lld", n);
    put_attr(r, key, val);
}

static void smtp_result(audit_record *r, const char *message) {
    if (!message)
        return;
    const char *reply = message;
    while (*reply) {
        if (strchr("245", *reply) && strspn(reply, "0123456789") == 3 &&
            (!reply[3] || reply[3] == ' ' || reply[3] == '-'))
            break;
        reply = strstr(reply, ": ");
        if (!reply)
            return;
        reply += 2;
    }
    if (!*reply)
        return;
    char code[4] = {0};
    memcpy(code, reply, 3);
    put_attr(r, "smtp", code);
    const char *stage = strstr(message, " after ");
    if (stage && stage < reply) {
        stage += 7;
        if (!strncmp(stage, "pipelined ", 10))
            stage += 10;
        static const char *const phases[] = {"RCPT TO", "MAIL FROM", "end of data", "DATA",
                                             "EHLO",    "HELO",      "STARTTLS"};
        for (size_t i = 0; i < nelem(phases); i++)
            if (!strncasecmp(stage, phases[i], strlen(phases[i]))) {
                put_attr(r, "stage", phases[i]);
                break;
            }
    }
    if (!reply[3])
        return;
    const char *p = reply + 4;
    if (*p != code[0] || p[1] != '.')
        return;
    size_t subject = strspn(p + 2, "0123456789");
    if (!subject || subject > 3 || p[2 + subject] != '.')
        return;
    size_t detail = strspn(p + 3 + subject, "0123456789");
    if (!detail || detail > 3)
        return;
    char enhanced[10] = {0};
    memcpy(enhanced, p, 3 + subject + detail);
    put_attr(r, "enhanced", enhanced);
}

static const char *diagnostic_hint(const char *msg) {
    if (!msg)
        return NULL;
    if (!strncasecmp(msg, "retry time not reached", 22))
        return "hint_retry_wait";
    static const struct {
        const char *text, *hint;
    } hints[] = {
        {"retry timeout exceeded", "hint_retry_expired"},
        {"quota exceeded", "hint_mailbox_full"},
        {"mailbox full", "hint_mailbox_full"},
        {"unknown user", "hint_unknown_user"},
        {"no such user", "hint_unknown_user"},
        {"unrouteable address", "hint_no_route"},
        {"timed out", "hint_timeout"},
        {"SMTP timeout", "hint_timeout"},
        {"TLS error", "hint_tls_failure"},
        {"greylist", "hint_greylisting"},
        {"graylist", "hint_greylisting"},
        {"rate limit", "hint_ratelimit"},
        {"too many messages", "hint_ratelimit"},
        {"reputation", "hint_reputation"},
        {"blocklist", "hint_reputation"},
        {"DMARC", "hint_dmarc"},
        {"DKIM", "hint_dkim"},
        {"SPF", "hint_spf"},
        {"spam", "hint_spam"},
    };
    for (size_t i = 0; i < nelem(hints); ++i)
        if (strcasestr(msg, hints[i].text))
            return hints[i].hint;
    return NULL;
}

/* The reason that a native error code proves, or NULL. */
static const char *errno_reason(int code) {
    switch (code) {
    case ERRNO_RRETRY:
    case ERRNO_LRETRY:
    case ERRNO_HRETRY:
        return "retry_wait";
    case ERRNO_UNKNOWNHOST:
    case ERRNO_DNSDEFER:
        return "dns_failure";
    case ETIMEDOUT:
    case ERRNO_CONNECTTIMEOUT:
        return "timeout";
    case ECONNREFUSED:
        return "refused";
    case ERRNO_TLSFAILURE:
    case ERRNO_TLSREQUIRED:
        return "tls_failure";
    case ERRNO_AUTHFAIL:
    case ERRNO_AUTHPROB:
        return "auth_failure";
    case ERRNO_NOROUTER:
        return "no_route";
    case ERRNO_EXIMQUOTA:
    case EDQUOT:
        return "mailbox_full";
    case ENOSPC:
        return "local";
    default:
        return NULL;
    }
}

static void audit_delivery(audit_record *r, const address_item *addr, bool failed) {
    const address_item *root = original_address(addr);
    if (observer_audit_envelope) {
        const char *target = (const char *)addr->address;
        if (target && *target != '|' && *target != '/' && strchr(target, '@'))
            put_attr(r, "recipient", target);
        else
            put_attr(r, "recipient", (const char *)root->address);
        if (root != addr)
            put_attr(r, "original_recipient", (const char *)root->address);
    }
    if (addr->router)
        put_attr(r, "router", token(addr->router->drinst.name));
    if (addr->host_used) {
        put_attr(r, "host", (const char *)addr->host_used->name);
        put_attr(r, "ip", (const char *)addr->host_used->address);
        if (addr->host_used->port > 0)
            put_number(r, "port", addr->host_used->port);
    }
    if (addr->basic_errno)
        put_number(r, "error", addr->basic_errno);
    const char *msg = (const char *)addr->message;
    if (failed) {
        const char *reason = errno_reason(addr->basic_errno);
        put_attr(r, "reason", reason ? reason : diagnostic_hint(msg));
    }
    if (observer_audit_smtp &&
        (addr->host_used ||
         (addr->transport && (!strcmp((const char *)addr->transport->drinst.driver_name, "smtp") ||
                              !strcmp((const char *)addr->transport->drinst.driver_name, "lmtp")))))
        smtp_result(r, msg);
}

static void publish(const char *event, const char *id, const char *tracking, const char *details,
                    audit_record *r) {
    if (r->incomplete)
        put_attr(r, "incomplete", "1");
    if (!observer_submit((const char *)observer_directory_path, exim_uid, event, id, tracking,
                         details, r->text) &&
        r->used) {
        /* Do not log addresses or SMTP text on the failure path. */
        static time_t last;
        time_t now = time(NULL);
        if (now != last) {
            last = now;
            log_write(LOG_MAIN, "Observer audit submission failed");
        }
    }
}

/* The audit kind of an event, or NULL when the options leave it out of the audit. */
static const char *audit_kind(const char *event, bool delivery) {
    enum source { ACCEPTED, SMTP, DELIVERY, QUEUE };
    static const struct {
        const char *event, *kind;
        enum source source;
    } kinds[] = {
        {"msg:accepted", "accepted", ACCEPTED},
        {"smtp:reject", "smtp_rejected", SMTP},
        {"smtp:defer", "smtp_deferred", SMTP},
        {"msg:delivery", "delivered", DELIVERY},
        {"msg:address:defer", "deferred", DELIVERY},
        {"msg:fail:delivery", "failed", DELIVERY},
        {"msg:fail:internal", "failed", DELIVERY},
        {"msg:complete", "completed", QUEUE},
        {"msg:discarded", "discarded", QUEUE},
        {"msg:frozen", "frozen", QUEUE},
        {"msg:thawed", "thawed", QUEUE},
        {"msg:removed", "removed", QUEUE},
    };
    if (!observer_audit || !observer_wal)
        return NULL;
    const bool enabled[] = {[ACCEPTED] = true,
                            [SMTP] = observer_audit_smtp,
                            [DELIVERY] = delivery && observer_audit_delivery,
                            [QUEUE] = observer_audit_queue};
    for (size_t i = 0; i < nelem(kinds); ++i)
        if (!strcmp(event, kinds[i].event))
            return enabled[kinds[i].source] ? kinds[i].kind : NULL;
    return NULL;
}

static const char *acl_stage(int where) {
    switch (where) {
    case ACL_WHERE_MAIL:
        return "MAIL";
    case ACL_WHERE_RCPT:
        return "RCPT";
    case ACL_WHERE_PREDATA:
        return "DATA";
    case ACL_WHERE_DATA:
        return "after DATA";
    default:
        return "ACL";
    }
}

static void put_client(audit_record *r) {
    if (received_protocol)
        put_attr(r, "protocol", token(received_protocol));
    put_attr(r, "ip", (const char *)sender_host_address);
    if (sender_host_port > 0)
        put_number(r, "port", sender_host_port);
}

static void audit_accepted(audit_record *r, const uschar *from) {
    if (from && !*from && message_reference)
        put_attr(r, "original_id", (const char *)message_reference);
    if (observer_audit_envelope && recipients_count > 0)
        put_attr(r, "recipient", (const char *)recipients_list[0].address);
}

static void audit_rejected(audit_record *r, const uschar *reply) {
    put_attr(r, "stage", acl_stage(observer_acl_where));
    if (observer_audit_envelope && observer_acl_where == ACL_WHERE_RCPT)
        put_attr(r, "recipient", (const char *)observer_acl_recipient);
    smtp_result(r, (const char *)reply);
}

static void audit_queued(audit_record *r, const char *kind, const address_item *addr,
                         const uschar *data) {
    if (addr)
        audit_delivery(r, addr, strcmp(kind, "delivered") != 0);
    if (!strcmp(kind, "discarded") && observer_audit_envelope)
        put_attr(r, "recipient", (const char *)data);
    struct timeval now;
    if (received_time.tv_sec > 0 && gettimeofday(&now, NULL) == 0) {
        long long us = (long long)(now.tv_sec - received_time.tv_sec) * 1000000 + now.tv_usec -
                       received_time.tv_usec;
        if (us >= 0)
            put_number(r, "queue_us", us);
    }
}

/* The record of the acceptance carries the first recipient, and each other one has its own. */
static void publish_recipients(const char *id, const char *sender) {
    for (int i = 1; i < recipients_count; i++) {
        audit_record r = {0};
        put_attr(&r, "kind", "recipient");
        put_attr(&r, "sender", sender);
        put_attr(&r, "recipient", (const char *)recipients_list[i].address);
        put_number(&r, "index", i + 1);
        publish("msg:recipient", id, NULL, NULL, &r);
    }
}

static void audit_capture(const char *event, const char *id, const uschar *data,
                          const char *details) {
    audit_record r = {0};
    bool accepted = !strcmp(event, "msg:accepted");
    bool acl = !strcmp(event, "smtp:reject") || !strcmp(event, "smtp:defer");
    const address_item *addr = observer_delivery_address;
    const char *kind = audit_kind(event, addr != NULL);
    const uschar *from = (accepted || acl) && sender_address_unrewritten
                             ? sender_address_unrewritten
                             : sender_address;
    const char *sender = from && !*from ? "<>" : (const char *)from;
    if (kind) {
        put_attr(&r, "kind", kind);
        if (observer_audit_envelope && (accepted || addr || acl || !strcmp(kind, "discarded")))
            put_attr(&r, "sender", sender);
        if (accepted || acl)
            put_client(&r);
        if (accepted)
            audit_accepted(&r, from);
        else if (acl)
            audit_rejected(&r, data);
        else
            audit_queued(&r, kind, addr, data);
    }
    publish(event, id, accepted ? tracking_id : NULL, details, &r);
    if (accepted && kind && observer_audit_envelope)
        publish_recipients(id, sender);
}

static void observer_native_event(const uschar *event, const uschar *data) {
    if (!observer_enabled)
        return;
    if (observer_directory_path) {
        const uschar *id = strcmp((const char *)event, "proc:deliver") == 0
                               ? data
                               : (strncmp((const char *)event, "msg:", 4) == 0 ? message_id : NULL);
        char details[321] = {0};
        describe(details, sizeof(details), (const char *)event, data);
#if defined(SHA_OPENSSL) || defined(SHA_GNUTLS)
        if (observer_wal && observer_audit && observer_audit_envelope &&
            !strcmp((const char *)event, "msg:accepted"))
            append_message_digest(details, sizeof(details));
#endif
        audit_capture((const char *)event, (const char *)id, data, details);
    } else
        observer_socket_step(&events, (const char *)observer_events_socket);
    OBSERVER_DEBUG debug_printf("Observer: native event %s\n", event);
}

static void observer_smtp_reset(void) {
    /* Close promptly on RSET/new transaction; never retain message data. */
    tracking_id[0] = 0;
    observer_socket_close(&events);
}

static int observer_service(const uschar *mode) {
    if (!observer_enabled || !observer_directory_path)
        return 1;
    if (observer_control && strcmp((const char *)mode, "Control") == 0)
        return observer_control_service((const char *)observer_directory_path, observer_inspection,
                                        observer_mutations, observer_envelope_changes,
                                        observer_wal && observer_audit && observer_audit_envelope &&
                                            observer_audit_queue,
                                        (const char *)observer_queues);
    if (strcmp((const char *)mode, "Events") != 0)
        return 1;
    return observer_forward((const char *)observer_directory_path,
                            (const char *)observer_events_socket, observer_wal,
                            observer_audit && observer_audit_envelope && observer_audit_reports);
}

static optionlist observer_options[] = {
    {"observer_audit", opt_bool, {&observer_audit}},
    {"observer_audit_delivery", opt_bool, {&observer_audit_delivery}},
    {"observer_audit_envelope", opt_bool, {&observer_audit_envelope}},
    {"observer_audit_queue", opt_bool, {&observer_audit_queue}},
    {"observer_audit_reports", opt_bool, {&observer_audit_reports}},
    {"observer_audit_smtp", opt_bool, {&observer_audit_smtp}},
    {"observer_control", opt_bool, {&observer_control}},
    {"observer_directory", opt_stringptr, {&observer_directory_path}},
    {"observer_enabled", opt_bool, {&observer_enabled}},
    {"observer_envelope_changes", opt_bool, {&observer_envelope_changes}},
    {"observer_events_socket", opt_stringptr, {&observer_events_socket}},
    {"observer_inspection", opt_bool, {&observer_inspection}},
    {"observer_mutations", opt_bool, {&observer_mutations}},
    {"observer_queues", opt_stringptr, {&observer_queues}},
    {"observer_tracking", opt_bool, {&observer_tracking}},
    {"observer_wal", opt_bool, {&observer_wal}},
};

/* Required native loader symbol. Unused optional callbacks remain NULL. */
misc_module_info observer_module_info = {
    .name = CUS "observer",
    .dyn_magic = MISC_MODULE_MAGIC,
    .init = observer_init,
    .conn_init = observer_conn_init,
    .smtp_reset = observer_smtp_reset,
    .msg_init = observer_msg_init,
    .event = observer_native_event,
    .service = observer_service,
    .before_spool = observer_before_spool,
    .options = observer_options,
    .options_count = nelem(observer_options),
};
