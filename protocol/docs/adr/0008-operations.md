# Operational extensions to draft 0.1

Keep the existing packet format. Every addition below requires negotiation.
An older server could ignore an optional field. Never send a named-queue
request without NAMED_QUEUE or silently retry it against the default queue.

- EVENT_DETAILS permits tag 25 on accepted and native events. Local producers
  can submit it in the existing 512-byte record. It contains space-separated
  ASCII key=value tokens, with no free text or addresses. Ignore unknown keys.
  Recipient numbers are one-based original envelope positions when known.
- DURABLE_EVENTS adds EVENT_ACK (type 4, sequence zero) from the agent with
  server_id and ack_sequence (tag 27, nonzero uint64). Acknowledge only after
  durable publication or verified identical replay. One event is outstanding.
  On disconnect or timeout replay identical bytes, requiring the original
  features. An agent that can never accept a record replies ERROR with
  INVALID_REQUEST and no request_id, then closes. The producer may set that
  record aside and continue. Every other error, disconnect or timeout keeps the
  record pending. Agents must not use INVALID_REQUEST for temporary faults.
  There is no cumulative ACK. Before local persistence loss remains
  possible. Keep the legacy best-effort session available.
- NAMED_QUEUE adds optional queue_name (24, identifier, 32 bytes) to commands.
  Omission means the default queue. Allowlist names at the service. Bind queue
  and argument (26, UTF-8, max 320 bytes) into mutation replay identity.
- All new commands require CONTROL_V1 and their specific capability.
  QUEUE_STATS and DIAGNOSTICS take request_id and return request_id plus
  data with a UTF-8 JSON object. Stats report messages, frozen, body_bytes,
  oldest_seconds, skipped, spool_free_bytes and spool_free_inodes. Incomplete
  samples must expose skipped counts. Diagnostics report build/driver
  information and live process counts when available.
- MESSAGE_ENVELOPE requires ENVELOPE and an Exim ID. Data contains lines
  terminated by LF. The first is decimal reception Unix seconds, the second
  the sender. Each remaining line is a recipient prefixed by 0 (pending)
  or 1 (delivered). Reject ambiguous lines and oversized results. The data is
  UTF-8: answer INVALID_REQUEST when an address has a line break or is not.
- MOVE, ADD_RECIPIENT, EDIT_SENDER and BOUNCE additionally require QUEUE_CONTROL,
  an Exim ID and operation_id. All except bounce require an argument (destination
  queue or address). Echo operation_id on success. Use existing replay semantics.

Administration, retention, aggregation and alerting remain consumer policy.
