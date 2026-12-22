#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Fetch PowerVR Rogue BXM-4-64 MC1 firmware (BVNC 36.56.104.183) from
# Imagination's upstream linux-firmware repository and verify its SHA-256.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
out_dir="${1:-$root/drivers/sunxi_gpu/firmware}"
fw_name="rogue_36.56.104.183_v1.fw"
expected_sha="1db1c399c17401d1f79d46c880db81c724d748c784d4639433b076aba2f9c0d2"
dest="$out_dir/$fw_name"

mkdir -p "$out_dir"

if [[ -f "$dest" ]]; then
    actual=$(sha256sum "$dest" | awk '{print $1}')
    if [[ "$actual" == "$expected_sha" ]]; then
        echo "PowerVR firmware OK (cached): $dest"
        exit 0
    fi
    echo "Existing $fw_name has SHA256 $actual (expected $expected_sha); re-downloading." >&2
fi

urls=()
if [[ -n "${POWERVR_FW_URL:-}" ]]; then
    urls+=("$POWERVR_FW_URL")
fi
urls+=(
    "https://gitlab.freedesktop.org/api/v4/projects/imagination%2Flinux-firmware/repository/files/powervr%2F$fw_name/raw?ref=8a58f81883f7be458daa34e418cc4079f995b279"
    "https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/8a58f81883f7be458daa34e418cc4079f995b279/powervr/$fw_name"
    "https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/powervr/powervr/$fw_name"
)

tmp="$dest.tmp.$$"
git_tmp=""
trap 'rm -f "$tmp"; [[ -n "$git_tmp" ]] && rm -rf "$git_tmp"' EXIT

for u in "${urls[@]}"; do
    echo "Fetching $fw_name from $u ..."
    if curl -fsSL --max-time 30 "$u" -o "$tmp"; then
        actual=$(sha256sum "$tmp" | awk '{print $1}')
        if [[ "$actual" == "$expected_sha" ]]; then
            mv -f "$tmp" "$dest"
            echo "PowerVR firmware verified: $dest (SHA256 $actual)"
            exit 0
        fi
        echo "SHA256 mismatch from $u: got $actual, expected $expected_sha" >&2
        rm -f "$tmp"
    fi
done

if command -v git >/dev/null 2>&1; then
    git_tmp=$(mktemp -d)
    echo "Fetching $fw_name via git sparse-checkout from imagination/linux-firmware ..."
    if git clone --quiet --depth=1 --filter=blob:none --no-checkout --sparse -b powervr \
        https://gitlab.freedesktop.org/imagination/linux-firmware.git "$git_tmp" \
        && git -C "$git_tmp" sparse-checkout set --no-cone "/powervr/$fw_name" \
        && git -C "$git_tmp" checkout --quiet \
        && [[ -f "$git_tmp/powervr/$fw_name" ]]; then
        actual=$(sha256sum "$git_tmp/powervr/$fw_name" | awk '{print $1}')
        if [[ "$actual" == "$expected_sha" ]]; then
            cp -f "$git_tmp/powervr/$fw_name" "$dest"
            echo "PowerVR firmware verified via git: $dest (SHA256 $actual)"
            exit 0
        fi
        echo "SHA256 mismatch from git sparse-checkout: got $actual, expected $expected_sha" >&2
    fi
fi

echo "Unable to fetch $fw_name. Provide it manually at $dest or set POWERVR_FW_URL." >&2
exit 1
