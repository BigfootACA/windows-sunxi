#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate DCO Signed-off-by trailers and 80-char line wrapping for a commit range."""
import os
import re
import subprocess
import sys


def main() -> int:
    base = os.environ["BASE_SHA"]
    head = os.environ["HEAD_SHA"]
    raw = subprocess.check_output(
        ["git", "log", "--no-merges", "--format=COMMIT_SEP%H%x1f%B", f"{base}..{head}"],
        text=True,
    )
    entries = [e for e in raw.split("COMMIT_SEP") if e.strip()]
    if not entries:
        print("No non-merge commits to validate.")
        return 0

    sob_re = re.compile(r"^Signed-off-by:\s+.+\s+<[^@\s]+@[^@\s]+>$", re.MULTILINE)
    trailer_re = re.compile(
        r"^(Signed-off-by|Co-Authored-By|Reviewed-by|Acked-by|Tested-by|Reported-by|Fixes|Link|Closes):",
        re.IGNORECASE,
    )
    url_re = re.compile(r"https?://\S+")

    errors = []
    for entry in entries:
        sha, msg = entry.split("\x1f", 1)
        short = sha[:8]
        lines = msg.rstrip("\n").splitlines()
        if not sob_re.search(msg):
            errors.append(f"{short}: missing valid 'Signed-off-by: Name <email>' trailer")
        for idx, line in enumerate(lines, 1):
            if len(line) > 80 and not trailer_re.match(line) and not url_re.search(line):
                errors.append(f"{short} line {idx} exceeds 80 chars ({len(line)}): {line}")

    if errors:
        for err in errors:
            print(f"::error::{err}")
        return 1

    print(f"Validated {len(entries)} commit(s): DCO Signed-off-by and 80-char wrap OK.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
