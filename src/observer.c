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
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        tracking_id[2 * i] = hex[bytes[i] >> 4];
        tracking_id[2 * i + 1] = hex[bytes[i] & 15u];
    }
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
        const address_item *root = addr;
        while (root->parent)
            root = root->parent;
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

static void observer_native_event(const uschar *event, const uschar *data) {
    if (!observer_enabled)
        return;
    if (observer_directory_path) {
        const uschar *id = strcmp((const char *)event, "proc:deliver") == 0
                               ? data
                               : (strncmp((const char *)event, "msg:", 4) == 0 ? message_id : NULL);
        char details[321] = {0};
        describe(details, sizeof(details), (const char *)event, data);
        observer_submit(
            (const char *)observer_directory_path, exim_uid, (const char *)event, (const char *)id,
            strcmp((const char *)event, "msg:accepted") == 0 ? tracking_id : NULL, details, NULL);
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
                                        (const char *)observer_queues);
    if (strcmp((const char *)mode, "Events") != 0)
        return 1;
    return observer_forward((const char *)observer_directory_path,
                            (const char *)observer_events_socket, observer_wal);
}

static optionlist observer_options[] = {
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
    .options_count = sizeof(observer_options) / sizeof(observer_options[0]),
};
