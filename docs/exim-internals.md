# Exim 4.100.2 and 4.100.3 internals

Locations refer to the unpatched trees. Each manifest records 458 SHA-256
digests and two symlinks. The build uses `OBSERVER_EXIM_VERSION=410002` or
`410003` and the selected release's generated headers.
See [compatibility](../COMPATIBILITY.md) for build and runtime evidence.

## Changes in 4.100.3

The implementation changes are confined to `src/expand.c`, `src/functions.h`,
`src/store.c` and `src/store.h`. The loader, option parser, descriptor and
event dispatch are unchanged. The new string helpers in `functions.h` follow
the declarations used by the event patch. They move `exim_fork` from line
1424 to 1438 without changing its behavior.

`find_header` now initializes the output length for an empty result and the
decode buffer size before RFC 2047 decoding. At `src/expand.c:5023`, Exim
calls `gstring_verify` on a reused expansion buffer. The integration test
expands an encoded Subject into an added header and checks the delivered value.
Observer does not retain Exim's header buffers or use its store allocator.

## Misc modules, loading and ABI

| Subject | Location | Behavior and integration constraints |
| --- | --- | --- |
| Descriptor | src/structs.h:1029 | `misc_module_info` holds the list link, name, magic, callbacks and pointer/count pairs for options, functions and variables. |
| Magic | src/structs.h:1050 | Extending MMM1 (0x4d4d4d31) requires a new magic and rebuilding every misc module. |
| Open library | src/drtables.c:128 | `mod_open` uses `LOOKUP_MODULE_DIR/<name>_miscmod.so` and RTLD_NOW. |
| Find module | src/drtables.c:326, 372, 383 | `misc_mod_load` resolves the module descriptor and checks magic before registration. `misc_mod_findonly` and `misc_mod_find` search the loaded list. |
| Initialize | src/drtables.c:300 | `misc_mod_add` links the descriptor before calling init. Failure only produces debug output. The triggering option has yet to be assigned. |
| Dispatch | src/drtables.c:401, 414, 424 | Connection init, SMTP reset and message init visit loaded modules. Returning FAIL from either init affects mail processing, so Observer returns OK. |
| Configuration | src/readconf.c:2518 | `opt_misc_module` loads a module and looks up its sorted option table. Main configuration aliases must also be sorted. |
| Build | src/miscmods/README, scripts/Configure-Makefile, scripts/Makelinks | Exim uses `SUPPORT_<name>=yes` or 2. Observer is an external dynamic module without static registration in drtables.c. |
| Debug and log | src/macros.h, src/local_scan.h:215 | Exim uses DEBUG(any) and log_write(int flags, format, ...). Observer uses the const-safe is_debug call. |

The required loader filename is **observer_miscmod.so**, with exported descriptor
**observer_module_info**. An exim-observer.so artifact can be an alias, but Exim
will not load that name merely because it exists. Modules must be built against
the headers/configuration of their target Exim. No universal .so is promised.

## Native events and call-site guards

| Subject | Location | Behavior and integration constraints |
| --- | --- | --- |
| Central dispatch | src/deliver.c:844 | Upstream `event_raise` skips absent actions. Otherwise it sets temporary globals, expands the action, logs errors, clears the globals and returns any nonempty result, optionally setting ERRNO_EVENT. Dispatch Observer before the guard and preserve errno. |
| Message context | src/deliver.c:882 | `msg_event_raise` sets temporary routing, recipient and host globals and uses transport event_action. A delivery failure without a transport becomes an internal failure. Copy bounded data synchronously. |
| Delivery start | src/deliver.c:6797 | `proc:deliver` precedes CONTINUED_ID and does not guarantee a spool lock or successful delivery. |
| Defer helper | src/transports/smtp.c:709 | `deferred_event_raise` returns immediately without transport event_action. |
| Internal failure | src/deliver.c:7531, src/queue.c:1487 | Callers check event_action before raising failures. |
| DNS and TLS | src/dns.c, src/tls-openssl.c, src/tls-gnu.c | The not_good path guards dns:fail. TLS verification depends on action guards or conditional callback registration. |

