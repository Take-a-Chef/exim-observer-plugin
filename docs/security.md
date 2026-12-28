# Security boundaries

Treat SMTP headers, Exim metadata and local socket bytes as untrusted. The module
uses the shared bounded protocol decoder, does not expose pointers or Exim layouts,
and does not allocate according to peer lengths. The handshake receive buffer is
bounded by the shared maximum. Queue access requires the separate
[control service](adr/0008-control.md) and explicit configuration.

Nonblocking event failure must leave SMTP acceptance and delivery unchanged. Native
callbacks return OK or void. The only normal log line reports an audit event that
could not be submitted, without its data and at most once per second and process.
Debug event names are native constants; message content is not logged by Observer.

The event worker and agent must run as the Exim UID. Local worker connections
and the agent socket are checked with SO_PEERCRED before sending event data.
Use a trusted private directory. The fallback zero-capability handshake
transmits no application data.

Do not install these test binaries setuid or run integration against a real spool.
Test configurations deliberately accept all recipients in their private stdio SMTP
session. The minimal build disables TLS and optional modules; it is not an MTA
installation recipe. Reference sources and protocol revision are checksum/revision
checked. All modules must be rebuilt for the private OBS3 ABI; magic checks are
not bypassed.
