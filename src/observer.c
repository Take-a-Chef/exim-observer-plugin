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

static void observer_native_event(const uschar *event, const uschar *data) {
    if (!observer_enabled)
        return;
    if (observer_directory_path) {
        const uschar *id = strcmp((const char *)event, "proc:deliver") == 0
                               ? data
                               : (strncmp((const char *)event, "msg:", 4) == 0 ? message_id : NULL);
        observer_submit((const char *)observer_directory_path, exim_uid, (const char *)event,
                        (const char *)id,
                        strcmp((const char *)event, "msg:accepted") == 0 ? tracking_id : NULL);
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
