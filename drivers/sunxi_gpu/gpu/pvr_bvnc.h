#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../dod/edid.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PvrFwProcUnknown = 0,
    PvrFwProcMeta    = 1,
    PvrFwProcMips    = 2,
    PvrFwProcRiscv   = 3,
} PVR_FW_PROCESSOR;

typedef struct {
    uint16_t b; /* Branch ID */
    uint16_t v; /* Version ID */
    uint16_t n; /* Number of scalable units */
    uint16_t c; /* Config ID */
} PVR_BVNC;

typedef struct {
    PVR_BVNC bvnc;
    uint64_t packed_bvnc;
    PVR_FW_PROCESSOR fw_proc;
    uint32_t phys_bus_width;    /* typically 40 or 36 bits */
    uint32_t virt_bus_width;    /* 40 bits */
    uint32_t slc_cache_line_bytes;
    uint32_t num_clusters;
    uint32_t has_tdm;
    uint32_t has_cdm;
    uint32_t has_brn63553;              /* 36-bit MIPS remap5 WA */
    uint32_t has_sys_bus_secure_reset;  /* ROGUE_CR_SYS_BUS_SECURE (0xA100) must be cleared before reset */
    uint32_t has_xe_tpu2;               /* ROGUE_CR_SOFT_RESET2 (0x0108) present */
    uint32_t layout_mars;               /* LAYOUT_MARS power island version */
    bool known_profile;
    char name[64];
} PVR_CORE_PROFILE;

static __inline uint64_t PvrPackBvnc(uint16_t b, uint16_t v, uint16_t n, uint16_t c)
{
    return ((uint64_t)b << 48) | ((uint64_t)v << 32) | ((uint64_t)n << 16) | (uint64_t)c;
}

/* Decode 64-bit ROGUE_CR_CORE_ID__PBVNC (0x0020) register value. */
bool PvrDecodePbvncReg(uint64_t pbvnc_reg, PVR_BVNC *out);

/* Look up runtime feature profile from live BVNC (never guessed from SoC name). */
void PvrResolveProfile(const PVR_BVNC *bvnc, PVR_CORE_PROFILE *out);

/* Format expected upstream firmware filename: "rogue_<B>.<V>.<N>.<C>_v1.fw". */
bool PvrFormatFirmwareName(const PVR_BVNC *bvnc, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
