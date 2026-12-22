#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Apply (or reverse with -R/--reverse) patches/<submodule-id>/*.patch to initialized submodules.
set -euo pipefail

reverse=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        -R|--reverse) reverse=1 ;;
        -h|--help)
            echo "Usage: $(basename "$0") [-R|--reverse]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 2
            ;;
    esac
    shift
done

command -v git >/dev/null 2>&1 || { echo "git not found" >&2; exit 1; }

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

[[ -f .gitmodules ]] || exit 0

while read -r _ submodule; do
    [[ -n "$submodule" && -e "$submodule/.git" ]] || continue
    submod_id="${submodule//\//-}"
    patch_dir="$root/patches/$submod_id"
    [[ -d "$patch_dir" ]] || continue

    mapfile -t patches < <(find "$patch_dir" -maxdepth 1 -type f -name '*.patch' | sort)
    [[ ${#patches[@]} -gt 0 ]] || continue

    if [[ "$reverse" -eq 1 ]]; then
        for ((i = ${#patches[@]} - 1; i >= 0; i--)); do
            patch="${patches[$i]}"
            rel_patch="${patch#"$root/"}"
            if git -C "$submodule" apply --check "$patch" >/dev/null 2>&1; then
                continue
            fi
            if git -C "$submodule" apply --reverse --check "$patch" >/dev/null 2>&1; then
                echo "Revert $rel_patch from $submodule"
                git -C "$submodule" apply --reverse "$patch"
            else
                echo "Failed to revert $rel_patch from $submodule" >&2
                exit 1
            fi
        done
    else
        for patch in "${patches[@]}"; do
            rel_patch="${patch#"$root/"}"
            if git -C "$submodule" apply --reverse --check "$patch" >/dev/null 2>&1; then
                continue
            fi
            echo "Apply $rel_patch to $submodule"
            git -C "$submodule" apply "$patch"
        done
    fi
done < <(git config --file .gitmodules --get-regexp '^submodule\..*\.path$')
