#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Download and verify the pinned llvm-mingw toolchain archive.
# Usage: fetch-llvm-mingw.sh <dest-dir>
set -euo pipefail

dest="${1:?Usage: fetch-llvm-mingw.sh <dest-dir>}"
ver="${LLVM_MINGW_VER:?LLVM_MINGW_VER not set}"
name="${LLVM_MINGW_NAME:?LLVM_MINGW_NAME not set}"
sha="${LLVM_MINGW_SHA256:?LLVM_MINGW_SHA256 not set}"

mkdir -p "$dest"
archive="/tmp/${name}.tar.xz"
trap 'rm -f "$archive"' EXIT

url="https://github.com/mstorsjo/llvm-mingw/releases/download/${ver}/${name}.tar.xz"
curl --fail --location --retry 3 -o "$archive" "$url"
echo "${sha}  ${archive}" | sha256sum -c -
tar -xf "$archive" -C "$dest" --strip-components=1
