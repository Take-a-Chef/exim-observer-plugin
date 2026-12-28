# Compiler audit

Local Linux amd64 run of the `make test-compilers` matrix on 2026-12-28, GCC 16.2.1
and Clang 23.1.8. All four full builds and SMTP integrations passed. The standalone C
tests also passed with each compiler and `-Werror`.

| Exim    | Compiler | Plugin warnings | Plugin errors | Patched Exim warnings | Patched Exim errors |
| ------- | -------- | --------------- | ------------- | --------------------- | ------------------- |
| 4.100.2 | GCC      | 0               | 0             | 3                     | 0                   |
| 4.100.3 | GCC      | 0               | 0             | 3                     | 0                   |
| 4.100.2 | Clang    | 0               | 0             | 184                   | 0                   |
| 4.100.3 | Clang    | 0               | 0             | 184                   | 0                   |

Counts are compiler diagnostic lines containing `warning:` or `error:`, not the
compiler's summary lines. Results apply to these compilers and the documented
minimal build configuration; optional TLS/authentication/filter configurations
and other toolchains are not covered by this audit. Hosted CI runs the same matrix with
the compilers of Ubuntu 24.04 and does not count the warnings of Exim.

## Enforcement and evidence

The native module, socket helper and linked protocol C codec compile with the
repository's full warning set and `-Werror`. Exim core uses its upstream warning
settings without blanket `-Werror`. No additional warning category is disabled.
Exim headers remain system includes for the module compilation as documented in
building.md; the core build compiles Exim itself normally.

Each `build/<version>-<compiler>/` directory contains `module.log` with the exact
module command/output and `build.log` with the full Exim build. Patch-only checks
write a separate `patch.log`. `make test-compilers` reproduces the matrix locally
without downloading tools or sources. A plugin warning fails the command; Exim
core warnings remain visible in build.log and are audited separately.

`make check test-sanitize` additionally checks formatting, clang-tidy, cppcheck,
standalone tests, shared protocol vectors, build-order regressions, patch
application, and ASan/UBSan on the standalone component. This is not a sanitizer
claim for the Exim executable.

## Corrections

The earlier broad syntax patch has been removed, along with the
const-iteration and write-result cleanup in patch 0003. Upstream branch syntax,
macros and formatting are preserved. Remaining Exim diagnostics include ignored
write results, assignment conditions and dangling else.
They are not plugin warnings or compilation errors.

Patch 0003 contains two functional fixes for both releases.

- `add_tls_info_for_log()` now returns its buffer even with `DISABLE_TLS`.
  Each build extracts the actual patched function and compiles/runs a
  regression checking both NULL and a populated buffer with the selected compiler.
  The original function fails this test's strict compilation.
- `readconf_handle_option()` now negates the complete repeatability mask. Real
  Exim integration rejects duplicate singleton options and accepts repeatable
  conditions and headers.

For 4.100.3 only, `0004-store-range-diagnostic.patch` corrects the format of
the integer line number in `store_verify_range()`. With the diagnostic routed
to `fprintf` for static checking, both GCC and Clang reject the original
helper under `-Werror=format` and accept the patched version. The test checks
argument types without triggering a fatal allocator error.

All changes are stored as versioned patches. Complete source manifests are checked
before and after builds; the reference trees have not been modified. See
[ADR 0004](adr/0004-compiler-diagnostics.md) for patch scope and maintenance costs.

The previous GNU make jobserver reset notices were eliminated by passing empty
MFLAGS on the Exim make invocation. Parallelism inherits MAKEFLAGS once; compiler
diagnostics are unaffected.
