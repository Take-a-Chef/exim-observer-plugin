# Bounded control operations

The initial count request cannot express message selection or mutation safety.
Keep its bytes and capability unchanged. Enable the previously reserved command
schemas only with a new CONTROL_V1 gate and the operation bits in
[control](../control.md). Existing agents can continue to negotiate count alone.

Use independent bounded ranges and a lexical cursor to avoid long-lived server
snapshots. The queue can change between calls. Treat returned bytes as untrusted
binary content. A request identifier is connection-local and insufficient for
replaying destructive changes. Bind a durable operation identifier to one target
and action before execution. An uncertain attempt requires reconciliation.
