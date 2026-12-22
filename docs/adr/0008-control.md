# Private control service

Running a queue scan or acquiring a data lock in an SMTP callback can block
mail processing. Patch 0010 adds a separate foreground mode. As with the event
worker, the account must already be an Exim administrator with real and
effective Exim UID and GID, never root. The module grants no credentials.
Only a peer running as that same UID in a trusted local environment may connect.
There is no isolation between processes sharing that UID.

Each connection gets a fresh worker process and a single negotiated command.
The parent serializes and reaps children. Two-second read deadlines limit idle
clients. File operations run with native Exim permissions. Use a supervisor for
service availability. Large queues can delay subsequent control requests.

A count uses queue_count. Listing scans input and split directories in bounded
space because queue_list writes human-readable output and allocates an entire
queue. Inspection locks the data file with spool_open_datafile, uses the native
header parser and releases state and locks on child exit. Trust the Exim spool
and its parent directories as required by Exim itself. The header parser
reopens a pathname, so an attacker with concurrent spool write access is
outside this boundary. Do not expose the socket over a network.
