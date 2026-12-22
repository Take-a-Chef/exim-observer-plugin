# Report responsibility for a normally spooled message

Patch 0007 calls misc_mod_event only in the successful fclose branch of
receive_msg in src/receive.c. Both releases use the same TIDYUP block at
line 4619. A nonempty message_id, normal spool, no host test and no blackhole
are required. The enclosing NOT_TRIED guard excludes cutthrough. DATA
rejections, failed writes and revoked acceptance leave no eligible ID.
An ACL fake rejection can still leave Exim responsible for delivery.

The worker must have negotiated events and received an Exim ID before
allocating an identity. It sends exactly one MESSAGE_ACCEPTED per accepted
submission, without free-form sender data. Submission and forwarding are
best effort. As with other events, restart or backpressure can cause gaps.
