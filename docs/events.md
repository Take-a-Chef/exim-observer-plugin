# Native events

The generic patch calls misc_mod_event before event_raise's action guard. The
callback is synchronous, cannot return a mail-processing decision and preserves
errno. Exim's original event_action expansion and return value remain unchanged.
Callbacks must not retain strings, change global mail state or recurse.

Real two-recipient appendfile delivery tests verify one proc:deliver callback,
two msg:delivery callbacks and one msg:complete callback, with and without
event_action, on Exim 4.100.2 and 4.100.3 with both compilers.
Debug output contains event names only, under `-d+load`. The worker forwards names as
NATIVE_EVENT. The table describes the separate typed schemas.

| Native event                          | Intended future Observer mapping     | Current wire support |
| ------------------------------------- | ------------------------------------ | -------------------- |
| msg:delivery                          | DELIVERY_SUCCESS, per recipient      | Not implemented      |
| msg:defer / msg:rcpt:defer            | DELIVERY_DEFER, preserve scope       | Not implemented      |
| msg:host:defer / msg:rcpt:host:defer  | Host attempt diagnostics             | Contract pending     |
| msg:fail:delivery / msg:fail:internal | DELIVERY_FAIL, distinguish origin    | Not implemented      |
| msg:complete                          | MESSAGE_COMPLETE                     | Not implemented      |
| proc:deliver                          | Process start, not proof of delivery | Contract pending     |
| auth/dns/tcp/smtp/tls events          | Preserve native category and scope   | Contract pending     |

Patch 0008 observes SMTP transport deferrals, DNS lookup failures and
internal failures when a missing action would skip dispatch. ACL failures in
`smtp_handle_acl_fail` emit `smtp:reject` or `smtp:defer`. The address result path
emits `msg:address:defer` independently of transport attempts. A single failure
can generate observations at more than one scope.

OpenSSL observes the existing verification callback. GnuTLS observes the
presented chain during peer status processing if there is no event action.
Neither backend enables verification or changes its decision. `tls:cert` means
a certificate was observed and says nothing about trust. Paths without peer
certificate processing need not emit this event.

Run `make test-tls EXIM_VERSION=4.100.3` (or 4.100.2) with the OpenSSL CLI,
pkg-config and both development libraries to exercise mutual TLS on loopback.
The default suite also covers DATA denial, temporary failure, numeric A lookup
failure, local delivery deferral and removal of the outstanding recipient.

[MESSAGE_ACCEPTED](adr/0006-acceptance.md) follows successful spool close
on both releases. It is separate from the per-recipient delivery callbacks.

## Negotiated attributes

With EVENT_DETAILS, use the original one-based recipient position where
known (zero means unresolved). Delivery events include transport, message
bytes, address attempt duration in microseconds, network family (zero for
local or unknown), errno, available 4xx codes and TLS details. These bytes
measure message volume per delivery, not protocol overhead. ACL failures
carry the reply code. A msg:retry reports next_try for a retry record.
Several routing or host records may apply to one message. It is not a
guaranteed time of delivery.

Acceptance includes logged size, recipient count, authentication presence,
TLS and the available SPF, DKIM and DMARC status variables. The observer
does not run checks. Unloaded modules and missing results give unknown.
No credential, user name, recipient address or free-form SMTP text is added.

## Optional private audit

Set observer_audit and observer_wal together only after deploying an agent
with private event storage and an audit output (JSONL or direct Loki audit export).
Enable observer_audit_envelope for full envelope
addresses, observer_audit_delivery for recipient outcomes, observer_audit_smtp
for SMTP status and rejection metadata, and observer_audit_queue for completed,
discarded, frozen, thawed and removed messages. The first accepted recipient
shares the acceptance event. Each further recipient uses msg:recipient with a
one-based index. An address that is not UTF-8 is left out and marks the record
with `incomplete=1`. These attributes and the private spool contain personal
data. No message content is required.

Only submit.sock accepts privileged delivery processes in addition to the
service UID. The agent and control sockets retain their same-UID checks.
Monitor worker drops, pending acknowledgements and "Observer audit submission
failed" in the local log. An unavailable submission socket cannot block SMTP.

The producer tags causes inferred from error text with `hint_`. Treat
these as tentative. Native errno values and SMTP status codes supply
separate evidence. Free-form server responses stay out of the audit.

OpenSSL and GnuTLS builds can attach a SHA-256 digest of the Message-ID
to accepted events when WAL, audit and envelope capture are enabled.
The digest allows a private lookup across producer logs without changing
the message or enabling observer_tracking. It is linkable private data.
A match can be ambiguous. A missing or rewritten ID can prevent a match.
The observer does not add a digest to the mail itself.

## Optional DSN and ARF collection

Upgrade the agent first. Its private audit endpoint must negotiate
AUDIT_REPORTS before the worker can drain report records from the WAL.
An older agent can stall replay at the first report. Keep both versions
compatible until all pending records have drained.

The worker accepts reports only when observer_enabled, observer_wal,
observer_audit, observer_audit_envelope and observer_audit_reports are
enabled. The last option defaults to false. Restart the events worker
after changing it. The same submit.sock credential rules apply to reports and native events.

Use a separate unseen router before the normal delivery router, scoped to
dedicated local mailboxes with a trusted ingress policy. The following
example needs the pipe transport. Substitute the agent command, domain, local parts,
worker account and socket path used by the installation. Keep ordinary delivery
configured for these addresses.

```exim
# routers
observer_reports:
  driver = accept
  domains = reports.example.org
  local_parts = bounces : feedback
  condition = ${if <{$message_size}{2097153}{yes}{no}}
  unseen
  transport = observer_report_pipe

# transports
observer_report_pipe:
  driver = pipe
  command = /usr/bin/observer-agent report -socket /var/lib/exim-observer/submit.sock -id $message_exim_id
  user = mail
  group = mail
  message_prefix =
  message_suffix =
  timeout = 15s
  ignore_status
  log_output
```

The pipe invokes the agent binary once per routed copy. The process reads
the report from stdin and waits for a local WAL acknowledgement per
recipient. No extra daemon or external callback is needed. The example
ignores nonzero exit status so an unsupported report or missing worker
does not generate a new bounce. Monitor pipe diagnostics and WAL health.
A failed submission can leave a partial recipient set. Reprocessing an
entire report can duplicate earlier observations. A report is an external
claim and must never drive delivery decisions or automatic suppression.
