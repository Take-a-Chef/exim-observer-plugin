# Contributing

Read docs/exim-internals.md before touching Exim integration. Reference source trees
are immutable: update only patches and apply them to disposable copies. Keep
upstream context/style and split unrelated changes into separate patches/commits.
Limit core changes to necessary integration hooks and demonstrated correctness
fixes. Do not change upstream braces, macros or formatting just to remove compiler
warnings. Enforce strict warnings on plugin code and report Exim diagnostics
separately; preserve Exim's original syntax wherever no functional change is needed.

Install the tools in docs/building.md. Run `make format`, `make check`, `make
check-all` and `make test-sanitize`. Shared protocol vectors are mandatory. Never
use a host spool or system Exim for tests. C code is C11 with explicit ownership,
bounded buffers and strong warnings; no Go runtime or agent/server functionality.

Document every new internal dependency for each exact release. A passing module
compile is insufficient: build full Exim, load the module, exercise real SMTP and
verify that agent failure cannot change mail processing. New control operations
need privilege, race/locking, malformed-input and isolated spool tests.

Record ABI, acceptance, security or privilege decisions in docs/adr. Do not claim
coverage or production support for untested behavior.

In a Git checkout, `make lint` and `make check` use `protocol/tools/check-content.py`
to validate tracked Python scripts, JSON, local Markdown links and heading anchors,
and fenced shell syntax. This uses Python 3 and the POSIX shell without executing
the examples.

## Protocol changes

The wire contract lives in `protocol/`. Keep Exim behavior, queue execution,
transport loops, persistence, metrics and UI out of that directory. Never assign
private conflicting fields.

Before editing bytes, document the problem, compatible migration, allocation bounds,
unknown-data behavior, and numeric allocation. Add an ADR in `protocol/docs/adr` when
changing foundations. Update specification, documentation and codec together. Add a
semantic golden pair, negative cases, round trips, and compatibility evidence.
Generate constants with `make -C protocol generate`; never hand-edit generated files.
Keep stable vectors immutable.

The explicit initial draft recipe is `python3 protocol/tools/create-vectors.py`;
review the binary diff and semantic companions before accepting changes. Shared
tests must verify both encode and decode against expectations independent of the
codec. Changes to a supported message are incomplete without corresponding corpus
updates. The collector has its own codec in another repository, so announce changes
of the registries or the vectors there. Highlight wire breaks in
`protocol/CHANGELOG.md`, separately from helper API changes.

A new dependency needs a safety or maintenance justification and reproducibility
review. Formatter and linter exceptions need a reason alongside their use.
