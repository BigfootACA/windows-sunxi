#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "de352_hw_planes.hxx"

namespace sunxi_de352_hw {

/* OVL UI and BLD offsets shared between plane programming and live diagnostics. */
constexpr ULONG kOvlUCtl    = 0x00u;
constexpr ULONG kBldEn      = 0x00u;
constexpr ULONG kBldRoutCtl = 0x80u;

inline ULONG Rd32(PUCHAR base, ULONG off)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32(PUCHAR base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

} // namespace sunxi_de352_hw
