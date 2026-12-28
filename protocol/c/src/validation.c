/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "exob_protocol.h"
#include <stdbool.h>
#include <string.h>

struct field_rule {
    uint16_t id, max;
    uint8_t kind;
};
struct message_rule {
    uint16_t type;
    uint32_t required, allowed;
};
#include "registry.inc"

bool exob_valid_text(const uint8_t *v, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = v[i++];
        if (c == 0) {
            return false;
        }
        if (c < 0x80) {
            continue;
        }
        uint32_t cp = 0, min = 0;
        size_t count = 0;
        if (c >= 0xc2 && c <= 0xdf) {
            cp = c & 0x1fu;
            min = 0x80;
            count = 1;
        } else if (c >= 0xe0 && c <= 0xef) {
            cp = c & 0x0fu;
            min = 0x800;
            count = 2;
        } else if (c >= 0xf0 && c <= 0xf4) {
            cp = c & 0x07u;
            min = 0x10000;
            count = 3;
        } else {
            return false;
        }
        if (count > n - i) {
            return false;
        }
        for (size_t j = 0; j < count; ++j) {
            uint8_t next = v[i++];
            if ((next & 0xc0u) != 0x80u) {
                return false;
            }
            cp = (cp << 6u) | (next & 0x3fu);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
            return false;
        }
    }
    return true;
}
static bool valid_identifier(const uint8_t *v, size_t n) {
    if (n == 0) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = v[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == ':' || c == '@' || c == '+' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool valid_audit(const uint8_t *v, size_t n) {
    static const char *const keys[] = {
        "kind",        "sender",    "recipient", "original_recipient",
        "original_id", "stage",     "smtp",      "enhanced",
        "reason",      "host",      "ip",        "port",
        "router",      "protocol",  "queue_us",  "index",
        "error",       "incomplete"};
    uint32_t seen = 0;
    while (n > 0) {
        const uint8_t *end = memchr(v, '\n', n);
        if (!end)
            return false;
        size_t len = (size_t)(end - v);
        const uint8_t *eq = memchr(v, '=', len);
        if (!eq || eq + 1 == end || end - eq > 321)
            return false;
        size_t i = 0;
        while (i < sizeof(keys) / sizeof(keys[0]) &&
               (strlen(keys[i]) != (size_t)(eq - v) || memcmp(keys[i], v, (size_t)(eq - v)) != 0))
            ++i;
        if (i == sizeof(keys) / sizeof(keys[0]) || (seen & (UINT32_C(1) << i)))
            return false;
        seen |= UINT32_C(1) << i;
        for (const uint8_t *p = eq + 1; p < end; ++p)
            if (*p < 32 || *p == 127)
                return false;
        n -= len + 1;
        v = end + 1;
    }
    return (seen & 1u) != 0;
}

static bool valid_field(const exob_field *f, const struct field_rule *r) {
    if (f->length > r->max) {
        return false;
    }
    switch (r->kind) {
    case KIND_VERSION:
    case KIND_UINT64:
        return f->length == r->max;
    case KIND_NONZERO64:
        return f->length == 8 && exob_read_uint(f->value, 8) != 0;
    case KIND_IDENTIFIER:
        return valid_identifier(f->value, f->length);
    case KIND_TEXT:
        return exob_valid_text(f->value, f->length) &&
               (f->id != EXOB_FIELD_AUDIT || valid_audit(f->value, f->length));
    case KIND_ERROR:
        return f->length == 2 && exob_read_uint(f->value, 2) > EXOB_ERROR_OK &&
               exob_read_uint(f->value, 2) <= EXOB_ERROR_TEMPORARY_ERROR;
    case KIND_BYTES:
        return true;
    case KIND_OPERATION:
        if (f->length != 32)
            return false;
        for (size_t i = 0; i < f->length; ++i) {
            uint8_t c = f->value[i];
            if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f'))
                return false;
        }
        return true;
    case KIND_BOOLEAN:
        return f->length == 1 && f->value[0] <= 1;
    default:
        return false;
    }
}
static bool valid_range(exob_range r) {
    return r.min.major == r.max.major && r.min.minor <= r.max.minor;
}
static const struct message_rule *find_message(uint16_t type) {
    for (size_t i = 0; i < sizeof(message_rules) / sizeof(message_rules[0]); ++i) {
        if (message_rules[i].type == type) {
            return &message_rules[i];
        }
    }
    return NULL;
}
static const struct field_rule *find_field(uint16_t id) {
    for (size_t i = 0; i < sizeof(field_rules) / sizeof(field_rules[0]); ++i) {
        if (field_rules[i].id == id) {
            return &field_rules[i];
        }
    }
    return NULL;
}
uint16_t exob_validate(const exob_frame *frame) {
    if (frame == NULL) {
        return EXOB_ERROR_INVALID_FRAME;
    }
    if (frame->version.major != EXOB_MAJOR || frame->version.minor < EXOB_MINOR) {
        return EXOB_ERROR_UNSUPPORTED_VERSION;
    }
    if (frame->flags != 0 || frame->field_count > EXOB_MAX_FIELDS) {
        return EXOB_ERROR_INVALID_FRAME;
    }
    const struct message_rule *rule = find_message(frame->type);
    if (rule == NULL) {
        return EXOB_ERROR_UNSUPPORTED_MESSAGE;
    }
    if ((frame->type == EXOB_MSG_MESSAGE_ACCEPTED || frame->type == EXOB_MSG_NATIVE_EVENT) !=
        (frame->sequence != 0)) {
        return EXOB_ERROR_INVALID_REQUEST;
    }
    uint32_t seen = 0;
    uint16_t prev = 0;
    size_t size = 0;
    for (size_t i = 0; i < frame->field_count; ++i) {
        const exob_field *f = &frame->fields[i];
        if (f->id == 0 || f->id <= prev || (f->value == NULL && f->length > 0)) {
            return EXOB_ERROR_INVALID_FRAME;
        }
        prev = f->id;
        if ((size_t)f->length + 4u > EXOB_MAX_PAYLOAD - size) {
            return EXOB_ERROR_INVALID_FRAME;
        }
        size += 4u + f->length;
        const struct field_rule *r = find_field(f->id);
        if (r == NULL) {
            if ((f->id & 0x8000u) != 0) {
                return EXOB_ERROR_INVALID_REQUEST;
            }
            continue;
        }
        uint32_t bit = UINT32_C(1) << f->id;
        if ((rule->allowed & bit) == 0 || !valid_field(f, r)) {
            return EXOB_ERROR_INVALID_REQUEST;
        }
        seen |= bit;
    }
    const bool audit = (seen & (UINT32_C(1) << EXOB_FIELD_AUDIT)) != 0;
    if (frame->type == EXOB_MSG_LOCAL_OBSERVATION &&
        size + EXOB_HEADER_SIZE > (audit ? EXOB_LOCAL_AUDIT_MAX_FRAME : EXOB_LOCAL_MAX_FRAME)) {
        return EXOB_ERROR_INVALID_FRAME;
    }
    if ((seen & rule->required) != rule->required) {
        return EXOB_ERROR_INVALID_REQUEST;
    }
    if (frame->type == EXOB_MSG_HELLO) {
        const uint8_t *a = frame->fields[0].value, *b = frame->fields[1].value;
        if (a == NULL || b == NULL) {
            return EXOB_ERROR_INVALID_REQUEST;
        }
        exob_range range = {{a[0], a[1]}, {b[0], b[1]}};
        if (!valid_range(range)) {
            return EXOB_ERROR_INVALID_REQUEST;
        }
    }
    return EXOB_ERROR_OK;
}
uint16_t exob_negotiate(exob_range a, exob_range b, uint64_t a_caps, uint64_t b_caps,
                        exob_version *selected, uint64_t *caps) {
    if (selected == NULL || caps == NULL) {
        return EXOB_ERROR_INVALID_REQUEST;
    }
    *selected = (exob_version){0, 0};
    *caps = 0;
    if (!valid_range(a) || !valid_range(b) || a.min.major != b.min.major) {
        return EXOB_ERROR_UNSUPPORTED_VERSION;
    }
    uint8_t lo = a.min.minor > b.min.minor ? a.min.minor : b.min.minor;
    uint8_t hi = a.max.minor < b.max.minor ? a.max.minor : b.max.minor;
    if (lo > hi) {
        return EXOB_ERROR_UNSUPPORTED_VERSION;
    }
    *selected = (exob_version){a.min.major, hi};
    *caps = a_caps & b_caps;
    return EXOB_ERROR_OK;
}
