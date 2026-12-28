# Control and inspection

The initiator sends HELLO and waits for HELLO_ACK. All commands use sequence zero
and a nonzero uint64 request_id unique among outstanding requests. Each request
gets one terminal response with the same request_id, either the command response
or ERROR. Reject duplicate or unmatched responses. A connection error can omit
request_id. The plugin supports one command per connection.

QUEUE_COUNT on the default queue requires only queue-count and returns a
uint64 queue_count. All other commands require CONTROL_V1 (bit 16) and their
operation bits. Any command, including QUEUE_COUNT, can supply queue_name
with the additional NAMED_QUEUE capability. Omit it for the default queue.
The table omits queue_name and the request_id echoed in each response.
The registry defines the wire types. Brackets indicate optional fields.

| Command                | Additional gates                 | Request                | Success           |
| ---------------------- | -------------------------------- | ---------------------- | ----------------- |
| QUEUE_LIST             | queue-list                       | limit, [cursor]        | data, [cursor]    |
| QUEUE_GET              | queue-list                       | exim_id                | frozen, body_size |
| MESSAGE_GET_HEADERS    | message-headers                  | exim_id, offset, limit | data              |
| MESSAGE_GET_BODY       | message-body                     | exim_id, offset, limit | data              |
| MESSAGE_GET_LOG        | message-log                      | exim_id, offset, limit | data              |
| MESSAGE_FREEZE         | queue-control and freeze         | exim_id, operation_id  | operation_id      |
| MESSAGE_THAW           | queue-control and thaw           | exim_id, operation_id  | operation_id      |
| MESSAGE_REMOVE         | queue-control and remove         | exim_id, operation_id  | operation_id      |
| MESSAGE_RETRY          | queue-control and retry          | exim_id, operation_id  | operation_id      |
| MESSAGE_FORCE_DELIVERY | queue-control and force-delivery | exim_id, operation_id  | operation_id      |

## Read semantics

Each count, page or chunk is independent. A message may disappear between
calls. Validate Exim IDs and cursors against the local message ID grammar before
any spool access. Return INVALID_MESSAGE_ID for invalid selectors. Queue pages
contain up to limit (1–128) unique ASCII identifiers in ascending byte order,
each terminated by LF. The cursor is exclusive. A response cursor is the final
ID when more results may exist. Its absence ends iteration.

Inspection uses zero-based byte offsets and limits of 1–32768 bytes. A short
response indicates end of content. An offset at or beyond the end yields empty
data. Exclude deleted headers and internal spool records. Body size counts only
body bytes. Never interpret data as trusted text. Enforce range and capability
limits in the service before accessing a message.

In Go, use `protocol.CheckResponse(request, response)` to correlate a reply
after decoding. A successful inspection requires both a valid request limit
and a data length at or below that limit. A correlated ERROR returns the
peer's error code. Check negotiated capabilities separately before sending
the request.

## Mutation semantics

Use a fresh random 128-bit operation_id encoded in lowercase hexadecimal.
Before applying an action the service must durably bind it to command and
exim_id. A replay echoes the saved outcome with the new request_id. Reject key
reuse with different arguments. An incomplete attempt returns TEMPORARY_ERROR
and requires reconciliation. Never automatically repeat an uncertain action.
Keep records for the entire replay lifetime. Check permissions on every request.

Freeze and thaw change queue state. Remove deletes the queued message.
Retry requests an ordinary attempt subject to native rules. Force requests an
attempt overriding retry timing. Neither guarantees recipient delivery.

[Operational extensions](adr/0008-operations.md) add commands 12–18 with request base 0x0300 and response base 0x0400.

## Private queue snapshot

QUEUE_PENDING (command 19) requires CONTROL_V1 and QUEUE_PENDING (bit 28).
Request one exim_id and optionally queue_name with NAMED_QUEUE. A successful
response includes data, frozen and body_size. Use the same LF-terminated UTF-8
format as MESSAGE_ENVELOPE, restricted to pending original recipients. The
first line is the reception time in Unix seconds, the second is the envelope
sender (empty for a null reverse path), and each remaining line starts with
0 followed by the pending address. An empty recipient list is valid. Omit
completed recipients. Never send message content or a truncated record.
Return MESSAGE_BUSY for a pending journal and TEMPORARY_ERROR on overflow.
This capability requires private queue and envelope audit authorization at
the producer. It grants no header, body, log or mutation access. Peers that
do not negotiate it continue to use existing commands.
