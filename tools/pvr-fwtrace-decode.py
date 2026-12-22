#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode "SUNXI_GPU[fwtrace]" lines (sunxi_gpu hard-reset dump of the PowerVR
firmware trace) with the format table of Linux pvr_rogue_fwif_sf.h.

    pvr-fwtrace-decode.py pvr_rogue_fwif_sf.h kmdlog-output.txt
"""
import re
import sys

GROUPS = ["NULL", "MAIN", "CLEANUP", "CSW", "PM", "RTD", "SPM", "MTS", "BIF", "MISC", "POW", "HWR", "HWP",
          "RPM", "DMA", "DBG"]


def load_table(path):
    text = open(path, encoding="utf-8", errors="replace").read()
    rx = re.compile(r'ROGUE_FW_LOG_CREATESFID\(\s*(\d+)\s*,\s*ROGUE_FW_GROUP_(\w+)\s*,\s*(\d+)\s*\)\s*,\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\}')
    table = {}
    for m in rx.finditer(text):
        num, group, nparams = int(m.group(1)), m.group(2), int(m.group(3))
        fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(4)))
        gi = GROUPS.index(group) if group in GROUPS else 0
        table[(num, gi)] = (nparams, group, fmt)
    return table


def c_format(fmt, args):
    out, ai = [], 0
    for part in re.split(r'(%[-#0 +]*\d*(?:\.\d+)?(?:ll|l|h)?[diuxXcsp%])', fmt):
        if part.startswith("%") and len(part) > 1:
            if part == "%%":
                out.append("%")
                continue
            v = args[ai] if ai < len(args) else 0
            ai += 1
            conv = part[-1]
            out.append(("%08x" % v) if conv in "xXp" else (str(v - (1 << 32) if conv in "di" and v & 0x80000000 else v)))
        else:
            out.append(part)
    return "".join(out)


def main():
    table = load_table(sys.argv[1])
    words = []
    for line in open(sys.argv[2], encoding="utf-8", errors="replace"):
        m = re.search(r'SUNXI_GPU\[fwtrace\]: (\d{5})((?: [0-9a-f]{8}){16})', line)
        if m:
            words.extend(int(w, 16) for w in m.group(2).split())
    i = 0
    while i < len(words):
        w = words[i]
        if (w & 0xFFF00000) != 0x70000000:     # ROGUE_FW_LOG_VALIDID
            i += 1
            continue
        num, grp, nparams = w & 0xFFF, (w >> 12) & 0xF, (w >> 16) & 0xF
        if i + 2 + nparams > len(words):
            break
        ts = (words[i + 1] << 32) | words[i + 2]
        ts &= 0x0000FFFFFFFFFFFF
        args = words[i + 3:i + 3 + nparams]
        entry = table.get((num, grp))
        text = c_format(entry[2], args) if entry else "id %d group %s params %s" % (num, GROUPS[grp], args)
        print("[%14d] %-7s %s" % (ts, GROUPS[grp], text))
        i += 3 + nparams


if __name__ == "__main__":
    main()
