# Changelog

Software version and wire-protocol version are independent. All work is experimental.

## Unreleased

### Added
- Include negotiated per-recipient delivery, SMTP, retry, authentication and TLS observations.
- Persist up to 16384 pending events and replay until an authenticated durable ACK.
- Query live SMTP concurrency and daemon queue runners through the local notifier.
- Sample default queue statistics and spool capacity in one pass.

- Gate freeze, thaw, retry, force and removal on explicit authorization and durable operation IDs.

- Isolated queue queries and gated, bounded header, body and log inspection.

- Optional tracking header before spool commit and negotiated acceptance correlation.

- Observe ACL failures, deferrals, DNS failures, internal failures and peer certificates.

- Send MESSAGE_ACCEPTED after successful final close of a normal spool.

- OBS2 event worker with authenticated local submissions, native event forwarding and persistent sequencing.

- Strict GCC/Clang compiler matrix, separate module diagnostic logs and an audit
  distinguishing plugin results from patched Exim core results.
- Exim 4.100.2 and 4.100.3 source analysis, immutable manifests and integration patches.
- SMTP checks for RFC 2047 header expansion and the native proc:deliver callback.
- Native C misc module, Exim configuration aliases and fail-open Unix handshake.
- Generic native event callback with private OBS1 ABI: all misc modules must rebuild.
- Full GCC/Clang builds and real two-recipient SMTP/delivery tests.
- Shared C protocol vectors, standalone sanitizers/static analysis and CI definition.

### Changed

- Keep the protocol specification, C codec and vectors in `protocol/`, with their history.
  Builds no longer need a second checkout or `protocol.lock.json`.

- License the protocol under GPL-2.0-or-later like the plugin. It was Apache-2.0 in its
  separate repository.

- Use Take-a-Chef repository links and pin the protocol's module migration.

- Limit strict warning enforcement to the plugin; preserve upstream Exim syntax
  and report its diagnostics separately.

### Deprecated

- None.

### Removed

- Support for Exim releases before 4.100.2.
- Broad Exim control-flow and warning-cleanup patches; retain only the two
  shared fixes and the release-specific store diagnostic correction.

### Fixed

- Keep an audit event whose address is not UTF-8. The module lost the whole event;
  now it leaves out that value and marks the record as incomplete. MESSAGE_ENVELOPE
  and QUEUE_PENDING answer INVALID_REQUEST instead of data that is not UTF-8.

- Retry the agent on time after the system clock steps back.

- Stop both services from spinning when no file descriptor is free.

- Keep the audit events of a message with many recipients. The submission socket
  queued 64 events; it now queues as many as the kernel allows.

- Open another agent session for the event that finds the previous one closed. In
  best-effort mode that event was lost, and with the WAL it waited one second.

- Set aside a durable event that the agent rejects permanently. It no longer blocks
  later events. `events.status` reports how many are kept.

- Remove the worker's own temporary file when a write fails. A full disk no longer
  freezes `events.status` or stops the worker again after space returns.

- Reject duplicate acknowledgements on a negotiated event socket and reconnect.

- Exim 4.100.3 prints the line number as an integer in the store range diagnostic.
- In both builds the logging helper returns its buffer when TLS is
  disabled. The parser rejects duplicate singleton options and accepts repeatable ones.
- Avoid duplicate parallelism flags when invoking Exim recursive make.
- Make integration depend on a successful current build for every invocation,
  including parallel `make build integration` and keep-going mode.
- Keep observer sockets above descriptor 2 when Exim closes standard streams.
- Detect peer write-half shutdown after handshake instead of retaining a stale session.
- Reject disabled C/Python test assertions to prevent false successful test results.
- Detect agent disconnection after handshake and reconnect on the next callback.
- Count transport EOF separately from malformed protocol packets; preserve errno
  during explicit socket cleanup.
- Rebuild unit tests for compiler/flag changes; order build before integration
  under parallel make; preserve build logs during patch-only checks.

### Security

- Bounded nonblocking IPC, preserved errno and fork-aware descriptor reset.
- SHA-256-pinned source archives and complete source manifests.
