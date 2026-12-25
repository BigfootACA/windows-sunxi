/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pipeline_internal.hxx"

namespace sunxi_pipeline {

static constexpr LONGLONG kExpectedBases[4] = { 0x05000000, 0x05510000, 0x05730000, 0x05520000 };
static constexpr ULONG kExpectedSizes[4]    = { 0x400000,   0x1000,     0x1000,     0x100000   };

/* Optional r3 DP / ComboPHY0 / AUX MMIO windows */
static constexpr LONGLONG kBaseTconTv1     = 0x05731000;
static constexpr ULONG    kMinTconTv1      = 0x1000;
static constexpr LONGLONG kBaseEdp0        = 0x05740000;
static constexpr ULONG    kMinEdp0         = 0x1000;
static constexpr LONGLONG kBaseEdp0Top     = 0x05760000;
static constexpr ULONG    kMinEdp0Top      = 0x20;
static constexpr LONGLONG kBaseSerdesTop1  = 0x06C00000;
static constexpr ULONG    kMinSerdesTop1   = 0x400;
static constexpr LONGLONG kBaseSerdesTop2  = 0x06C06000;
static constexpr ULONG    kMinSerdesTop2   = 0x2000;
static constexpr LONGLONG kBaseCombo0Top   = 0x06C01000;
static constexpr ULONG    kMinCombo0Top    = 0xA00;
static constexpr LONGLONG kBaseCombo0Pma   = 0x06C80000;
static constexpr ULONG    kMinCombo0Pma    = 0x20000;
static constexpr LONGLONG kBaseAuxHpd      = 0x06C01E00;
static constexpr ULONG    kMinAuxHpd       = 0x200;

/* Optional r3 MIPI DSI0 MMIO windows */
static constexpr LONGLONG kBaseVo0         = 0x05500000;
static constexpr ULONG    kMinVo0          = 0x1000;
static constexpr LONGLONG kBaseTconLcd0    = 0x05501000;
static constexpr ULONG    kMinTconLcd0     = 0x1000;
static constexpr LONGLONG kBaseDsi0        = 0x05506000;
static constexpr ULONG    kMinDsi0         = 0x1000;
static constexpr LONGLONG kBaseDsi0Phy     = 0x05507000;
static constexpr ULONG    kMinDsi0Phy      = 0x1000;

/* DE352 top & dual-mixer offsets */
static constexpr ULONG kDe2TconMux   = 0x008010;
static constexpr ULONG kDeBufDepth0  = 0x008050;
static constexpr ULONG kDeBufDepth1  = 0x008054;
static constexpr ULONG kDeRtmx0Ctl   = 0x008100;
static constexpr ULONG kDeRtmx0Size  = 0x008108;
static constexpr ULONG kDeRtmx1Ctl   = 0x008140;
static constexpr ULONG kDeRtmx1Size  = 0x008148;
static constexpr ULONG kDeUi0Ovl     = 0x1C1000; /* disp0 UI0 (ch 6) -> BLD0 port 2 */
static constexpr ULONG kDeUi3Ovl     = 0x221000; /* disp1 UI3 (ch 9) -> BLD1 port 0 */
static constexpr ULONG kDeVi0Tfbd    = 0x105400;
static constexpr ULONG kDeVi1Tfbd    = 0x125400;
static constexpr ULONG kDeUi0Tfbd    = 0x1C5400;
static constexpr ULONG kDeUi1Tfbd    = 0x1E5400;
static constexpr ULONG kDeBld0       = 0x281000;
static constexpr ULONG kDeBld1       = 0x2A1000;
static constexpr ULONG kDeFmtXrgb8888 = 0x04;

struct DiscoveredWindow {
    PHYSICAL_ADDRESS Phys;
    ULONG Length;
    bool Found;
};

static NTSTATUS MapExtraWindow(SUNXI_PIPELINE *pipe, const DiscoveredWindow &w, PUCHAR *out)
{
    if (!w.Found || pipe->ExtraMapCount >= SUNXI_PIPE_MAX_EXTRA_MAPS) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    auto va = static_cast<PUCHAR>(MmMapIoSpaceEx(w.Phys, w.Length, PAGE_READWRITE | PAGE_NOCACHE));
    if (!va) return STATUS_INSUFFICIENT_RESOURCES;
    pipe->ExtraMaps[pipe->ExtraMapCount].Base = va;
    pipe->ExtraMaps[pipe->ExtraMapCount].Length = w.Length;
    pipe->ExtraMapCount++;
    *out = va;
    return STATUS_SUCCESS;
}

} // namespace sunxi_pipeline

