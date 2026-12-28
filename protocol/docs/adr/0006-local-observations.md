# Separate observation from durable event identity

SMTP processes must never wait for disk, a peer or a sequence allocator.
A local producer worker owns a durable server identity and counter. A trusted
local process may submit one LOCAL_OBSERVATION (0x0601) on an authenticated
local record socket. This connection has no HELLO or replay contract. Only [received reports](../events.md#received-mail-reports) request a reply.
It is separate from all negotiated agent and control sessions. The record is
bounded to 512 bytes including framing unless it carries the optional
[audit field](../protocol.md#private-audit-events). That extension allows
5120 bytes including framing. Only the producer assigns sequence and
event ID. Loss before forwarding or gaps after reservation are possible.

The submission has sequence zero, timestamp and native_name (tag 16, identifier,
maximum 64 bytes), with optional exim_id and tracking_id. The name
`msg:accepted` requires exim_id at the producer and becomes MESSAGE_ACCEPTED.
Other names become NATIVE_EVENT (0x0111), with the same nonzero sequence,
server_id, event_id and timestamp rules as MESSAGE_ACCEPTED, required
native_name and optional exim_id and tracking_id. Names describe observations,
not inferred delivery outcomes. No free-form diagnostic data is sent.

NATIVE_EVENT requires events and native-events (bit 15). Tracking requires
tracking as well. Existing peers can continue negotiating just events.
Unknown optional fields follow the original framing rules and are not
promoted from submissions. Receivers must reject local records on agent links.