The named events include auth:fail, dane:fail, dns:fail, proc:deliver,
msg:complete, msg:defer, msg:delivery, msg:fail:delivery, msg:fail:internal,
msg:host:defer, msg:rcpt:defer, msg:rcpt:host:defer, smtp:connect, smtp:ehlo,
smtp:fail:protocol, smtp:fail:syntax, tcp:close, tcp:connect, tls:cert,
and tls:fail:connect.

smtp:connect and smtp:ehlo in transports/smtp.c are **outbound** transport events,
not incoming SMTP reception. msg:delivery is raised per successful address;
msg:complete is message-level and follows spool deletion. Transport host/recipient
deferrals are different scopes and must not collapse all recipients into one state.
The central msg:defer call is in the SMTP transport; it is not a universal local
transport/router deferral event. No received/accepted/rejected/recipient-added or
freeze/thaw lifecycle event is present under those names.

## Reception, IDs, headers and acceptance

| Subject | Location | Behavior and integration constraints |
| --- | --- | --- |
| Receive entry | src/receive.c:1919, 2029 | `receive_msg` clears message_id. Message init runs before all headers are available for tracking. |
| ID creation | src/receive.c:2982 | Time, PID and subtime form the ID before opening the -D spool file. |
| ID grammar | src/local_scan.h:114–124, src/exim.c:2110, src/macros.h | Validate current 6-11-4 and historical 6-6-2 IDs with the anchored regex or mac_ismsgid. Reject paths and control characters. |
| Recipients | src/receive.c:675 | `receive_add_recipient` records address, parent and DSN data. The DATA ACL and local_scan can remove recipients. |
| Headers | src/header.c:33, 258, 284 | header_testname, header_add and header_remove operate on the header list. Removal marks a header with `*`. |
| Header commit | src/receive.c:4208 | `spool_write_header` with SW_RECEIVING follows final ACL and local_scan changes. Host checking and blackholes bypass it. |
| Durability | src/receive.c | A failed fflush or fdatasync after header commit rejects SMTP or aborts local submission. Observer adds no fsync. |
| Final close | src/receive.c:4619, 4625 | fclose failure in TIDYUP can rescind logged acceptance, remove spool files and clear message_id. |
| Lifetime | src/receive.c | The tail of receive_msg resets header_list and header_last. Copy or encode metadata before then. |

The safe initial acceptance hook is after TIDYUP closes a normal spool, gated on
nonempty message_id, no host_checking, no blackhole, and cutthrough_done == NOT_TRIED.
It observes responsibility for a successfully spooled message, even with an ACL
fake rejection; do not equate wire SMTP response codes with spool acceptance.
Cutthrough and accepted-and-discarded messages need separate, explicitly documented
semantics before claiming complete reception coverage. A failed close must never
emit accepted. Tracking must be inserted before header commit, not in accepted
notification; otherwise it would not be persisted for delivery processes.

Already-available globals include sender_address, sender_host_address/port,
sender_helo_name, authenticated_id/sender, message_size, message_id, recipients_list,
received_time, header_list and tls_in when TLS is compiled. RFC Message-ID and
Content-Type can be located in header_list without body parsing. Native event
context includes deliver_localpart/domain, router_name, transport_name,
deliver_host/address/port and diagnostics; never treat a NULL or stale global as
proof of structured metadata. msg_event_raise does not populate every host field.

## Queue and delivery APIs

