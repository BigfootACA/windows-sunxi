#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../dod/edid.h"

/*
 * Imagination PowerVR Rogue / BXM-4-64 Core Control Register offsets.
 * All offsets are verified against Imagination rogue_cr_defs and checked
 * against the mapped _CRS length before access (A733 DT length is 0x8FFFF;
 * accesses touching offset >= length are strictly rejected).
 */

/* Clocks & Core Identification */
#define PVR_CR_CLK_CTRL                      0x0000u
#define PVR_CR_CLK_STATUS                    0x0008u
#define PVR_CR_CORE_ID                       0x0018u
#define PVR_CR_CORE_ID_PBVNC                 0x0020u
#define PVR_CR_CORE_REVISION                 0x0020u
#define PVR_CR_DESIGNER_REV_FIELD1           0x0028u

/* Reset & Events */
#define PVR_CR_SOFT_RESET                    0x0100u
#define PVR_CR_SOFT_RESET2                   0x0108u
#define PVR_CR_EVENT_STATUS                  0x0130u
#define PVR_CR_EVENT_CLEAR                   0x0138u
#define PVR_CR_TIMER                         0x0160u   /* free-running; firmware trace timestamps */

/* MIPS Firmware Processor Wrapper & Remaps (BXM / Rogue MIPS cores) */
#define PVR_CR_MIPS_WRAPPER_CONFIG           0x0810u
#define PVR_CR_MIPS_ADDR_REMAP1_CONFIG1      0x0818u
#define PVR_CR_MIPS_ADDR_REMAP1_CONFIG2      0x0820u
#define PVR_CR_MIPS_ADDR_REMAP2_CONFIG1      0x0828u
#define PVR_CR_MIPS_ADDR_REMAP2_CONFIG2      0x0830u
#define PVR_CR_MIPS_ADDR_REMAP3_CONFIG1      0x0838u
#define PVR_CR_MIPS_ADDR_REMAP3_CONFIG2      0x0840u
#define PVR_CR_MIPS_ADDR_REMAP4_CONFIG1      0x0848u
#define PVR_CR_MIPS_ADDR_REMAP4_CONFIG2      0x0850u
#define PVR_CR_MIPS_ADDR_REMAP5_CONFIG1      0x0858u
#define PVR_CR_MIPS_ADDR_REMAP5_CONFIG2      0x0860u
#define PVR_CR_MIPS_WRAPPER_IRQ_STATUS       0x08A8u
#define PVR_CR_MIPS_WRAPPER_IRQ_CLEAR        0x08B0u
#define PVR_CR_MIPS_DEBUG_CONFIG             0x08C8u
#define PVR_CR_MIPS_EXCEPTION_STATUS         0x08D0u

#define PVR_CR_MIPS_WRAPPER_IRQ_EVENT_EN     0x00000001u
#define PVR_CR_MIPS_REMAP_ENABLE             0x0000000000000001ULL
#define PVR_CR_MIPS_BOOT_ISA_MICROMIPS       0x00000001u

/* MTS (Meta/MIPS Task Scheduler) Doorbells */
#define PVR_CR_MTS_SCHEDULE                  0x0B00u
#define PVR_CR_MTS_GARTEN_WRAPPER_CONFIG     0x0B50u
#define PVR_CR_MTS_INTCTX                    0x0B98u
#define PVR_CR_MTS_BGCTX                     0x0BA0u
#define PVR_CR_META_BOOT                     0x0BF8u

/* BIF / MMU Catalog Base & Fault Status */
#define PVR_CR_BIF_CAT_BASE_INDEX            0x1240u
#define PVR_CR_BIF_CTRL_INVAL                0x12A0u
#define PVR_CR_BIF_CTRL                      0x12A8u
#define PVR_CR_BIF_FAULT_BANK0_MMU_STATUS    0x12B0u
#define PVR_CR_BIF_FAULT_BANK0_REQ_STATUS    0x12B8u
#define PVR_CR_MMU_CBASE_MAPPING_CONTEXT     0xE140u
#define PVR_CR_MMU_CBASE_MAPPING             0xE148u

/* MTS schedule doorbell helpers */
#define PVR_MTS_SCHEDULE_DM_FW               0x00000000u
#define PVR_MTS_SCHEDULE_DM_GEOM             0x00000001u
#define PVR_MTS_SCHEDULE_DM_FRAG             0x00000002u
#define PVR_MTS_SCHEDULE_DM_CDM              0x00000003u
#define PVR_MTS_SCHEDULE_DM_TDM              0x00000004u

/* Bounds guard: enforces entire access [offset, offset + width) fits within mapped _CRS length. */
static __inline bool PvrRegOffsetFits(uint32_t offset, uint32_t accessWidth, uint32_t regLength)
{
    if (accessWidth != 4u && accessWidth != 8u) return false;
    if ((offset & (accessWidth - 1u)) != 0u) return false;
    if (offset > regLength) return false;
    return (regLength - offset) >= accessWidth;
}
