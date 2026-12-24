# Isolate event sequencing from SMTP and delivery

The private OBS2 misc ABI (0x4f425332) adds a service entry point to OBS1.
Rebuild Exim and every misc module together. Patch 0005 dispatches a dedicated
foreground service after readconf, privilege drop and tcp_init in src/exim.c
on both releases. It requires the unprivileged Exim user and group, the native
admin check and an exclusive command-line mode. An external supervisor starts
the process. The module never starts an Exim executable or forks an SMTP listener.

Short-lived Exim processes cannot wait for negotiation or synchronize a durable
counter. They send one bounded LOCAL_OBSERVATION over a fresh local Unix
SEQPACKET socket. A nonblocking connect, peer verification or send failure
drops that observation. No queue, file write or retry runs in the callback.
The worker and agent check SO_PEERCRED and use the Exim UID. The private
submit.sock also accepts submissions from UID 0 because a delivery process
can still have elevated privileges. This exception applies only to submissions.

One worker exclusively locks the private directory and reads a provisioned
server_id and sequence. Before each event it writes the next high-water mark to
a new file, fsyncs, renames and fsyncs the directory. It exits on persistence
failure or exhaustion. The agent may receive gaps. In the default best-effort mode
there is no replay buffer or acknowledgement of individual events. A second worker
cannot allocate from the same directory. Never share an ID across directories,
restore old counter values or reuse an identity after losing state.

Patch 0014 adds optional observer_wal. This supersedes best effort after local
publication for peers with negotiated durable acknowledgements. See
[limits and recovery](../protocol.md#optional-write-ahead-log). Worker state
is private to one producer. Retention of acknowledged identities must outlast
the interval during which the worker can replay them.
