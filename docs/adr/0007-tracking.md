# Optional message tracking

The observation callback cannot modify mail. The private OBS3 descriptor
(0x4f425333) adds a separate pre-spool hook in receive_msg after policy and
local_scan, before spool_write_header. Rebuild all misc modules. Adding a header
during acceptance notification would be too late for other delivery processes.

With observation and tracking enabled, header_remove marks every inbound
X-Observer-Tracking header old. header_add appends a fresh value from 16 random
bytes as 32 lowercase hexadecimal characters. Never trust a submitted identifier.
If nonblocking randomness fails the message continues without a token. The
process clears the token at message initialization and SMTP reset.

The header is visible to recipients and can affect signatures that cover it.
Enable only after reviewing disclosure and signing policy. This is message
correlation only. It adds no remote content or recipient instrumentation.
