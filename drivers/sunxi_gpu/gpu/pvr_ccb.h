#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../dod/edid.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Imagination PowerVR Firmware Interface (FWIF) KCCB / FWCCB ring buffers.
 * Commands share the 0x2ABC << 16 magic prefix verified in pvr_rogue_fwif.h.
 */
#define PVR_FWIF_CMD_MAGIC_MASK       0xFFFF0000u
#define PVR_FWIF_CMD_MAGIC_SHIFTED    0x2ABC0000u

/* Kernel-to-Firmware CCB (KCCB) command types */
#define PVR_KCCB_CMD_KICK             (101u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_MMUCACHE         (102u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_SLCFLUSHINVAL    (105u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_CLEANUP          (106u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_POW              (107u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_HEALTH_CHECK     (115u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_COMBINED_GEOM_FRAG (117u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_FREELIST_GROW_UPDATE (110u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_FREELISTS_RECONSTRUCTION_UPDATE (112u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_FREELISTS_RECONSTRUCTION_FAILED_FLAG 0x80000000u

/* rogue_fwif_fwccb_cmd_type as sent by the A733 firmware (rogue_36.56.104.183):
 * observed 0x2ABC0068 / 0x2ABC0069 after a FRAG lockup. */
#define PVR_FWCCB_CMD_ROGUE_FREELIST_GROW (103u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_ROGUE_FREELISTS_RECONSTRUCTION (104u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_ROGUE_CONTEXT_RESET_NOTIFICATION (105u | PVR_FWIF_CMD_MAGIC_SHIFTED)

/* Firmware-to-Kernel CCB (FWCCB) command types */
#define PVR_FWCCB_CMD_REQUEST_RESTART (1u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_FREELIST_GROW   (2u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_CONTEXT_RESET   (3u | PVR_FWIF_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_UPDATE_STATS    (4u | PVR_FWIF_CMD_MAGIC_SHIFTED)

#define PVR_CCB_CMD_SLOT_BYTES        64u /* Fixed 64-byte aligned command slot */

/* Shared uncached CCB control block (binary-exact struct rogue_fwif_ccb_ctl, 144 bytes). */
typedef struct {
    volatile uint32_t write_offset; /* 0x00 */
    uint8_t padding[124];           /* 0x04..0x7F (cache-line separation) */
    volatile uint32_t read_offset;  /* 0x80 */
    uint32_t wrap_mask;             /* 0x84 */
    uint32_t cmd_size;              /* 0x88 */
    uint32_t padding2;              /* 0x8C */
} PVR_CCB_CTRL;

/* Generic 64-byte KCCB command packet. */
typedef struct {
    uint32_t cmd_type;
    uint32_t dm;            /* Data Master (0=FW, 1=GEOM, 2=FRAG, 3=CDM, 4=TDM) */
    uint32_t kccb_flags;
    uint32_t fence_seq;
    uint32_t payload[12];
} PVR_KCCB_CMD;

/* Generic 64-byte FWCCB command packet. */
typedef struct {
    uint32_t cmd_type;
    uint32_t status;
    uint32_t payload[14];
} PVR_FWCCB_CMD;

typedef struct {
    PVR_CCB_CTRL *ctrl;
    uint8_t *ring;
    uint32_t num_slots;     /* power of 2 */
    uint32_t slot_bytes;
    uint32_t ctrl_fw_addr;
    uint32_t ring_fw_addr;
    uint32_t next_seq;
    bool initialized;
} PVR_CCB_RING;

bool PvrCcbInit(
    PVR_CCB_RING *ccb,
    PVR_CCB_CTRL *ctrl_mem,
    uint8_t *ring_mem,
    uint32_t num_slots_log2,
    uint32_t slot_bytes,
    uint32_t ctrl_fw_addr,
    uint32_t ring_fw_addr);

uint32_t PvrCcbFreeSlots(const PVR_CCB_RING *ccb);
uint32_t PvrCcbPendingCount(const PVR_CCB_RING *ccb);

/* Enqueue one command into KCCB (returns assigned slot index via out_slot). */
bool PvrKccbSubmit(PVR_CCB_RING *kccb, const PVR_KCCB_CMD *cmd, uint32_t *out_slot);

/* Pop one command from FWCCB (returns false if ring is empty). */
bool PvrFwccbPop(PVR_CCB_RING *fwccb, PVR_FWCCB_CMD *out_cmd);

/* Command packet builders */
void PvrKccbBuildHealthCheck(PVR_KCCB_CMD *out, uint32_t seq);
void PvrKccbBuildMmuCacheInval(PVR_KCCB_CMD *out, uint32_t fw_ctx_addr, uint32_t flags, uint32_t seq);
void PvrKccbBuildSlcFlushInval(PVR_KCCB_CMD *out, bool invalidate, uint32_t seq);
void PvrKccbBuildKick(
    PVR_KCCB_CMD *out,
    uint32_t dm,
    uint32_t fw_ctx_addr,
    uint32_t client_ccb_woff,
    uint32_t seq);

#ifdef __cplusplus
}
#endif
