"""Check the tracked Observer scripts and the Markdown conventions used by the projects."""

import json
from pathlib import Path
import re
import subprocess


def check_markdown(path):
    fence = None
    lines = []
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if line.startswith("```"):
            if fence is None:
                fence = line[3:].strip()
            elif line.strip() == "```":
                if fence == "sh":
                    subprocess.run(["sh", "-n"], input="\n".join(lines) + "\n", text=True, check=True)
                lines.clear()
                fence = None
            continue
        if fence is not None:
            lines.append(line)
            continue
        for link in re.findall(r"\]\(([^\s)]+)\)", line):
            if re.match(r"[a-zA-Z]+:", link):
                continue
            name, _, anchor = link.partition("#")
            target = path.parent / name if name else path
            if target.is_file() and (not anchor or anchor in headings(target)):
                continue
            raise ValueError(f"{path}:{number}: missing link target {link}")
    if fence is not None:
        raise ValueError(f"{path}: unclosed code fence")


def headings(path):
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("#"):
            yield re.sub(r"[^\w -]", "", line.lstrip("# ").lower()).replace(" ", "-")


if __name__ == "__main__":
    files = subprocess.check_output(["git", "ls-files", "-z", "--", "*.md", "*.py", "*.sh", "*.json"])
    for filename in files.decode().split("\0"):
        if not filename:
            continue
        path = Path(filename)
        if path.suffix == ".py":
            compile(path.read_bytes(), filename, "exec")
        elif path.suffix == ".sh":
            subprocess.run(["sh", "-n", filename], check=True)
        elif path.suffix == ".json":
            json.loads(path.read_bytes())
        else:
            check_markdown(path)
