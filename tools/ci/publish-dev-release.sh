#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Archive staged driver artifacts as .7z, move the rolling dev tag, and publish.
set -euo pipefail

staging="${1:-staging}"
prefix="windows-sunxi-arm64-drivers"
notes_file="release-notes.md"

if [[ -z "$(ls -A "$staging" 2>/dev/null)" ]]; then
    echo "::error::No built driver artifacts found in $staging"
    exit 1
fi

if ! command -v 7z >/dev/null 2>&1; then
    sudo apt-get update
    sudo apt-get install -y --no-install-recommends p7zip-full
fi

date_prefix="$(date -u +%y.%m.%d)"
if [[ -n "${RELEASE_VERSION:-}" ]]; then
    ver="$RELEASE_VERSION"
else
    max_seq=0
    while IFS= read -r name; do
        if [[ "$name" =~ -${date_prefix//./\\.}\.([0-9]{2})\.7z$ ]]; then
            seq=$((10#${BASH_REMATCH[1]}))
            if (( seq > max_seq )); then
                max_seq=$seq
            fi
        fi
    done < <(gh release view dev --json assets -q '.assets[].name' 2>/dev/null || true)
    ver="${date_prefix}.$(printf '%02d' $((max_seq + 1)))"
fi

archive_name="${prefix}-${ver}.7z"
sha_name="${archive_name}.sha256"

rm -f "$archive_name" "$sha_name"
( cd "$staging" && 7z a -t7z -mx=9 "../$archive_name" . )
sha256sum "$archive_name" > "$sha_name"
archive_size="$(du -h "$archive_name" | awk '{print $1}')"
ls -lh "$archive_name" "$sha_name"

python3 tools/ci/generate-release-notes.py \
    --staging "$staging" \
    --sha "$GITHUB_SHA" \
    --version "$ver" \
    --timestamp "$(date -u +%FT%TZ)" \
    --archive-name "$archive_name" \
    --archive-size "$archive_size" \
    --server-url "${GITHUB_SERVER_URL:-https://github.com}" \
    --repo "${GITHUB_REPOSITORY:-BigfootACA/windows-sunxi}" \
    --output "$notes_file"

git config user.name "github-actions[bot]"
git config user.email "github-actions[bot]@users.noreply.github.com"
git tag -f dev "$GITHUB_SHA"
git push -f origin dev

gh release delete dev --yes --cleanup-tag=false || true
gh release create dev "$archive_name" "$sha_name" \
    --prerelease \
    --title "dev - ${ver} (${GITHUB_SHA::7})" \
    --notes-file "$notes_file"
