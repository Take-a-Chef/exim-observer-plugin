# Compatibility

The minimum version is **Exim 4.100.2**. Only releases with a verified archive,
complete source manifest and tested patch set are eligible for builds.

| Exim    | GCC 16.2.1                       | Clang 23.1.8                     | Linux amd64 integration                                                                 |
| ------- | -------------------------------- | -------------------------------- | --------------------------------------------------------------------------------------- |
| 4.100.2 | Full patched Exim + module built | Full patched Exim + module built | Module load, two-recipient SMTP acceptance/delivery, native delivery/complete callbacks |
| 4.100.3 | Full patched Exim + module built | Full patched Exim + module built | Same checks                                                                             |

Verified locally on 2026-12-28. Both releases also exercise proc:deliver and
RFC 2047 Subject expansion. The integration suite runs with the agent absent,
with and without an administrator event_action. Existing expansion executes alongside
the module callback. Standalone handshake tests cover absent/malformed peers,
capability rejection, oversized ACKs, reconnection after full/partial peer closure,
closed-standard-stream descriptor isolation, preserved
errno and descriptor reinitialization after fork; ASan/UBSan pass.
Shared protocol canonical/malformed vectors pass. clang-tidy and cppcheck cover
the standalone socket and event worker components; the Exim-facing module has strict compiler
warnings, not a claimed complete Exim static-analysis or sanitizer audit.

## ABI and patches

Rebuild observer_miscmod.so with each version's generated headers/configuration.
The loader uses observer_module_info and checks MISC_MODULE_MAGIC. Original misc
ABI is MMM1 in both releases. The generic event extension uses private **OBS3**
(0x4f425333); rebuild **all** misc modules. It is not an upstream-assigned ABI.

Both releases share the following patches. The 4.100.3 directory links to the common
files in `patches/exim-4.100.2/`. Every patch that adds an option registers it as a sorted
`opt_misc_module` alias in `readconf.c`.

| Patch                            | Purpose                                                                                                               |
| -------------------------------- | --------------------------------------------------------------------------------------------------------------------- |
| 0001-observer-module-options     | Load the module when one of its options is set                                                                        |
| 0002-miscmod-event-hook          | Add the event callback to the descriptor in `structs.h` and its dispatcher in `drtables.c`, called from `deliver.c`   |
| 0003-core-diagnostic-correctness | Fix the no-TLS return and the duplicate-option mask precedence. See [ADR 0004](docs/adr/0004-compiler-diagnostics.md) |
| 0005-module-service              | Add the service entry point and `-bObserverEvents`. See [ADR 0005](docs/adr/0005-event-worker.md)                     |
| 0006-event-directory             | Add `observer_directory`                                                                                              |
| 0007-accepted                    | Raise `msg:accepted` after the spool files close. See [ADR 0006](docs/adr/0006-acceptance.md)                         |
| 0008-event-coverage              | Raise the events that Exim skips without an action. See [events](docs/events.md)                                      |
| 0009-tracking                    | Add the hook that runs before the spool write. See [ADR 0007](docs/adr/0007-tracking.md)                              |
| 0010-control                     | Add `-bObserverControl`. See [ADR 0008](docs/adr/0008-control.md)                                                     |
| 0011-mutations                   | Add `observer_mutations`. See [ADR 0009](docs/adr/0009-mutations.md)                                                  |
| 0012-daemon-status               | Report the daemon counters through the notifier socket                                                                |
| 0013-queue-options               | Add `observer_queues` and `observer_envelope_changes`                                                                 |
| 0014-wal                         | Add `observer_wal`                                                                                                    |
| 0015-event-details               | Give the events their address, SMTP code, message size and next retry                                                 |
| 0016-audit                       | Add the audit options, the ACL context and the lifecycle events                                                       |

Only 4.100.3 needs `0004-store-range-diagnostic.patch`. It corrects the integer
format for the source line in `store_verify_range()` without changing the range
check or its failure path.

All patches apply with zero fuzz to temporary copies. Original file hashes are checked
before and after each build. No static-module integration is implemented.

## Protocol and feature limits

Patches 0005 and 0006 add the isolated service mode and directory option.
Both releases are tested with a synthetic agent, restart, exclusive counter
ownership and a malformed sequence. See [protocol](docs/protocol.md) and
[ADR 0005](docs/adr/0005-event-worker.md) for provisioning and loss semantics.

Other constraints identified in the sources:

- Main daemon drops privileges; direct force delivery cannot generally replace
  Exim's normal re-exec privilege path.
- Queue listing is textual; its private scanner changed and allocates a full list.
- Central event_raise alone misses guarded defer/DNS/TLS/internal-failure calls.
- Tracking insertion must precede header commit; acceptance must follow data close.
- Cutthrough and blackhole reception need separate acceptance semantics.

Hosted CI builds and tests both releases with the GCC and Clang of Ubuntu 24.04.
Minimal integration builds disable TLS, DKIM, DNSSEC, filters and optional
authentication libraries. Separate GCC builds exercise mutual STARTTLS with OpenSSL
and GnuTLS on both releases.

Compiler warnings are audited separately for the plugin and Exim core. See
[compiler audit](docs/compiler-audit.md): the plugin passes `-Werror` with both
compilers; Exim retains its upstream warnings without blanket `-Werror`.
Targeted regressions cover the no-TLS return and singleton/repeatable options.

## Control integration

Patches 0010 and 0011 add foreground control and opt-in queue changes on both
releases. The control schemas require an updated agent. Private spool
tests use a synthetic peer, a two-recipient appendfile transport and a held
domain. They cover capability rejection, lock contention, message ranges,
journal replay across restart, ambiguous results and every queue change.
They do not exercise privileged delivery, production transports or a live agent.
