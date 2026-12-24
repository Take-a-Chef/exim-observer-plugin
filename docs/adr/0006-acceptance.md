# Report responsibility for a normally spooled message

Patch 0007 calls misc_mod_event only in the successful fclose branch of
receive_msg in src/receive.c. Both releases use the same TIDYUP block at
line 4619. A nonempty message_id, normal spool, no host test and no blackhole
are required. The enclosing NOT_TRIED guard excludes cutthrough. DATA
rejections, failed writes and revoked acceptance leave no eligible ID.
An ACL fake rejection can still leave Exim responsible for delivery.

The worker requires an Exim ID and allocates one MESSAGE_ACCEPTED identity
per accepted submission. By default it negotiates events before allocation.
With the [WAL](../protocol.md#optional-write-ahead-log) it can persist the
event offline and replay the same identity until acknowledged. Submission
to the worker remains best effort. [Private audit](../events.md#optional-private-audit)
can include envelope addresses when explicitly enabled.
