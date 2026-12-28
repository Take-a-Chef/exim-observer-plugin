#!/usr/bin/env python3
"""Check published sibling revisions in HEAD or in the tips passed to a pre-push hook."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys


def git(path, *args):
    return subprocess.check_output(["git", "-C", path, *args], text=True).strip()


def check(tip, heads):
    for lock in git(".", "ls-tree", "--name-only", tip).splitlines():
        if not lock.endswith(".lock.json"):
            continue
        data = json.loads(git(".", "show", f"{tip}:{lock}"))
        repo = data["repository"].rsplit("/", 1)[-1]
        revision = data["revision"]
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", repo) or not re.fullmatch("[0-9a-f]{40}", revision):
            raise SystemExit(f"invalid pin in {lock}")
        sibling = Path("..") / repo
        if repo not in heads:
            ref = git(sibling, "ls-remote", "--exit-code", "origin", "refs/heads/main")
            heads[repo] = ref.split()[0]
        head = heads[repo]
        if head != revision and subprocess.run(
            ["git", "-C", sibling, "merge-base", "--is-ancestor", revision, head], check=False
        ).returncode:
            raise SystemExit(f"{lock}: cannot verify {revision} on {repo} origin/main; fetch or publish it first")
        print(f"{lock}: verified {revision} on {repo} origin/main")


def main():
    # Hook-local Git variables otherwise redirect sibling queries to the consumer.
    for name in git(".", "rev-parse", "--local-env-vars").splitlines():
        os.environ.pop(name, None)
    if len(sys.argv) == 1:
        tips = {"HEAD"}
    else:
        tips = {line.split()[1] for line in sys.stdin}
    heads = {}
    for tip in sorted(tips):
        if tip.strip("0"):
            check(tip, heads)


if __name__ == "__main__":
    main()
