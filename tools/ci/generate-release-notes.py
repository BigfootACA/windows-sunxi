#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate Markdown release notes and driver version table from staged INFs."""
import argparse
import datetime
import os
import pathlib
import re
import sys

STATUS_DOC_ALIASES = {
    "aic8800_bt_idle": "aicsemi_aic8800",
    "aic8800_usb_boot": "aicsemi_aic8800",
    "aic8800_wifi": "aicsemi_aic8800",
}


def read_inf_text(path: pathlib.Path) -> str:
    raw = path.read_bytes()
    if raw.startswith((b"\xff\xfe", b"\xfe\xff")):
        return raw.decode("utf-16", errors="replace")
    return raw.decode("utf-8-sig", errors="replace")


def strip_inf_comment(line: str) -> str:
    return line.split(";", 1)[0].strip()


def parse_inf_metadata(path: pathlib.Path) -> tuple[str, str, str, str]:
    text = read_inf_text(path)
    in_version = False
    drv_class = "-"
    drv_date = "-"
    drv_ver = "-"

    for raw_line in text.splitlines():
        line = strip_inf_comment(raw_line)
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            in_version = line[1:-1].strip().lower() == "version"
            continue
        if not in_version:
            continue

        m = re.match(r"^(Class|DriverVer)\s*=\s*(.+)$", line, flags=re.IGNORECASE)
        if not m:
            continue
        key = m.group(1).lower()
        val = m.group(2).strip()
        if key == "class":
            drv_class = val
        elif key == "driverver":
            parts = [p.strip() for p in val.split(",", 1)]
            if len(parts) == 2:
                drv_date, drv_ver = parts[0], parts[1]
            elif parts:
                drv_ver = parts[0]

    return path.stem, drv_class, drv_ver, drv_date


def collect_driver_rows(staging: pathlib.Path) -> list[tuple[str, str, str, str]]:
    drivers_dir = staging / "drivers"
    search_root = drivers_dir if drivers_dir.is_dir() else staging
    infs = sorted(search_root.rglob("*.inf"), key=lambda p: p.stem.lower())
    return [parse_inf_metadata(p) for p in infs]


def resolve_status_slug(repo_root: pathlib.Path, drv_name: str) -> str | None:
    slug = STATUS_DOC_ALIASES.get(drv_name.lower(), drv_name)
    if (repo_root / "docs" / "en" / "status" / f"{slug}.md").is_file():
        return slug
    return None


def build_notes(
    repo_root: pathlib.Path,
    staging: pathlib.Path,
    sha: str,
    version: str,
    timestamp: str,
    archive_name: str,
    archive_size: str,
    blob_base: str,
) -> str:
    rows = collect_driver_rows(staging)
    install_en = f"{blob_base}/docs/en/install.md"
    install_zh = f"{blob_base}/docs/zh/install.md"
    ver_part = f" (`{version}`)" if version else ""
    lines: list[str] = [
        f"Automated rolling dev build{ver_part} of `{sha}` (`{timestamp}`).",
        "",
        "> [!WARNING]",
        "> These drivers are under active development and are test-signed for bring-up and evaluation.",
        f"> See the [Installation Guide]({install_en}) ([ZH]({install_zh})) before deploying to hardware.",
        "",
        "### Contents",
        "",
        (
            f"- Archive: `{archive_name}` ({archive_size})"
            if archive_size
            else f"- Archive: `{archive_name}`"
        ),
        f"- Test-signed ARM64 driver packages (`drivers/`, {len(rows)} INFs)",
        f"- AIC8800 Wi-Fi (`aic8800_usb_boot`, `aic8800_wifi`): all six AIC8800D80 USB firmware files are fetched and SHA-256 verified at build time and bundled in `drivers/aic8800_usb_boot/` (`licenses/LICENSE.aic` applies only to `fw_adid_8800d80_u02.bin`; the other five USB blobs from `radxa-pkg/aic8800` have no explicit redistribution license found); `%DriverData%\\ClassFun\\AIC8800\\usb` remains supported for manual overrides (see [`aicsemi_aic8800`]({blob_base}/docs/en/status/aicsemi_aic8800.md))",
        "- `aic8800_bt_idle` is an optional Bluetooth USB suspend extension INF needed only when enabling Wake on Wireless LAN (WoWLAN)",
        "- ARM64 + WOW64 x86 graphics and video user-mode stacks (bundled in `drivers/sunxi_gpu/` and `drivers/sunxi_cedar_ve/`)",
        "- Hardware probe and diagnostic tools (`tools/`)",
        (
            "- Signing certificates: `ClassFunRootCA.cer` (Root CA) and `sunxi-test-signing.cer` (driver signing certificate)"
            if (staging / "ClassFunRootCA.cer").is_file()
            else "- Test signing certificate (`sunxi-test-signing.cer`)"
        ),
        "- License texts and third-party notices (`LICENSE`, `THIRD_PARTY_LICENSES.md`, `licenses/`)",
        "",
        "### Driver Versions",
        "",
        "| Driver | Class | Version | Date |",
        "| --- | --- | --- | --- |",
    ]

    for name, drv_class, drv_ver, drv_date in rows:
        slug = resolve_status_slug(repo_root, name)
        if slug:
            drv_cell = f"[`{name}`]({blob_base}/docs/en/status/{slug}.md)"
        else:
            drv_cell = f"`{name}`"
        lines.append(f"| {drv_cell} | `{drv_class}` | `{drv_ver}` | `{drv_date}` |")

    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate rolling dev release notes.")
    parser.add_argument("--staging", required=True, help="Path to staged artifact directory.")
    parser.add_argument("--sha", required=True, help="Full git commit SHA.")
    parser.add_argument("--version", default="", help="Build version tag (YY.MM.DD.NN).")
    parser.add_argument("--timestamp", default="", help="UTC ISO-8601 build timestamp.")
    parser.add_argument("--archive-name", default="windows-sunxi-arm64-drivers.7z")
    parser.add_argument("--archive-size", default="")
    parser.add_argument(
        "--server-url",
        default=os.environ.get("GITHUB_SERVER_URL", "https://github.com"),
    )
    parser.add_argument(
        "--repo",
        default=os.environ.get("GITHUB_REPOSITORY", "BigfootACA/windows-sunxi"),
    )
    parser.add_argument("--output", required=True, help="Output Markdown path.")
    args = parser.parse_args()

    repo_root = pathlib.Path(__file__).resolve().parents[2]
    ts = args.timestamp or datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    blob_base = f"{args.server_url.rstrip('/')}/{args.repo}/blob/{args.sha}"
    notes = build_notes(
        repo_root=repo_root,
        staging=pathlib.Path(args.staging),
        sha=args.sha,
        version=args.version,
        timestamp=ts,
        archive_name=args.archive_name,
        archive_size=args.archive_size,
        blob_base=blob_base,
    )
    out_path = pathlib.Path(args.output)
    out_path.write_text(notes, encoding="utf-8")
    print(f"Wrote release notes to {out_path} ({len(notes)} bytes).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
