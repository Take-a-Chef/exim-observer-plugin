# Changelog

Repository releases use Semantic Versioning; wire compatibility is tracked separately.

## [Unreleased]

### Added

- Name the frame limits and expose the text check in the public C header. Wire bytes
  are unchanged.

- Add opt-in QUEUE_PENDING snapshots for private queue auditing.

- Negotiate queue statistics, diagnostics, envelope operations, event attributes and durable receipt.

- Add Go capability and response checks for the 0.1 agent. Correct the draft list cursor to precede the returned page.

- Define CONTROL_V1 queue, inspection and mutation schemas with shared C and Go vectors.

- Gate native events on bit 15 and specify local producer submissions. Existing event bytes are unchanged.

- Pinned Go analysis tools and CI checks adapted from fsledger: golangci-lint,
  NilAway, govulncheck and Go formatters; security/correctness rules include tests.

- Standard-library Go codec, generated registries, shared golden/negative vectors,
  negotiation tests and native fuzzing; wire draft remains unchanged.

- Experimental wire draft 0.1 with explicit framing, negotiation, one event and one control operation.
- Portable C11 codec with bounded validation.
- Shared golden, malformed, compatibility, round-trip, and fuzz tests.
- Authoritative registries, generated constants, developer tooling, and GitHub Actions.

### Changed

- Move the protocol into the plugin repository and license it under GPL-2.0-or-later.
  Wire bytes and the C API are unchanged.

- Generate named field kinds for both codecs instead of repeating numeric values.

- Update the pinned Go analysis tools. golangci-lint v2.13.2 cannot read the
  export data of current Go 1.27 toolchains.

- Move the Go module, repository links and analysis configuration to Take-a-Chef;
  wire bytes and codec APIs are unchanged.

- Require Go 1.27.0 and test the 1.27.x series; add explicit modernization and
  read-only `go fix -diff` checks without changing the wire protocol.

- Scoped the implementation, tooling, and CI exclusively to C. Observer code belongs in a separate project.

### Deprecated

- None.

### Removed

- The Go codec and its analysis tools. The collector keeps its own codec and checks it
  against these registries and vectors.

- Initial Go package, module, tests, fuzz target, code generation, and development/CI dependencies.

### Fixed

- Reject duplicate or unknown JSON fields and incorrect negotiation array lengths in the Go vector tests.

- Reject reserved message numbers under other names and non-integer field references during registry generation.

- Require EVENT_DETAILS for a present empty details field in Go before and after encoding. Wire bytes are unchanged.

- Define INVALID_REQUEST as the permanent rejection of a durable event.

- Document tags 16–28, commands 12–19 and capability bits 27–28 in the normative pages.

- Reject successful Go inspection replies when the request exceeds 32768 bytes, even for short replies.

### Security

- Parser size bounds and validation are security-boundary requirements.

**Protocol-breaking changes:** this initial experimental draft establishes new bytes;
no stable compatibility promise exists. Future breaking changes must be listed here explicitly.
