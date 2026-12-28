/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OBSERVER_SERVICE_H
#define OBSERVER_SERVICE_H
#include "exim_observer_protocol.h"
#include <stdbool.h>
#include <sys/types.h>

int observer_directory(const char *path);
int observer_listener(int dir, const char *path, const char *name);
int observer_accept(int listener);
bool observer_readable(int fd, int timeout);
const exob_field *observer_field(const exob_frame *frame, uint16_t tag);
/* Take one record of up to cap bytes, without waiting. The frame borrows from wire. */
uint16_t observer_receive(int fd, uint8_t *wire, size_t cap, exob_frame *frame);
bool observer_send(int fd, const exob_frame *frame);
bool observer_submit(const char *path, uid_t uid, const char *name, const char *id,
                     const char *tracking, const char *details, const char *audit);
int observer_control_service(const char *directory, bool inspection, bool mutations, bool changes,
                             bool pending, const char *queues);
int observer_forward(const char *directory, const char *agent, bool durable, bool reports);
#endif
