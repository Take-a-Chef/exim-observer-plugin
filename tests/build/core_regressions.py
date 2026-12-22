#!/usr/bin/env python3
"""Check the patched Exim helpers in isolation with the selected compiler."""

import argparse
import re
import subprocess
import tempfile
from pathlib import Path


def check_store_diagnostic(source, cc):
    text = (source / "src/store.c").read_text()
    function = re.search(r"void\nstore_verify_range\(.*?\n\}", text, re.DOTALL)
    if function is None:
        raise SystemExit("store_verify_range not found in the inspected Exim source")
    # This diagnostic uses only standard printf conversions. Exim's custom
    # formatter normally prevents the compiler from checking argument types.
    program = (
        "#include <stdio.h>\n"
        "typedef struct storeblock storeblock;\n"
        "void pool_for_pointer(const void *, const storeblock **, const char *, int);\n"
        "#define log_write_die(flags, ...) fprintf(stderr, __VA_ARGS__)\n"
        + function[0]
        + "\n"
    )
    subprocess.run(
        [cc, "-std=gnu11", "-Werror=format", "-fsyntax-only", "-x", "c", "-"],
        input=program,
        text=True,
        check=True,
    )
    print("Exim store range diagnostic uses matching argument types")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("--cc", choices=["gcc", "clang"], required=True)
    args = parser.parse_args()
    if 'EXIM_RELEASE_VERSION "4.100.3"' in (args.source / "src/version.h").read_text():
        check_store_diagnostic(args.source, args.cc)
    text = (args.source / "src/smtp_in.c").read_text()
    function = re.search(
        r"gstring \*\nadd_tls_info_for_log\(gstring \* g\)\n\{.*?\n\}", text, re.DOTALL
    )
    if function is None:
        raise SystemExit("TLS-log helper not found in the inspected Exim source")
    with tempfile.TemporaryDirectory(prefix="tls-log-test-", dir=args.source) as tmp:
        source = Path(tmp) / "test.c"
        binary = Path(tmp) / "test"
        source.write_text(
            "#include <stddef.h>\n"
            "#define DISABLE_TLS\n"
            "typedef struct { int marker; } gstring;\n"
            + function[0]
            + "\nint main(void) {\n"
            "  gstring value = {42};\n"
            "  return add_tls_info_for_log(&value) != &value ||\n"
            "         add_tls_info_for_log(NULL) != NULL || value.marker != 42;\n"
            "}\n"
        )
        subprocess.run(
            [
                args.cc,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                str(source),
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True, timeout=10)
    print("Exim no-TLS log helper preserves NULL and an existing log buffer")


if __name__ == "__main__":
    main()
