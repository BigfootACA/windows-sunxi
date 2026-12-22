/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pvr_fw.h"

static void ZeroBuf(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0u; i < n; ++i) b[i] = 0u;
}

static uint16_t RdLe16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t RdLe32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t RdLe64(const uint8_t *p)
{
    return (uint64_t)RdLe32(p) | ((uint64_t)RdLe32(p + 4u) << 32);
}

bool PvrFwParseImage(
    const uint8_t *blob,
    size_t blob_bytes,
    const PVR_BVNC *expected_bvnc,
    PVR_FW_IMAGE *out)
{
    if (!blob || !out || !expected_bvnc) return false;
    ZeroBuf(out, sizeof(*out));

    /* Trailer occupies the final 4 KiB block; must also have non-empty payload. */
    if (blob_bytes <= PVR_FW_BLOCK_SIZE || (blob_bytes % PVR_FW_BLOCK_SIZE) != 0u) {
        return false;
    }

    const uint8_t *hdr_ptr = blob + (blob_bytes - PVR_FW_BLOCK_SIZE);
    PVR_FW_INFO_HEADER *h = &out->header;
    h->info_version      = RdLe32(hdr_ptr + 0u);
    h->header_len        = RdLe32(hdr_ptr + 4u);
    h->layout_entry_num  = RdLe32(hdr_ptr + 8u);
    h->layout_entry_size = RdLe32(hdr_ptr + 12u);
    h->bvnc              = RdLe64(hdr_ptr + 16u);
    h->fw_page_size      = RdLe32(hdr_ptr + 24u);
    h->flags             = RdLe32(hdr_ptr + 28u);
    h->fw_version_major  = RdLe16(hdr_ptr + 32u);
    h->fw_version_minor  = RdLe16(hdr_ptr + 34u);
    h->fw_version_build  = RdLe32(hdr_ptr + 36u);
    h->device_info_size  = RdLe32(hdr_ptr + 40u);
    h->padding           = RdLe32(hdr_ptr + 44u);

    if (h->info_version != PVR_FW_INFO_VERSION_V3) return false;
    if (h->header_len < 48u || h->header_len > PVR_FW_BLOCK_SIZE) return false;
    if (h->layout_entry_num == 0u || h->layout_entry_num > PVR_FW_MAX_LAYOUT_ENTRIES) return false;
    if (h->layout_entry_size < 24u) return false;
    if (h->fw_page_size != 4096u && h->fw_page_size != 16384u && h->fw_page_size != 65536u) {
        return false;
    }

    /* Strict live-hardware BVNC check: never boot firmware built for another core. */
    const uint64_t expected_packed =
        PvrPackBvnc(expected_bvnc->b, expected_bvnc->v, expected_bvnc->n, expected_bvnc->c);
    if (h->bvnc != expected_packed) return false;

    /* Layout table must fit inside the trailing 4 KiB block after header_len. */
    const size_t table_bytes = (size_t)h->layout_entry_num * (size_t)h->layout_entry_size;
    if (table_bytes > PVR_FW_BLOCK_SIZE - h->header_len) return false;

    /* Device info sits immediately before the trailing 4 KiB block. */
    if ((size_t)h->device_info_size > blob_bytes - PVR_FW_BLOCK_SIZE) return false;
    out->device_info_offset = blob_bytes - PVR_FW_BLOCK_SIZE - (size_t)h->device_info_size;
    out->payload_bytes = out->device_info_offset;
    if (out->payload_bytes == 0u) return false;

    bool has_mips = false, has_meta = false, has_riscv = false;
    for (uint32_t i = 0u; i < h->layout_entry_num; ++i) {
        const uint8_t *ep = hdr_ptr + h->header_len + (size_t)i * h->layout_entry_size;
        PVR_FW_LAYOUT_ENTRY *e = &out->entries[i];
        e->id           = RdLe32(ep + 0u);
        e->type         = RdLe32(ep + 4u);
        e->base_addr    = RdLe32(ep + 8u);
        e->max_size     = RdLe32(ep + 12u);
        e->alloc_size   = RdLe32(ep + 16u);
        e->alloc_offset = RdLe32(ep + 20u);

        if (e->alloc_size > e->max_size) return false;
        if (e->id <= PvrFwSecMetaCorememData) has_meta = true;
        else if (e->id <= PvrFwSecMipsStack) has_mips = true;
        else if (e->id <= PvrFwSecRiscvCorememData) has_riscv = true;
        else return false;
    }

    /* Firmware image must target exactly one processor architecture. */
    const uint32_t arch_count = (has_meta ? 1u : 0u) + (has_mips ? 1u : 0u) + (has_riscv ? 1u : 0u);
    if (arch_count != 1u) return false;

    out->processor = has_mips ? PvrFwProcMips : (has_meta ? PvrFwProcMeta : PvrFwProcRiscv);
    out->entry_count = h->layout_entry_num;
    out->valid = true;
    return true;
}

const PVR_FW_LAYOUT_ENTRY *PvrFwFindSection(const PVR_FW_IMAGE *img, PVR_FW_SECTION_ID id)
{
    if (!img || !img->valid) return 0;
    for (uint32_t i = 0u; i < img->entry_count; ++i) {
        if (img->entries[i].id == (uint32_t)id) return &img->entries[i];
    }
    return 0;
}
