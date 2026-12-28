# Compatibility contract

Within a stable major, numeric IDs and field meanings never change or get reused.
Removed identifiers remain reserved. Required behavior changes trigger major
version consideration. Add optional data through new optional tags and negotiate
new capabilities. A new required field or enum value is not automatically compatible.

Unknown optional fields must survive decode/re-encode without changing bytes.
Unknown critical fields, flags, message types, and enum values fail explicitly.
Reusing an already known field on a new message is capability/version gated if
older schemas would forbid that combination. Do not assume all schema extensions
are ignorable merely because their tag has the high bit clear.

The compatibility contract is `testdata/`: C and Go tests encode semantic fixture objects
to canonical binary and decode binary to expected objects. A Python-generated
test-only initializer adapter supplies the C expectations independently of the codec.
Byte changes or semantic drift fail the golden tests.

Other implementations can consume these language-neutral fixtures from separate
repositories. Cross-language integration testing belongs with those consumers;
this repository tests C and Go conformance, version negotiation, and capability intersection.

`testdata/compatibility/negotiation.json` covers overlap, disjoint majors, disjoint
minors, reversed ranges, ranges crossing majors, and empty capability intersection.
The newer-minor optional-extension vector tests preserving unknown data. The
incompatible HELLO is valid syntax; negotiation must return UNSUPPORTED_VERSION.

Protocol changes must update registries, prose, both codecs, golden and
malformed fixtures, compatibility tests, and changelog together. Stable versioned
vectors are append-only. CI checks generated content without mutating the tree.

Native events require explicit negotiation of bit 15. Local submissions stay off agent links. Legacy MESSAGE_ACCEPTED bytes are unchanged.

The Go helpers RequiredCapabilities and CheckResponse use the existing 0.1
registries. They add no wire fields. CheckResponse verifies the operation,
request and operation IDs, page ordering, cursors and inspection response size.
It returns a correlated ERROR as a Code. Apply negotiation and peer checks
separately. The draft list fixture now starts before the first returned ID.

See [operational extensions](adr/0008-operations.md) for additional negotiated 0.1 commands, event attributes and durable acknowledgements.
