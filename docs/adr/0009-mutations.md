# Durable operation identities for queue changes

Queue actions require an explicit configuration switch, CONTROL_V1,
QUEUE_CONTROL and the relevant action bit. The service never changes admin
flags or obtains extra credentials. Only offer retry and force when
deliver_drop_privilege is enabled. No privileged re-exec fallback is provided.

Before calling Exim, exclusively create a private op-<operation_id> file with
the decimal request type, a space, the validated message ID and LF. Sync the
file and directory. A dedicated child closes the control descriptors and
calls queue_action or deliver_message with no pre-lock. Both functions manage
their own spool locks and may change process-wide state. Native stdout is
discarded. The caller waits for an explicit outcome, appends a single plus
or minus byte and syncs before replying. An interrupted or damaged record
cannot authorize a second execution.

A lost response can be queried by repeating the same operation ID, command
and target. Successful replays describe the historical outcome even if the
message state has since changed. Failed or ambiguous results return
TEMPORARY_ERROR. Native boolean results cannot reliably distinguish a lock,
a missing message, unchanged state or partial cleanup. An administrator must
reconcile the current queue and logs before issuing a new operation ID.
This gives at most one attempt per key while the record is retained. It does
not guarantee completion across crashes.

Keep the directory private, persistent and exclusive to this queue. Plan disk
and inode capacity for one file per operation. There is no automatic expiration.
Deleting a record, rolling back storage or changing directories removes replay
protection. Monitor the service with a supervisor. Long deliveries can delay
other commands, and a client disconnect does not cancel an action.

Patch 0013 requires a second option, observer_envelope_changes, for editing
an address, moving a message or giving up delivery. Restrict addresses to
a simple qualified subset and let Exim parse tainted values. Never expose
an arbitrary expansion or command line. The private durable binding includes
any queue and argument and can contain sensitive addresses. Keep these records
as an audit trail. The local user is the sole principal. The Exim main log
records the native outcome. Bounce can generate a new message.