| Subject | Location | Behavior and integration constraints |
| --- | --- | --- |
| Count | src/queue.c:966 | `queue_count(void)` scans in count-only mode. Run this O(queue size) work outside the daemon poll loop. |
| List | src/queue.c:1043 | `queue_list(int,const uschar **,int)` reads headers and prints human-readable output. A paginated protocol needs a structured API. |
| Internal scanner | src/queue.c:129 | Static `queue_get_spool_list` takes s_order_t including newest-first. Listing allocates a full linked list, so exporting it alone cannot bound memory. |
| Mutation | src/queue.c:1221 | `queue_action` sets message_id, locks data, reads headers, checks permissions, mutates through spool functions and prints outcomes. Run it in an isolated child. BOOL and stdout cannot express every typed failure. |
| Freeze/thaw | src/queue.c, queue_action | MSG_FREEZE and MSG_THAW update deliver_freeze and manual_thaw via SW_MODIFYING. Already in the requested state returns FALSE. |
| Remove | src/queue.c, queue_action | MSG_REMOVE handles spool files, broken messages, ownership and guarded events. Avoid duplicating unlink logic. |
| Delivery | src/deliver.c:6786 | `deliver_message(id,forced,give_up)` owns a process and may chain messages. With give_up false, forced bypasses retry timing but preserves native eligibility and locking. |
| Fork | src/functions.h:1424 | `exim_fork` clears daemon_listen and sets process_purpose. The caller must handle module descriptors, credentials, signals and reaping. |

Do not pre-lock a message and then call queue_action/deliver_message: they acquire
their own data-file locks. queue_action permits freeze/thaw only for f.admin_user;
non-admin removal is restricted to real_uid == originator_uid. Do not set admin
flags merely because a control client connected. MSG_SHOW_* paths stream raw spool
files to stdout and should not serve as a structured header/body API.

## Spool reading and locking

| Subject | Location | Behavior and integration constraints |
| --- | --- | --- |
| Data lock | src/spool_in.c:39 | `spool_open_datafile` tries split and unsplit paths with O_RDWR, O_APPEND, CLOEXEC and NOFOLLOW. Nonblocking F_SETLK covers the initial ID line. A return of -1 with errno zero indicates a conflict, ENOENT a missing file. |
| Header parser | src/spool_in.c:370 | `spool_read_header` loads metadata, recipients and optional headers into global state. Isolate workers and distinguish parse errors from absence. |
| Header rewrite | src/spool_out.c | `spool_write_header` writes, syncs and closes a temporary file before renaming and syncing the directory. Never hand-edit -H. |
| Body offset | src/functions.h | `spool_data_start_offset` accounts for the leading ID line in both historical and current formats. Bound pread after validation. |
| Paths and logs | src/functions.h, src/queue.c | Use spool_fname and set_subdir_str. MSG_SHOW_LOG locates the message log, which may be disabled. A bounded reader would need NOFOLLOW. |

The stable mutation lock is on -D because -H is atomically replaced. Closing a
second descriptor for the same inode can affect process-associated fcntl locks;
avoid extra opens/closes in a process holding a delivery lock. Inspection needs
its own worker to avoid corrupting delivery globals or locks. Header-only
inspection can race removal; report a stable protocol error, not a crash.

## Daemon, listener ownership, forks and privileges

| Subject | Location | Behavior and integration constraints |
| --- | --- | --- |
| Main loop | src/daemon.c:1723 | `daemon_go` polls indefinitely in listener mode. Queue-only mode polls zero descriptors with a timeout. |
| Poll storage | src/daemon.c, daemon_go | Capacity starts at three and changes to listen_socket_count+2 for SMTP, TLS watch and notifier. Adding descriptors requires resizing. |
| Ancillary dispatch | src/daemon.c:2622 onward | tls_watch_fd and daemon_notifier_fd have distinct handlers. Keep module descriptors out of the SMTP accept path. |
| FD cleanup | src/daemon.c:152 | `close_daemon_sockets` runs in SMTP children, queue runners and SIGHUP restart. Children must leave the parent socket path intact. |
| Privileges | src/daemon.c:2405 | `exim_setugid` drops to exim_uid and exim_gid before the main loop. SMTP children inherit these credentials. |
| Delivery privilege | src/daemon.c:185, handle_smtp_call | An unprivileged delivery child re-execs Exim when deliver_drop_privilege is false. Direct delivery needs deliver_drop_privilege or a reviewed privileged worker. |
| Child cleanup | src/daemon.c:883, 1113 | handle_ending_processes and daemon_die manage children. Additional workers need their own PID accounting. |

