# Architecture

Exim's dynamic misc-module loader owns the module descriptor and native options.
A generic void callback observes event_raise synchronously. Borrowed Exim pointers
are never retained or serialized as native structures. The event socket helper is
independent of Exim headers and tested against the real protocol C codec.

The helper uses SOCK_SEQPACKET with NONBLOCK/CLOEXEC and MSG_NOSIGNAL. Socket
descriptors are relocated above 2 with F_DUPFD_CLOEXEC when standard streams are
closed, so Exim stdio redirection cannot overwrite an observer socket. A callback
performs at most one connect, one HELLO send and one ACK receive; it never waits or
loops for a peer. Failures close the connection and update process-local counters.
errno is preserved. PID changes close inherited descriptors and reset connection
state. SMTP reset closes the connection. No thread, filesystem sync, DNS, HTTP,
SQL or remote network activity is introduced by the observer event path.

The optional event worker owns agent negotiation and durable sequence
allocation. [ADR 0005](adr/0005-event-worker.md) supersedes the initial
handshake-only design. The worker is an isolated foreground mode of the patched
Exim executable. It is never invoked by a module callback.
