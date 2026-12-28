# Protocol and event service

The [C codec](../protocol/README.md) handles framing, validation and negotiation. Without
`observer_directory` the module performs only a draft 0.1 HELLO with zero
capabilities. With a directory, the worker negotiates events and native-events.
It sends MESSAGE_ACCEPTED with events alone and NATIVE_EVENT only when the
agent selects both bits. The native
event name comes from Exim and the Exim ID is optional for native events.
Envelope addresses require the [private audit options](events.md) and a
receiver that negotiates AUDIT_EVENTS. Keep the WAL and replay store private.
The event worker never sends message headers or free-form SMTP replies.

In the default best-effort mode the event connection is send-only after
HELLO_ACK. Unexpected inbound data invalidates the session. The next event
opens another one. With the [write-ahead log](#optional-write-ahead-log) enabled,
the worker requires DURABLE_EVENTS and waits for an EVENT_ACK matching each
record before removing it. A permanent rejection moves a record to the
rejected set when space permits. Other unacknowledged records stay pending.
[ADR 0005](adr/0005-event-worker.md) describes the local transport and counter.

## Provisioning a new producer

Use a persistent local directory owned by the unprivileged Exim user with mode
0700 and trusted parent directories. Provision these files once, before starting
the service, as that user, with mode 0600.

- `server_id` contains a unique durable protocol identifier followed by LF.
- `sequence` contains the last allocated unsigned decimal number followed by LF.
  Use 0 only for a new identity. A missing or malformed counter prevents startup.

Configure `observer_enabled = true`, `observer_directory` with that absolute path
and `observer_events_socket` with the agent's absolute SEQPACKET socket path.
Run the matching patched binary as the Exim user with `-bObserverEvents` and
no other arguments. It owns `submit.sock`. A stale socket is replaced only
under the exclusive service lock. If a crash leaves `sequence.new`, stop the
worker and verify the authoritative sequence file before removing that unused
temporary file. Never reset the sequence to repair a failed start. A failed
write, such as on a full disk, stops the worker after it removes its own
temporary file. Free space and restart it.

Use a supervisor and monitor worker exits, disk space and sequence gaps.
A slow or missing agent can cause loss. SMTP and delivery continue normally.

## Optional message correlation

Set `observer_tracking = true` together with `observer_enabled` to replace
incoming X-Observer-Tracking headers before normal spool commit. This changes
outgoing mail even with the event worker offline. The default leaves mail
untouched. Only MESSAGE_ACCEPTED carries the generated tracking_id and only
with negotiated tracking. Join delivery events by server_id and exim_id.
See [ADR 0007](adr/0007-tracking.md).

## Local queue service

Set `observer_enabled = true`, `observer_control = true` and an absolute
`observer_directory` as above. Start `exim -bObserverControl` as the Exim
account. This service owns control.sock and control.lock. It can run without
the event worker or its sequence files. Send one HELLO then one command per
SEQPACKET connection, using the [control contract](../protocol/docs/control.md).

The service exposes count, lexical pages of up to 128 IDs and single-message
frozen state and body size on the default queue. Each page rescans the queue.
Only `observer_inspection = true` enables message headers, body and, when
message_logs is enabled, message log reads in chunks up to 32768 bytes. Treat
these bytes as private untrusted data. Busy messages can be queried later.
All switches default off. See [ADR 0008](adr/0008-control.md).

## Changing the queue

Enable `observer_mutations = true` only for an authorized local agent.
This is independent of inspection. Freeze, thaw and removal call native
queue_action. Removal is destructive, including native cleanup of incomplete
messages. Retry and force additionally require `deliver_drop_privilege = true`
and a delivery configuration that works with the unprivileged account.

Retry runs a normal attempt. Force overrides retry timing and hold_domains
without requesting a manual thaw. Native expiry and automatic thaw rules still
apply. Success indicates an attempt, with final results in Exim logs and events.
Use a fresh random 32-character lowercase hexadecimal operation_id per logical
change. Reuse it across connection failures. Read [ADR 0009](adr/0009-mutations.md)
for replay, storage and reconciliation requirements.

## Additional queue options

Set observer_queues to an explicit comma-separated list such as slow,bulk.
Queue names use 1–32 ASCII letters, digits, underscores or hyphens.
Use no spaces around commas. The names input, scan, db and msglog are
reserved for spool directories. Use default only as a move destination
to return to the main queue. A service does not discover queues from paths.
MESSAGE_ENVELOPE requires inspection. Its statuses reflect the original
recipient list and completed tree. An outstanding journal returns busy.
Enable observer_envelope_changes together with observer_mutations for move,
add-recipient, edit-sender or bounce. Bounce also requires unprivileged delivery.

## Optional write-ahead log

Enable observer_wal on the event worker only after the agent supports
DURABLE_EVENTS and persistent event storage. The default continues to use
best-effort sessions. WAL mode reserves a sequence and syncs each canonical
record under the service directory before forwarding. It sends one at a time
and removes it only after a matching server and sequence acknowledgement.
If the agent rejects a record permanently, the worker renames it to
rejected-<sequence> and continues with the next one. It keeps at most 1024
rejected files. Beyond that a rejected record stays pending and holds back later
ones. Reconnection replays the original bytes. Restart scans pending records in
sequence order. Never delete or reset the identity, counter or pending files.
A damaged record or identity mismatch stops delivery. Inspect any interrupted
wal.new or sequence.new write with the service stopped before recovery.

The worker retains up to 16384 records of at most 6144 bytes each. At capacity
it drops new observations. events.status reports pending, worker drops and
sample time in seconds, followed by the number of rejected files. Drops reset
at worker restart. The kernel queues up to `net.core.somaxconn` submissions
while the worker syncs the previous ones. A longer burst loses observations.
Socket loss before the worker receives a record is outside this count.
Monitor both queue capacity and free inodes. SMTP callbacks remain nonblocking.
Timeouts, crashes before publication and disk faults can still leave sequence gaps.

Rejected files hold the original event, including private audit data. A producer
newer than the agent is one cause. To send them again, update the agent, stop the
worker, rename each file back to wal-<sequence> and start the worker. Remove a
file only after deciding that the event can be lost.

## Pending recipient snapshots

QUEUE_PENDING is a separate read-only capability, enabled only when the
control service, WAL, private audit, envelope audit and queue audit are all
enabled. It returns reception time, sender, pending original recipients,
frozen status and body size for one message on the selected queue. The
agent paginates IDs and requests each envelope separately. A journal or
a concurrent delivery can make an item temporarily unavailable. This
command requires neither general inspection nor mutation permission.
Only enable this combination for a private, same-UID consumer.
