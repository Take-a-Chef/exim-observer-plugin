#!/usr/bin/env python3
"""Pin the current checkout to the commits of its reviewed siblings.

Run it from the plugin or agent checkout after committing the sibling. It updates
every *.lock.json, tracked links to the old revision and go.mod. It never commits.
"""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys


def git(path, *args, env=None):
    return subprocess.run(
        ["git", "-C", str(path), *args], check=True, capture_output=True, text=True, env=env
    ).stdout.strip()


def pseudo_version(sibling, revision):
    stamp = git(
        sibling, "show", "-s", "--format=%cd", "--date=format-local:%Y%m%d%H%M%S", revision,
        env={**os.environ, "TZ": "UTC"},
    )
    return f"v0.0.0-{stamp}-{revision[:12]}"


def reviewed(lock):
    """Return the sibling checkout with its pinned and current revisions."""
    data = json.loads(lock.read_text(encoding="utf-8"))
    sibling = lock.parent.parent / data["repository"].rsplit("/", 1)[-1]
    # Editor settings never reach a build or a consumer.
    if git(sibling, "status", "--porcelain", "--untracked-files=no", "--", ":!.idea"):
        raise SystemExit(f"{sibling.name}: commit or remove its changes first")
    head = git(sibling, "rev-parse", "HEAD")
    known = subprocess.run(
        ["git", "-C", str(sibling), "merge-base", "--is-ancestor", data["revision"], head],
        capture_output=True, check=False,
    )
    if known.returncode:
        raise SystemExit(f"{sibling.name}: HEAD does not contain pinned revision {data['revision']}")
    return data["repository"], sibling, data["revision"], head


def outdated(root):
    """Yield each stale file with its corrected text. Changelogs keep past revisions."""
    texts = {}
    for lock in sorted(root.glob("*.lock.json")):
        repository, sibling, old, head = reviewed(lock)
        if old != head:
            print(git(sibling, "log", "--oneline", f"{old}..{head}"))
            names = git(root, "grep", "-lF", old, "--", ":!CHANGELOG.md").splitlines()
            for path in (root / name for name in names):
                text = texts.get(path) or path.read_text(encoding="utf-8")
                texts[path] = text.replace(old, head)
        module = root / "go.mod"
        if module.is_file():
            before = texts.get(module) or module.read_text(encoding="utf-8")
            name = re.escape(repository.removeprefix("https://"))
            after = re.sub(rf"({name}) v\S+", rf"\g<1> {pseudo_version(sibling, head)}", before)
            if after != before:
                texts[module] = after
    return texts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="report stale pins without writing")
    args = parser.parse_args()
    root = Path.cwd()
    if not any(root.glob("*.lock.json")):
        raise SystemExit("run this from a checkout with *.lock.json files")
    texts = outdated(root)
    for path, text in texts.items():
        if not args.check:
            path.write_text(text, encoding="utf-8")
        print("stale:" if args.check else "updated:", path.relative_to(root))
    return 1 if args.check and texts else 0


if __name__ == "__main__":
    sys.exit(main())
