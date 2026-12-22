#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run kernel host C/Python unit tests and syntax-check repository scripts.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"

count=0
while IFS= read -r t; do
    echo "::group::$t"
    python3 "$t"
    echo "::endgroup::"
    count=$((count + 1))
done < <(find tests -name 'test-*.py' | sort)

echo "Passed $count driver host test suites."
test "$count" -gt 0

for f in tools/*.sh tools/ci/*.sh; do
    bash -n "$f"
done

mapfile -t py_files < <(find tools tests -name '*.py' | sort)
python3 -m py_compile "${py_files[@]}"
echo "Shell and Python syntax checks passed."