A prospective generic module extension should expose a bounded poll registration,
readiness dispatch, and cleanup/fork notification, initialized only by daemon_go.
Do not create the listener in module init or each SMTP child. Listener and accepted
peers must be nonblocking, CLOEXEC and credential-checked with SO_PEERCRED. Bound
client count, work per poll iteration and outstanding workers. Expensive queue
scans/delivery must never run synchronously in this loop. No pthread is needed.
Observer needs no such extension: its [event worker](adr/0005-event-worker.md) and its
[control service](adr/0008-control.md) are separate processes that own their sockets.

The prohibition on invoking the Exim executable rules out copying the daemon's
normal privilege-regaining re-exec path into Observer. Advertise delivery-control
capabilities only when the current configuration/context can safely execute them;
do not circumvent the native privilege model.

## Patches and minimum compatibility layer

1. Patch 0001, `src/readconf.c`: sorted Observer option aliases following existing misc-module
   conventions with opt_misc_module.
   No second configuration parser is needed. This is the sole patch needed to
   load/configure an externally built minimal module.
2. Patch 0002, event dispatch: `src/structs.h` (append void callback, new local ABI magic),
   `src/functions.h` (dispatch/listener declarations), `src/drtables.c` (dispatch
   loaded callbacks), `src/deliver.c` (call before native action guard). Preserve
   errno around observers. Existing action return/errnop behavior stays intact.
3. Patch 0008, gated event blind spots: `src/transports/smtp.c`, `src/dns.c`,
   `src/queue.c`, `src/deliver.c`, and TLS backend registration/verify guards in
   `src/tls-openssl.c` / `src/tls-gnu.c`. Apply only scoped listener-aware changes,
   never an unrelated formatting pass. The patch also adds notifications in
   smtp_handle_acl_fail and post_process_one. See [events](events.md) for TLS coverage.
4. Lifecycle hooks: in `src/receive.c`, patch 0009 adds the pre-spool header callback
   and patch 0007 the separately gated post-close acceptance notification. Patch 0016
   raises the freeze and thaw notifications after successful queue_action writes.
5. Daemon counters: patch 0012 answers one more request in `src/daemon.c` and adds no
   descriptor to its poll loop.

Bounded queue iteration needs no patch. The static scanner of `src/queue.c` cannot
satisfy bounded pagination, so the control service reads the spool directories itself.
The compatibility header enforces the minimum Exim version and wraps debug selection.

## Service mode and event identity

On both releases patch 0005 adds the service callback to misc_module_info
and dispatches it after tcp_init in src/exim.c. It changed the private ABI to OBS2.
The worker owns its descriptors and sequence state separately from the SMTP
daemon. See [ADR 0005](adr/0005-event-worker.md).

### Standard descriptors during delivery

Before delivery, src/exim.c:6277 calls close_unwanted() defined at line 724.
It closes SMTP descriptors or standard input/output, and sometimes standard
error depending on debug and synchronous-delivery state. A later socket()
may return 0, 1 or 2. The plugin relocates any
such descriptor above STDERR_FILENO before connecting, preserving NONBLOCK and
CLOEXEC. A forked unit test closes all three standard descriptors and verifies they
remain closed while the observer completes its initial nonblocking send.

### Compiler-diagnostic corrections

In `src/smtp_in.c`, `add_tls_info_for_log()` places its return inside
`#ifndef DISABLE_TLS`; callers still use its result in the minimal build. The patch
returns the incoming buffer unchanged when TLS is disabled.

In `src/readconf.c`, `readconf_handle_option()` tests repeated options with
`!ol->type & (opt_rep_con | opt_rep_str)`, negating before masking. The patch tests
`!(ol->type & (opt_rep_con | opt_rep_str))`. Integration verifies singleton rejection
and repeated condition/header acceptance.

