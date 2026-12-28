# Events

`spec/events.yaml` reserves MESSAGE_RECEIVED, MESSAGE_ACCEPTED, MESSAGE_REJECTED,
RECIPIENT_ADDED, DELIVERY_START, DELIVERY_SUCCESS, DELIVERY_DEFER, DELIVERY_FAIL,
MESSAGE_COMPLETE, MESSAGE_FROZEN, MESSAGE_THAWED, MESSAGE_REMOVED, BOUNCE_RECEIVED,
DSN_RECEIVED, OPEN, and CLICK. Of these events only MESSAGE_ACCEPTED has a payload schema. The separate
[NATIVE_EVENT and local submission schemas](adr/0006-local-observations.md)
carry observations without assigning meanings to reserved event IDs.

MESSAGE_ACCEPTED records a message accepted for processing, not a delivery
success. It requires the events capability and a nonzero header sequence,
server_id, exim_id, event_id, and timestamp. Optional tracking_id requires tracking;
optional sender can be empty for the SMTP null reverse path. See
[protocol fields](protocol.md) for exact tags and lengths.

Sequence is scoped to a durable logical server_id, not a process, agent, or
connection. A producer must serialize allocation across processes for that server,
start at 1, increase monotonically for new events, and preserve values on replay.
Restart must not reset the counter. If durable identity/counter state is lost,
provision a new server_id before emitting. uint64 exhaustion also requires a new
server_id; wrapping is forbidden. Server identifiers must distinguish independent
producer domains. The protocol does not implement allocation or persistence.

Receivers deduplicate by `(server_id, sequence)`. event_id is a producer-assigned
stable event reference for correlation and must remain unchanged on replay; it
is not an alternative deduplication key. Reusing an identity for different content
is a protocol violation. A replay uses the original frame values, including time.
Out-of-order arrival can occur during replay; do not discard every sequence below
the largest seen. Track received identities or contiguous durable watermarks.

Sequence gaps permit loss detection but do not prove permanent loss.
[Durable events](adr/0008-operations.md) add an explicit EVENT_ACK per record
after negotiation, so a producer can replay unacknowledged records. This draft
has no replay request message and promises neither exactly-once delivery nor an
event delivery transport.

## Received mail reports

The opt-in AUDIT_REPORTS capability (bit 29) adds two NATIVE_EVENT names.
Both require EVENTS, NATIVE_EVENTS, DURABLE_EVENTS and AUDIT_EVENTS. The DSN
bit and DSN_RECEIVED message remain reserved. The Exim ID identifies the
incoming report. Never substitute a claimed original queue ID.

- `report:dsn` uses `kind=dsn`, a recipient, an enhanced status and the
  [DSN action](https://www.rfc-editor.org/rfc/rfc3464#section-2.3.3) as
  `stage` (failed, delayed, delivered, relayed or expanded).
- `report:arf` uses `kind=arf` and the lowercase
  [feedback type](https://www.rfc-editor.org/rfc/rfc5965#section-3.1)
  as `stage`. Send a single record without recipient for redacted reports.

Emit one record per reported recipient with a one-based `index`. The only
optional detail is `mid_sha256` for the attached original Message-ID, gated
by EVENT_DETAILS. Treat the digest and all report data as unverified. Keep
them separate from observed SMTP results. Never send message bodies, raw
headers, diagnostic prose or attachments.

On the private submission socket the same names use LOCAL_OBSERVATION.
For reports only, the worker returns EVENT_ACK with its server ID and
assigned sequence after local WAL persistence. This confirms local storage.
Downstream acknowledgement is independent. A lost reply can lead to duplicate
submissions, identifiable by report Exim ID, server, kind and index.
