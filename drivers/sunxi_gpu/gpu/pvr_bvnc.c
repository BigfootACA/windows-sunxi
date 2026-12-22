/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pvr_bvnc.h"

static size_t AppendU32(char *dst, size_t pos, size_t cap, uint32_t val)
{
    char tmp[16];
    size_t n = 0u;
    if (val == 0u) {
        tmp[n++] = '0';
    } else {
        while (val > 0u && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (val % 10u));
            val /= 10u;
        }
    }
    while (n > 0u && pos + 1u < cap) {
        dst[pos++] = tmp[--n];
    }
    return pos;
}

static size_t AppendLiteral(char *dst, size_t pos, size_t cap, const char *s)
{
    for (size_t i = 0u; s[i] != '\0' && pos + 1u < cap; ++i) {
        dst[pos++] = s[i];
    }
    return pos;
}

bool PvrDecodePbvncReg(uint64_t pbvnc_reg, PVR_BVNC *out)
{
    if (!out || pbvnc_reg == 0ULL || pbvnc_reg == ~0ULL) return false;
    out->b = (uint16_t)((pbvnc_reg >> 48) & 0xFFFFu);
    out->v = (uint16_t)((pbvnc_reg >> 32) & 0xFFFFu);
    out->n = (uint16_t)((pbvnc_reg >> 16) & 0xFFFFu);
    out->c = (uint16_t)(pbvnc_reg & 0xFFFFu);
    if (out->b == 0u || out->b == 0xFFFFu) return false;
    return true;
}

void PvrResolveProfile(const PVR_BVNC *bvnc, PVR_CORE_PROFILE *out)
{
    if (!bvnc || !out) return;
    for (size_t i = 0u; i < sizeof(*out); ++i) ((uint8_t *)out)[i] = 0u;

    out->bvnc = *bvnc;
    out->packed_bvnc = PvrPackBvnc(bvnc->b, bvnc->v, bvnc->n, bvnc->c);
    out->virt_bus_width = 40u;
    out->phys_bus_width = 40u;
    out->slc_cache_line_bytes = 64u;
    out->num_clusters = 1u;
    out->has_cdm = 1u;
    out->has_tdm = 1u;
    out->fw_proc = PvrFwProcMips;

    /* Format technical BVNC identifier ("B.V.N.C"); user-facing display names live in INF. */
    {
        size_t pos = 0u;
        pos = AppendU32(out->name, pos, sizeof(out->name), bvnc->b);
        pos = AppendLiteral(out->name, pos, sizeof(out->name), ".");
        pos = AppendU32(out->name, pos, sizeof(out->name), bvnc->v);
        pos = AppendLiteral(out->name, pos, sizeof(out->name), ".");
        pos = AppendU32(out->name, pos, sizeof(out->name), bvnc->n);
        pos = AppendLiteral(out->name, pos, sizeof(out->name), ".");
        pos = AppendU32(out->name, pos, sizeof(out->name), bvnc->c);
        out->name[pos] = '\0';
    }

    /* Known BXM / Rogue Series-B hardware feature profiles (selected strictly from live BVNC). */
    if (bvnc->b == 36u && bvnc->v == 52u && bvnc->n == 104u && bvnc->c == 182u) {
        out->known_profile = true;
        out->fw_proc = PvrFwProcMips;
        out->phys_bus_width = 40u;
        out->slc_cache_line_bytes = 64u;
        out->num_clusters = 1u;
    } else if (bvnc->b == 36u && bvnc->v == 56u && bvnc->n == 104u && bvnc->c == 183u) {
        out->known_profile = true;
        out->fw_proc = PvrFwProcMips;
        out->phys_bus_width = 36u;
        out->has_brn63553 = 1u;
        out->has_sys_bus_secure_reset = 1u;
        out->has_xe_tpu2 = 1u;
        out->layout_mars = 1u;
        out->slc_cache_line_bytes = 64u;
        out->num_clusters = 1u;
    } else if (bvnc->b == 36u && bvnc->v == 53u && bvnc->n == 104u && bvnc->c == 796u) {
        out->known_profile = true;
        out->fw_proc = PvrFwProcMips;
        out->phys_bus_width = 40u;
        out->slc_cache_line_bytes = 64u;
        out->num_clusters = 1u;
    } else if (bvnc->b == 33u && bvnc->v == 15u && bvnc->n == 11u && bvnc->c == 3u) {
        out->known_profile = true;
        out->fw_proc = PvrFwProcMips;
        out->phys_bus_width = 36u;
        out->has_brn63553 = 1u;
        out->slc_cache_line_bytes = 64u;
        out->num_clusters = 1u;
    } else {
        out->known_profile = false;
    }
}

bool PvrFormatFirmwareName(const PVR_BVNC *bvnc, char *buf, size_t cap)
{
    if (!bvnc || !buf || cap < 24u || bvnc->b == 0u) return false;
    size_t pos = 0u;
    pos = AppendLiteral(buf, pos, cap, "rogue_");
    pos = AppendU32(buf, pos, cap, bvnc->b);
    pos = AppendLiteral(buf, pos, cap, ".");
    pos = AppendU32(buf, pos, cap, bvnc->v);
    pos = AppendLiteral(buf, pos, cap, ".");
    pos = AppendU32(buf, pos, cap, bvnc->n);
    pos = AppendLiteral(buf, pos, cap, ".");
    pos = AppendU32(buf, pos, cap, bvnc->c);
    pos = AppendLiteral(buf, pos, cap, "_v1.fw");
    if (pos >= cap) return false;
    buf[pos] = '\0';
    return true;
}
