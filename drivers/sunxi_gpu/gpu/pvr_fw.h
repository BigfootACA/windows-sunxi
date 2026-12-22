#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../dod/edid.h"
#include "pvr_bvnc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PVR_FW_BLOCK_SIZE            4096u
#define PVR_FW_INFO_VERSION_V3       3u
#define PVR_FW_MAX_LAYOUT_ENTRIES    8u
#define PVR_FW_FLAG_OPEN_SOURCE      (1u << 0)

typedef enum {
    PvrFwSecMetaCode          = 0,
    PvrFwSecMetaPrivateData   = 1,
    PvrFwSecMetaCorememCode   = 2,
    PvrFwSecMetaCorememData   = 3,
    PvrFwSecMipsCode          = 4,
    PvrFwSecMipsExceptions    = 5,
    PvrFwSecMipsBootCode      = 6,
    PvrFwSecMipsPrivateData   = 7,
    PvrFwSecMipsBootData      = 8,
    PvrFwSecMipsStack         = 9,
    PvrFwSecRiscvUncachedCode = 10,
    PvrFwSecRiscvCachedCode   = 11,
    PvrFwSecRiscvPrivateData  = 12,
    PvrFwSecRiscvCorememCode  = 13,
    PvrFwSecRiscvCorememData  = 14,
} PVR_FW_SECTION_ID;

typedef enum {
    PvrFwSecTypeNone        = 0,
    PvrFwSecTypeCode        = 1,
    PvrFwSecTypeData        = 2,
    PvrFwSecTypeCorememCode = 3,
    PvrFwSecTypeCorememData = 4,
} PVR_FW_SECTION_TYPE;

/* Binary layout matching upstream Linux pvr_fw_info_header (48 bytes). */
typedef struct {
    uint32_t info_version;
    uint32_t header_len;
    uint32_t layout_entry_num;
    uint32_t layout_entry_size;
    uint64_t bvnc;
    uint32_t fw_page_size;
    uint32_t flags;
    uint16_t fw_version_major;
    uint16_t fw_version_minor;
    uint32_t fw_version_build;
    uint32_t device_info_size;
    uint32_t padding;
} PVR_FW_INFO_HEADER;

/* Binary layout matching upstream Linux pvr_fw_layout_entry (24 bytes). */
typedef struct {
    uint32_t id;
    uint32_t type;
    uint32_t base_addr;
    uint32_t max_size;
    uint32_t alloc_size;
    uint32_t alloc_offset;
} PVR_FW_LAYOUT_ENTRY;

typedef struct {
    PVR_FW_INFO_HEADER header;
    PVR_FW_LAYOUT_ENTRY entries[PVR_FW_MAX_LAYOUT_ENTRIES];
    uint32_t entry_count;
    size_t payload_bytes;     /* ELF/LDR image size preceding device_info + trailer */
    size_t device_info_offset;
    PVR_FW_PROCESSOR processor;
    bool valid;
} PVR_FW_IMAGE;

/*
 * Parse and validate a PowerVR firmware binary container against the live
 * hardware BVNC. Fails closed on any header version, size, bounds, or BVNC
 * mismatch.
 */
bool PvrFwParseImage(
    const uint8_t *blob,
    size_t blob_bytes,
    const PVR_BVNC *expected_bvnc,
    PVR_FW_IMAGE *out);

const PVR_FW_LAYOUT_ENTRY *PvrFwFindSection(
    const PVR_FW_IMAGE *img,
    PVR_FW_SECTION_ID id);

#ifdef __cplusplus
}
#endif