VOID PipelineProgramDeMixer(
    PUCHAR de,
    ULONG dispIndex,
    ULONG tconMux,
    const DOD_TIMING *mode,
    ULONGLONG fbPhys,
    ULONG pitch,
    ULONG pixelMode)
{
    using namespace sunxi_pipeline;

    if (!de || !mode || !mode->width || !mode->height) return;

    const ULONG disp = (dispIndex == 0u) ? 0u : 1u;
    const ULONG size = ((mode->height - 1u) << 16) | (mode->width - 1u);
    const ULONG rtmxCtl  = (disp == 0u) ? kDeRtmx0Ctl  : kDeRtmx1Ctl;
    const ULONG rtmxSize = (disp == 0u) ? kDeRtmx0Size : kDeRtmx1Size;
    const ULONG ovl      = (disp == 0u) ? kDeUi0Ovl    : kDeUi3Ovl;
    const ULONG bld      = (disp == 0u) ? kDeBld0      : kDeBld1;
    const ULONG bldPort  = (disp == 0u) ? 2u           : 0u;

    /* Route dispIndex -> tconMux in DE2TCON_MUX without colliding with the other mixer. */
    if (tconMux <= 0xFu) {
        ULONG mux = Rd32(de, kDe2TconMux);
        const ULONG other = 1u - disp;
        const ULONG otherShift = other * 4u;
        if (((mux >> otherShift) & 0xFu) == tconMux) {
            mux = (mux & ~(0xFu << otherShift)) | (0xFu << otherShift);
        }
        const ULONG shift = disp * 4u;
        mux = (mux & ~(0xFu << shift)) | ((tconMux & 0xFu) << shift);
        Wr32(de, kDe2TconMux, mux);
    }

    Wr32(de, (disp == 0u) ? kDeBufDepth0 : kDeBufDepth1, (disp == 0u) ? 0x2000u : 0x1000u);

    ULONG pmBits = 0u;
    if (pixelMode == 2u) pmBits = 1u;
    else if (pixelMode >= 4u) pmBits = 2u;

    Wr32(de, rtmxCtl, (pmBits << 16) | 1u);
    Wr32(de, rtmxSize, size);

    /* Ensure TFBD is off on disp0 UI0 before programming linear OVL. */
    if (disp == 0u) {
        Wr32(de, kDeUi0Tfbd, 0u);
    }

    if (fbPhys != 0ULL) {
        /* UI layer 0: linear XRGB8888, global alpha 0xFF, no scaling. */
        Wr32(de, ovl + 0x04, size);
        Wr32(de, ovl + 0x08, 0u);
        Wr32(de, ovl + 0x0C, pitch);
        Wr32(de, ovl + 0x10, static_cast<ULONG>(fbPhys & 0xFFFFFFFFULL));
        Wr32(de, ovl + 0x14, 0u);
        Wr32(de, ovl + 0x80, static_cast<ULONG>((fbPhys >> 32) & 0xFFULL));
        Wr32(de, ovl + 0x84, 0u);
        Wr32(de, ovl + 0x88, size);
        Wr32(de, ovl + 0x00, 0xFF000000u | (kDeFmtXrgb8888 << 8) | (1u << 1) | 1u);
    } else {
        Wr32(de, ovl + 0x00, 0u);
    }

    /* Blender: pipe 0 <- bldPort (UI0 on disp0, UI3 on disp1), source over opaque black. */
    Wr32(de, bld + 0x04, 0xFF000000u);
    Wr32(de, bld + 0x08, size);
    Wr32(de, bld + 0x0C, 0u);
    Wr32(de, bld + 0x80, bldPort);
    Wr32(de, bld + 0x84, 0u);
    Wr32(de, bld + 0x88, 0u);
    Wr32(de, bld + 0x8C, size);
    Wr32(de, bld + 0x90, 0x03010301u);
    Wr32(de, bld + 0xFC, 0u);
    Wr32(de, bld + 0x00, (fbPhys != 0ULL) ? ((1u << 8) | 1u) : 0u);
}

