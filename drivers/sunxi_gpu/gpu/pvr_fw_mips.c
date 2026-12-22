/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pvr_fw_mips.h"

/* Compile-time ABI checks matching upstream drm/imagination v1 FWIF on 64-bit host */
typedef char pvr_chk_boot_data[(sizeof(PVR_MIPS_BOOT_DATA) == 64u) ? 1 : -1];
typedef char pvr_chk_conn_ctl[(sizeof(PVR_FWIF_CONNECTION_CTL) == 16u) ? 1 : -1];
typedef char pvr_chk_osinit[(sizeof(PVR_FWIF_OSINIT) == 104u) ? 1 : -1];
typedef char pvr_chk_sysinit[(sizeof(PVR_FWIF_SYSINIT) == 544u) ? 1 : -1];
typedef char pvr_chk_runtime_cfg[(sizeof(PVR_FWIF_RUNTIME_CFG) == 72u) ? 1 : -1];
typedef char pvr_chk_tracebuf[(sizeof(PVR_FWIF_TRACEBUF) == 864u) ? 1 : -1];

/* Minimal ELF32 little-endian header & program header (portable clean-room) */
#define PVR_ELF_PT_LOAD 1u

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} PVR_ELF32_HDR;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} PVR_ELF32_PHDR;

static void ZeroBytes(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static void CopyBytes(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static uint16_t RdU16Le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t RdU32Le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

bool PvrMipsIsSensitivePhysAddr(uint64_t phys_addr)
{
    return (phys_addr & ~0x3FFFULL) == (uint64_t)PVR_MIPS_BOOT_REMAP_IN;
}

uint32_t PvrMipsEncodePte(uint64_t phys_addr, uint32_t phys_bus_width, bool uncached)
{
    const uint32_t pfn_mask = (phys_bus_width > 32u) ? PVR_MIPS_PTE_PFN_MASK_GT32 : PVR_MIPS_PTE_PFN_MASK_32;
    const uint32_t cache_policy = uncached ? PVR_MIPS_PTE_CACHE_UC :
                                  ((phys_bus_width > 32u) ? PVR_MIPS_PTE_CACHE_WT : PVR_MIPS_PTE_CACHE_WB);

    const uint32_t pfn_bits = (uint32_t)(((phys_addr >> PVR_MIPS_PAGE_SHIFT) << PVR_MIPS_PTE_PFN_SHIFT) & pfn_mask);
    const uint32_t flags = (cache_policy << PVR_MIPS_PTE_CACHE_SHIFT) |
                           PVR_MIPS_PTE_DIRTY | PVR_MIPS_PTE_VALID | PVR_MIPS_PTE_GLOBAL;
    return pfn_bits | flags;
}

bool PvrMipsMapRange(
    uint32_t *pt,
    uint32_t fw_offset,
    uint64_t phys_addr,
    uint32_t size_bytes,
    uint32_t phys_bus_width,
    bool uncached)
{
    if (!pt || size_bytes == 0u) return false;
    if ((fw_offset & (PVR_MIPS_PAGE_SIZE - 1u)) != 0u ||
        (phys_addr & (PVR_MIPS_PAGE_SIZE - 1u)) != 0u) {
        return false;
    }

    const uint32_t aligned_size = (size_bytes + PVR_MIPS_PAGE_SIZE - 1u) & ~(PVR_MIPS_PAGE_SIZE - 1u);
    if (fw_offset >= PVR_MIPS_FW_HEAP_SIZE || aligned_size > PVR_MIPS_FW_HEAP_SIZE - fw_offset) {
        return false;
    }

    const uint32_t start_pfn = fw_offset >> PVR_MIPS_PAGE_SHIFT;
    const uint32_t num_pages = aligned_size >> PVR_MIPS_PAGE_SHIFT;
    for (uint32_t i = 0u; i < num_pages; ++i) {
        const uint64_t pa = phys_addr + ((uint64_t)i << PVR_MIPS_PAGE_SHIFT);
        pt[start_pfn + i] = PvrMipsEncodePte(pa, phys_bus_width, uncached);
    }
    return true;
}

void PvrFwComputeSectionSizes(
    const PVR_FW_IMAGE *img,
    uint32_t *out_code_size,
    uint32_t *out_data_size,
    uint32_t *out_core_code_size,
    uint32_t *out_core_data_size)
{
    uint32_t code = 0u, data = 0u, ccode = 0u, cdata = 0u;
    if (img) {
        for (uint32_t i = 0u; i < img->entry_count; ++i) {
            const PVR_FW_LAYOUT_ENTRY *e = &img->entries[i];
            switch ((PVR_FW_SECTION_TYPE)e->type) {
            case PvrFwSecTypeCode:        code  += e->alloc_size; break;
            case PvrFwSecTypeData:        data  += e->alloc_size; break;
            case PvrFwSecTypeCorememCode: ccode += e->alloc_size; break;
            case PvrFwSecTypeCorememData: cdata += e->alloc_size; break;
            default: break;
            }
        }
    }
    if (out_code_size) *out_code_size = code;
    if (out_data_size) *out_data_size = data;
    if (out_core_code_size) *out_core_code_size = ccode;
    if (out_core_data_size) *out_core_data_size = cdata;
}

static bool ResolveElfSegmentDst(
    const PVR_FW_IMAGE *img,
    uint32_t vaddr,
    uint32_t memsz,
    uint8_t *code_buf,
    uint32_t code_size,
    uint8_t *data_buf,
    uint32_t data_size,
    uint8_t *core_code_buf,
    uint32_t core_code_size,
    uint8_t *core_data_buf,
    uint32_t core_data_size,
    uint8_t **out_dst)
{
    if (!img || !out_dst || memsz == 0u) return false;
    if (vaddr > 0xFFFFFFFFu - memsz) return false;
    const uint32_t end_addr = vaddr + memsz;

    for (uint32_t i = 0u; i < img->entry_count; ++i) {
        const PVR_FW_LAYOUT_ENTRY *e = &img->entries[i];
        const uint32_t estart = e->base_addr;
        const uint32_t eend = estart + e->alloc_size;

        if (vaddr >= estart && end_addr <= eend) {
            uint8_t *base = (uint8_t *)0;
            uint32_t cap = 0u;
            switch ((PVR_FW_SECTION_TYPE)e->type) {
            case PvrFwSecTypeCode:        base = code_buf;      cap = code_size;      break;
            case PvrFwSecTypeData:        base = data_buf;      cap = data_size;      break;
            case PvrFwSecTypeCorememCode: base = core_code_buf; cap = core_code_size; break;
            case PvrFwSecTypeCorememData: base = core_data_buf; cap = core_data_size; break;
            default: return false;
            }
            const uint32_t rel = (vaddr - estart) + e->alloc_offset;
            if (!base) {
                *out_dst = (uint8_t *)0;
                return true;
            }
            if (rel > cap || memsz > cap - rel) return false;
            *out_dst = base + rel;
            return true;
        }
    }
    return false;
}

bool PvrFwLoadElfSegments(
    const PVR_FW_IMAGE *img,
    const uint8_t *raw_bytes,
    size_t raw_size,
    uint8_t *code_buf,
    uint32_t code_size,
    uint8_t *data_buf,
    uint32_t data_size,
    uint8_t *core_code_buf,
    uint32_t core_code_size,
    uint8_t *core_data_buf,
    uint32_t core_data_size)
{
    if (!img || !img->valid || !raw_bytes || raw_size < sizeof(PVR_ELF32_HDR)) return false;

    const uint8_t *raw = raw_bytes;
    /* Validate ELF32 little-endian magic (\x7FELF, class=1, data=1) */
    if (raw[0] != 0x7Fu || raw[1] != 'E' || raw[2] != 'L' || raw[3] != 'F' ||
        raw[4] != 1u || raw[5] != 1u) {
        return false;
    }

    const uint32_t phoff = RdU32Le(raw + 28u);
    const uint16_t phentsize = RdU16Le(raw + 42u);
    const uint16_t phnum = RdU16Le(raw + 44u);
    if (phentsize < 32u || phnum == 0u || phnum > 64u) return false;
    if ((size_t)phoff > raw_size || (size_t)phnum * phentsize > raw_size - phoff) {
        return false;
    }

    for (uint32_t i = 0u; i < phnum; ++i) {
        const uint8_t *ph = raw + phoff + (size_t)i * phentsize;
        const uint32_t p_type   = RdU32Le(ph + 0u);
        const uint32_t p_offset = RdU32Le(ph + 4u);
        const uint32_t p_vaddr  = RdU32Le(ph + 8u);
        const uint32_t p_filesz = RdU32Le(ph + 16u);
        const uint32_t p_memsz  = RdU32Le(ph + 20u);

        if (p_type != PVR_ELF_PT_LOAD || p_memsz == 0u) continue;
        if (p_filesz > p_memsz) return false;
        if ((size_t)p_offset > raw_size || (size_t)p_filesz > raw_size - p_offset) {
            return false;
        }

        uint8_t *dst = (uint8_t *)0;
        if (!ResolveElfSegmentDst(img, p_vaddr, p_memsz,
                                  code_buf, code_size, data_buf, data_size,
                                  core_code_buf, core_code_size, core_data_buf, core_data_size,
                                  &dst)) {
            return false;
        }
        if (dst) {
            if (p_filesz > 0u) CopyBytes(dst, raw + p_offset, p_filesz);
            if (p_memsz > p_filesz) ZeroBytes(dst + p_filesz, p_memsz - p_filesz);
        }
    }
    return true;
}

bool PvrMipsFillBootData(
    PVR_MIPS_BOOT_DATA *boot_data,
    uint64_t stack_phys_addr,
    uint64_t gpu_reg_phys_base,
    const uint64_t pt_phys_pages[PVR_MIPS_PT_MAX_PAGES])
{
    if (!boot_data || !pt_phys_pages || stack_phys_addr == 0ULL || gpu_reg_phys_base == 0ULL) {
        return false;
    }
    ZeroBytes(boot_data, sizeof(*boot_data));
    boot_data->stack_phys_addr = stack_phys_addr;
    boot_data->reg_base = gpu_reg_phys_base;
    for (uint32_t i = 0u; i < PVR_MIPS_PT_MAX_PAGES; ++i) {
        if (pt_phys_pages[i] == 0ULL || (pt_phys_pages[i] & (PVR_MIPS_PAGE_SIZE - 1u)) != 0ULL) {
            return false;
        }
        boot_data->pt_phys_addr[i] = pt_phys_pages[i];
    }
    boot_data->pt_log2_page_size = PVR_MIPS_PAGE_SHIFT;
    boot_data->pt_num_pages = PVR_MIPS_PT_MAX_PAGES;
    return true;
}

void PvrMipsInitOsInit(
    PVR_FWIF_OSINIT *osinit,
    uint32_t kccb_ctrl_fw,
    uint32_t kccb_ring_fw,
    uint32_t kccb_rtn_fw,
    uint32_t fwccb_ctrl_fw,
    uint32_t fwccb_ring_fw,
    uint32_t hwr_info_fw,
    uint32_t osdata_fw)
{
    if (!osinit) return;
    ZeroBytes(osinit, sizeof(*osinit));
    osinit->kernel_ccbctl_fw_addr = kccb_ctrl_fw;
    osinit->kernel_ccb_fw_addr = kccb_ring_fw;
    osinit->kernel_ccb_rtn_slots_fw_addr = kccb_rtn_fw;
    osinit->firmware_ccbctl_fw_addr = fwccb_ctrl_fw;
    osinit->firmware_ccb_fw_addr = fwccb_ring_fw;
    osinit->hwr_info_buf_ctl_fw_addr = hwr_info_fw;
    osinit->fw_os_data_fw_addr = osdata_fw;
    osinit->rogue_comp_checks.hw_bvnc.layout_version = PVR_FWIF_COMPCHECKS_LAYOUT_VERSION;
    osinit->rogue_comp_checks.fw_bvnc.layout_version = PVR_FWIF_COMPCHECKS_LAYOUT_VERSION;
}

void PvrMipsInitSysInit(
    PVR_FWIF_SYSINIT *sysinit,
    uint64_t fault_phys_addr,
    uint32_t runtime_cfg_fw,
    uint32_t trace_buf_ctl_fw,
    uint32_t sysdata_fw,
    uint32_t gpu_util_fwcb_fw,
    uint32_t coremem_data_fw,
    uint32_t core_clock_hz)
{
    if (!sysinit) return;
    ZeroBytes(sysinit, sizeof(*sysinit));
    sysinit->fault_phys_addr = fault_phys_addr;
    sysinit->pds_exec_base = PVR_ROGUE_PDSCODEDATA_HEAP_BASE;
    sysinit->usc_exec_base = PVR_ROGUE_USCCODE_HEAP_BASE;
    sysinit->coremem_data_store.fw_addr = coremem_data_fw;
    sysinit->runtime_cfg_fw_addr = runtime_cfg_fw;
    sysinit->trace_buf_ctl_fw_addr = trace_buf_ctl_fw;
    sysinit->fw_sys_data_fw_addr = sysdata_fw;
    sysinit->gpu_util_fw_cb_ctl_fw_addr = gpu_util_fwcb_fw;
    sysinit->initial_core_clock_speed = core_clock_hz;
    sysinit->active_pm_latency_ms = 0u;
    sysinit->firmware_started = 0u;
    sysinit->marker_val = 1u;
}

void PvrMipsBuildHealthCheckCmd(void *cmd_slot, uint32_t slot_bytes)
{
    if (!cmd_slot || slot_bytes < 8u) return;
    ZeroBytes(cmd_slot, slot_bytes);
    uint32_t *dw = (uint32_t *)cmd_slot;
    dw[0] = PVR_KCCB_CMD_HEALTH_CHECK;
    dw[1] = 0u;
}