Patch 0003 contains only these two functional fixes. Upstream syntax is
preserved and diagnostics are recorded separately from strict plugin results.

In 4.100.3, `src/store.c:1202` passes the integer `line` to a second `%s`
when a range spans two store blocks. Exim reads that argument as a pointer
in `src/string.c:1851`. Patch 0004 changes that conversion to `%d`.
The regression compiles the extracted helper with format checking enabled.

Patch 0009 extends OBS2 to [OBS3](adr/0007-tracking.md) for header insertion.

On both releases patch 0010 reuses the service entry after tcp_init and the
spool chdir. Control uses exim_fork, queue_count, spool_sname, mac_ismsgid,
spool_open_datafile, message_subdir, spool_read_header, header_list,
f.deliver_freeze, spool_data_start_offset, message_logs and spool_fname as
described above. The page scan checks both lengths from local_scan.h without
allocating regex match data per entry. See [ADR 0008](adr/0008-control.md).

Patch 0011 adds the mutation option in readconf.c on both releases. The
isolated worker maps freeze, thaw and remove to queue_action with MSG_FREEZE,
MSG_THAW and MSG_REMOVE, respectively. It passes forced=false for retry,
forced=true for force and give_up=false in both deliver_message calls.
It requires deliver_drop_privilege and checks DELIVER_ATTEMPTED_NORMAL.
See [ADR 0009](adr/0009-mutations.md).

## Aggregate sampling (both releases)

QUEUE_STATS scans input and split directories once. Like queue_list in queue.c
it reads the atomic -H snapshot with spool_read_header, clears parser globals
and resets the store after each record. It obtains body sizes without opening
or locking the data file. This is a point-in-time estimate. Headers counted
during concurrent removal or unreadable records contribute to skipped.
statvfs measures free space and available inodes on the spool filesystem.

Patch 0012 adds NOTIFY_OBSERVER_STATUS to daemon_notification in daemon.c.
Both releases answer only for the Exim UID on Linux using SCM_CREDENTIALS.
The control child queries daemon_notifier_sockname, checks reply UID and PID
and times out after 300 ms. An unavailable notifier reports daemon_up=false,
which can also mean a disabled notifier. Counts belong to this daemon.
DIAGNOSTICS includes instance names from routers, transports and auths,
the Exim version, module ABI, TLS backend and protocol version.

Patch 0013 registers queue options on both versions. Selection sets queue_name
only in the disposable worker. For moves queue_action discards the return of
spool_move_message, so acquire the native data lock directly, reject journals,
set queue_name_dest and check the native move result. Address changes use
queue_action with MSG_EDIT_SENDER or MSG_ADD_RECIPIENT. Give-up uses
deliver_message with give_up true. The envelope uses received_time,
recipients_list and tree_search(tree_nonrecipients) under the data lock.

Patch 0015 on both releases scopes observer_delivery_address to synchronous
delivery and address deferral callbacks. It borrows address_item parent,
delivery_time, host_used, transport, errno and TLS fields. No borrowed pointer
survives dispatch. The acceptance hook reports receive_msg's logged msg_size.
smtp_handle_acl_fail reports the final code after smtp_message_code.
retry_update reports next_try after successful dbfn_write. Module status is
read only from already loaded misc-module var_entry string pointers.

Patches 0014 and 0016 on both releases register the WAL and audit options. Patch 0016
sets observer_acl_where while smtp_handle_acl_fail raises its event, and
observer_acl_recipient around the call for a refused RCPT. queue_action raises
msg:frozen, msg:thawed and msg:removed, and deliver_message raises msg:frozen and
msg:thawed for its own changes. msg:discarded covers a blackholed message in
receive_msg, a message that the system filter discards and an address that a router
discards. A blackholed message also raises msg:complete, because it never reaches a
delivery process.