VOID PipelineDisableDeMixer(PUCHAR de, ULONG dispIndex)
{
    using namespace sunxi_pipeline;

    if (!de) return;
    const ULONG disp = (dispIndex == 0u) ? 0u : 1u;
    if (disp == 0u) {
        Wr32(de, kDeVi0Tfbd, 0u);
        Wr32(de, kDeVi1Tfbd, 0u);
        Wr32(de, kDeUi0Tfbd, 0u);
        Wr32(de, kDeUi1Tfbd, 0u);
    }
    Wr32(de, (disp == 0u) ? kDeUi0Ovl : kDeUi3Ovl, 0u);
    Wr32(de, (disp == 0u) ? kDeBld0   : kDeBld1,   0u);
    Wr32(de, (disp == 0u) ? kDeRtmx0Ctl : kDeRtmx1Ctl, 0u);
}

NTSTATUS PipelineMap(
    SUNXI_PIPELINE *pipe,
    PCM_RESOURCE_LIST translated,
    bool mapAll,
    bool mapHdmi,
    bool mapDp,
    bool mapDsi)
{
    using namespace sunxi_pipeline;

    if (!pipe) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(pipe, sizeof(*pipe));
    DpHwInitStruct(&pipe->Dp);
    DsiHwInitStruct(&pipe->Dsi);
    if (!mapAll && !mapHdmi) return STATUS_SUCCESS;
    if (!translated || translated->Count != 1u) return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* Base HDMI windows must match r1/r2 contract strictly; extra r3 windows are discovered by PA. */
    DiscoveredWindow baseWin[4] = {};
    DiscoveredWindow dpWin[8] = {};
    DiscoveredWindow dsiWin[4] = {};
    ULONG baseFound = 0u;
    ULONG extraMem = 0u;
    ULONG irq = 0u;

    const auto &p = translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < p.Count; ++i) {
        const auto &d = p.PartialDescriptors[i];
        if (d.Type == CmResourceTypeMemory) {
            if ((d.Flags & CM_RESOURCE_MEMORY_READ_ONLY) ||
                d.ShareDisposition != CmResourceShareDeviceExclusive) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            const LONGLONG pa = d.u.Memory.Start.QuadPart;
            const ULONG len = d.u.Memory.Length;
            /*
             * Device trees give some optional blocks one byte or a few
             * registers short of their page (dsi0 0xfff, dsi0_phy 0x1ff).
             * A mapping covers whole pages, so compare whole pages.
             */
            const ULONG pageLen = (len <= MAXULONG - PAGE_SIZE) ? static_cast<ULONG>(ROUND_TO_PAGES(len)) : len;

            bool matchedBase = false;
            for (ULONG b = 0; b < 4u; ++b) {
                if (pa == kExpectedBases[b] && len == kExpectedSizes[b] && !baseWin[b].Found) {
                    baseWin[b] = { d.u.Memory.Start, len, true };
                    ++baseFound;
                    matchedBase = true;
                    break;
                }
            }
            if (matchedBase) continue;

            /* Check optional DP/ComboPHY/AUX windows */
            const LONGLONG dpBases[8] = {
                kBaseTconTv1, kBaseEdp0, kBaseEdp0Top, kBaseSerdesTop1,
                kBaseSerdesTop2, kBaseCombo0Top, kBaseCombo0Pma, kBaseAuxHpd
            };
            const ULONG dpMins[8] = {
                kMinTconTv1, kMinEdp0, kMinEdp0Top, kMinSerdesTop1,
                kMinSerdesTop2, kMinCombo0Top, kMinCombo0Pma, kMinAuxHpd
            };
            /*
             * A known optional window that is too short only costs its own
             * output. It must not fail the whole mapping: that used to leave
             * HDMI mode setting and the 3D core off as well.
             */
            bool matchedExtra = false;
            for (ULONG k = 0; k < 8u; ++k) {
                if (pa == dpBases[k]) {
                    if (pageLen >= dpMins[k] && !dpWin[k].Found) {
                        dpWin[k] = { d.u.Memory.Start, pageLen, true };
                    }
                    ++extraMem;
                    matchedExtra = true;
                    break;
                }
            }
            if (matchedExtra) continue;

            /* Check optional MIPI DSI0 windows */
            const LONGLONG dsiBases[4] = { kBaseVo0, kBaseTconLcd0, kBaseDsi0, kBaseDsi0Phy };
            const ULONG dsiMins[4]     = { kMinVo0,  kMinTconLcd0,  kMinDsi0,  kMinDsi0Phy };
            for (ULONG k = 0; k < 4u; ++k) {
                if (pa == dsiBases[k]) {
                    if (pageLen >= dsiMins[k] && !dsiWin[k].Found) {
                        dsiWin[k] = { d.u.Memory.Start, pageLen, true };
                    }
                    ++extraMem;
                    matchedExtra = true;
                    break;
                }
            }
            if (!matchedExtra) {
                /* Allow GPU MMIO (0x01800000) in the RADXA801 _CRS (display + PowerVR); reject unknown windows on r1/r2. */
                if (pa == 0x01800000LL) {
                    ++extraMem;
                } else if (!mapDp && !mapDsi) {
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
            }
        } else if (d.Type == CmResourceTypeInterrupt) {
            if ((d.Flags & CM_RESOURCE_INTERRUPT_LATCHED) ||
                d.ShareDisposition != CmResourceShareDeviceExclusive) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            ++irq;
        }
    }

    if (baseFound != 4u || irq < 4u || (extraMem == 0u && irq != 4u)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    auto mapBase = [&](ULONG idx, PUCHAR *out) -> NTSTATUS {
        *out = static_cast<PUCHAR>(MmMapIoSpaceEx(baseWin[idx].Phys, baseWin[idx].Length, PAGE_READWRITE | PAGE_NOCACHE));
        return *out ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    };

    if (mapAll) {
        NTSTATUS s = mapBase(0, &pipe->De);
        if (NT_SUCCESS(s)) s = mapBase(1, &pipe->Top);
        if (NT_SUCCESS(s)) s = mapBase(2, &pipe->Tv);
        if (NT_SUCCESS(s)) s = mapBase(3, &pipe->Hdmi);
        if (!NT_SUCCESS(s)) {
            PipelineUnmap(pipe);
            return s;
        }
        for (ULONG i = 0; i < 4u; ++i) pipe->Lengths[i] = baseWin[i].Length;
        pipe->MappedAll = true;
        pipe->MappedHdmi = true;

        /* Map optional DP / eDP / ComboPHY0 windows if all 8 are present */
        if (mapDp) {
            bool allDp = true;
            for (ULONG k = 0; k < 8u; ++k) {
                if (!dpWin[k].Found) { allDp = false; break; }
            }
            if (allDp) {
                PUCHAR *ptrs[8] = {
                    &pipe->Dp.Tv1, &pipe->Dp.Edp, &pipe->Dp.EdpTop, &pipe->Dp.SerdesTop1,
                    &pipe->Dp.SerdesTop2, &pipe->Dp.Combo0Top, &pipe->Dp.Combo0Pma, &pipe->Dp.AuxHpd
                };
                NTSTATUS ds = STATUS_SUCCESS;
                for (ULONG k = 0; k < 8u && NT_SUCCESS(ds); ++k) {
                    ds = MapExtraWindow(pipe, dpWin[k], ptrs[k]);
                }
                if (NT_SUCCESS(ds)) {
                    pipe->Dp.De = pipe->De;
                    pipe->Dp.Vo1 = pipe->Top;
                    pipe->Dp.Mapped = true;
                }
            }
        }

        /* Map optional MIPI DSI0 windows if all 4 are present */
        if (mapDsi) {
            bool allDsi = true;
            for (ULONG k = 0; k < 4u; ++k) {
                if (!dsiWin[k].Found) { allDsi = false; break; }
            }
            if (allDsi) {
                PUCHAR *ptrs[4] = {
                    &pipe->Dsi.Vo0, &pipe->Dsi.TconLcd0, &pipe->Dsi.Dsi0, &pipe->Dsi.Dsi0Phy
                };
                NTSTATUS ds = STATUS_SUCCESS;
                for (ULONG k = 0; k < 4u && NT_SUCCESS(ds); ++k) {
                    ds = MapExtraWindow(pipe, dsiWin[k], ptrs[k]);
                }
                if (NT_SUCCESS(ds)) {
                    pipe->Dsi.De = pipe->De;
                    pipe->Dsi.Mapped = true;
                }
            }
        }

        return STATUS_SUCCESS;
    }

    NTSTATUS s = mapBase(3, &pipe->Hdmi);
    if (!NT_SUCCESS(s)) return s;
    pipe->Lengths[3] = baseWin[3].Length;
    pipe->MappedHdmi = true;
    return STATUS_SUCCESS;
}

VOID PipelineUnmap(SUNXI_PIPELINE *pipe)
{
    if (!pipe) return;
    for (ULONG i = 0; i < pipe->ExtraMapCount; ++i) {
        if (pipe->ExtraMaps[i].Base) {
            MmUnmapIoSpace(pipe->ExtraMaps[i].Base, pipe->ExtraMaps[i].Length);
            pipe->ExtraMaps[i].Base = nullptr;
            pipe->ExtraMaps[i].Length = 0u;
        }
    }
    pipe->ExtraMapCount = 0u;
    DpHwInitStruct(&pipe->Dp);
    DsiHwInitStruct(&pipe->Dsi);

    if (pipe->De)   { MmUnmapIoSpace(pipe->De,   pipe->Lengths[0]); pipe->De = nullptr; }
    if (pipe->Top)  { MmUnmapIoSpace(pipe->Top,  pipe->Lengths[1]); pipe->Top = nullptr; }
    if (pipe->Tv)   { MmUnmapIoSpace(pipe->Tv,   pipe->Lengths[2]); pipe->Tv = nullptr; }
    if (pipe->Hdmi) { MmUnmapIoSpace(pipe->Hdmi, pipe->Lengths[3]); pipe->Hdmi = nullptr; }
    RtlZeroMemory(pipe->Lengths, sizeof(pipe->Lengths));
    pipe->MappedAll = false;
    pipe->MappedHdmi = false;
}

NTSTATUS PipelineAllocFb(ULONG width, ULONG height, ULONG pitch, SUNXI_FB_ALLOC *out)
{
    if (!out || !width || !height || width > MAXULONG / 4u || pitch < width * 4u ||
        (pitch & 3u) || height > MAXULONG / pitch) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(out, sizeof(*out));
    const SIZE_T bytes = static_cast<SIZE_T>(pitch) * height;
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFLL;
    PVOID mem = MmAllocateContiguousMemorySpecifyCache(bytes, low, high, boundary, MmWriteCombined);
    if (!mem) return STATUS_INSUFFICIENT_RESOURCES;
    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    if (pa.QuadPart <= 0 || static_cast<ULONGLONG>(pa.QuadPart) > 0x100000000ULL - bytes) {
        MmFreeContiguousMemory(mem);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlZeroMemory(mem, bytes);
    KeMemoryBarrier();
    out->Pixels = static_cast<UCHAR *>(mem);
    out->Phys = pa;
    out->Bytes = bytes;
    out->Pitch = pitch;
    return STATUS_SUCCESS;
}

VOID PipelineFreeFb(SUNXI_FB_ALLOC *fb)
{
    if (!fb || !fb->Pixels) return;
    MmFreeContiguousMemory(fb->Pixels);
    RtlZeroMemory(fb, sizeof(*fb));
}
