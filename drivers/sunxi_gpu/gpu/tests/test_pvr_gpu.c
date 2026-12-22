/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../pvr_regs.h"
#include "../pvr_bvnc.h"
#include "../pvr_mmu.h"
#include "../pvr_fw.h"
#include "../pvr_fw_mips.h"
#include "../pvr_fwif_submit.h"
#include "../pvr_ccb.h"
#include "../sunxi_gpu_uapi.h"

/* ---------- Mock 40-bit MMU Page Allocator ---------- */
typedef struct {
    uint64_t next_pa;
    uint32_t live_pages;
    uint32_t live_meta;
    uint32_t flushes;
} MOCK_MMU_ALLOC;

static bool MockAllocPage(void *ctx, PVR_MMU_PAGE *out)
{
    MOCK_MMU_ALLOC *m = (MOCK_MMU_ALLOC *)ctx;
    void *p = calloc(1u, PVR_MMU_PAGE_SIZE);
    if (!p) return false;
    out->cpu_ptr = p;
    out->phys_addr = m->next_pa;
    m->next_pa += PVR_MMU_PAGE_SIZE;
    m->live_pages++;
    return true;
}

static void MockFreePage(void *ctx, const PVR_MMU_PAGE *page)
{
    MOCK_MMU_ALLOC *m = (MOCK_MMU_ALLOC *)ctx;
    free(page->cpu_ptr);
    assert(m->live_pages > 0u);
    m->live_pages--;
}

static void MockFlushPage(void *ctx, const PVR_MMU_PAGE *page)
{
    MOCK_MMU_ALLOC *m = (MOCK_MMU_ALLOC *)ctx;
    (void)page;
    m->flushes++;
}

static void *MockAllocMeta(void *ctx, size_t bytes)
{
    MOCK_MMU_ALLOC *m = (MOCK_MMU_ALLOC *)ctx;
    void *p = calloc(1u, bytes);
    if (p) m->live_meta++;
    return p;
}

static void MockFreeMeta(void *ctx, void *ptr)
{
    MOCK_MMU_ALLOC *m = (MOCK_MMU_ALLOC *)ctx;
    free(ptr);
    assert(m->live_meta > 0u);
    m->live_meta--;
}

static void TestRegBoundsAndBvnc(void)
{
    const uint32_t a733_len = 0x8FFFFu; /* Exact DT length from sun60iw2p1.dtsi */
    assert(PvrRegOffsetFits(PVR_CR_CORE_ID, 4u, a733_len));
    assert(PvrRegOffsetFits(PVR_CR_CORE_ID_PBVNC, 8u, a733_len));
    assert(PvrRegOffsetFits(PVR_CR_MMU_CBASE_MAPPING, 8u, a733_len));
    assert(PvrRegOffsetFits(0x8FFF8u, 4u, a733_len));
    /* Missing final byte at 0x8FFFF must be rejected for 4-byte and 8-byte accesses */
    assert(!PvrRegOffsetFits(0x8FFFCu, 4u, a733_len));
    assert(!PvrRegOffsetFits(0x8FFF8u, 8u, a733_len));
    /* Unaligned access rejected */
    assert(!PvrRegOffsetFits(0x0022u, 4u, a733_len));
    assert(!PvrRegOffsetFits(0x001Cu, 8u, a733_len));

    PVR_BVNC bvnc = {0};
    assert(!PvrDecodePbvncReg(0ULL, &bvnc));
    assert(!PvrDecodePbvncReg(~0ULL, &bvnc));

    uint64_t raw = PvrPackBvnc(36u, 52u, 104u, 182u);
    assert(PvrDecodePbvncReg(raw, &bvnc));
    assert(bvnc.b == 36u && bvnc.v == 52u && bvnc.n == 104u && bvnc.c == 182u);

    PVR_CORE_PROFILE prof = {0};
    PvrResolveProfile(&bvnc, &prof);
    assert(prof.known_profile);
    assert(prof.fw_proc == PvrFwProcMips);
    assert(prof.phys_bus_width == 40u);
    assert(prof.virt_bus_width == 40u);

    char fw[64] = {0};
    assert(PvrFormatFirmwareName(&bvnc, fw, sizeof(fw)));
    assert(strcmp(fw, "rogue_36.52.104.182_v1.fw") == 0);

    /* AXE 36-bit core has BRN 63553 */
    PVR_BVNC axe = { 33u, 15u, 11u, 3u };
    PvrResolveProfile(&axe, &prof);
    assert(prof.known_profile && prof.phys_bus_width == 36u && prof.has_brn63553 == 1u);
}

static void TestMmu40Bit(void)
{
    MOCK_MMU_ALLOC mock = { 0x0000001000000000ULL, 0u, 0u, 0u };
    PVR_MMU_ALLOCATOR alloc = {
        MockAllocPage, MockFreePage, MockFlushPage, MockAllocMeta, MockFreeMeta, &mock
    };
    PVR_MMU_CONTEXT mmu;
    assert(PvrMmuInit(&mmu, &alloc));
    assert(mock.live_pages == 1u);
    assert(PvrMmuPcPhysAddr(&mmu) == 0x0000001000000000ULL);

    /* Map 4 pages spanning a 2 MiB PD boundary + high 40-bit VA */
    const uint64_t va_base = 0x00000080001FE000ULL; /* 2 pages before 2 MiB boundary */
    const uint64_t pas[4] = {
        0x0000000041000000ULL,
        0x0000000041001000ULL,
        0x0000000123456000ULL, /* > 4 GiB PA */
        0x0000000123457000ULL,
    };
    assert(PvrMmuMapRange(&mmu, va_base, pas, 4u, PVR_MMU_FLAG_READ_ONLY | PVR_MMU_FLAG_SLC_BYPASS));
    assert(mmu.mapped_pages == 4u);
    /* 1 PC + 1 PD + 2 PTs = 4 live pages */
    assert(mock.live_pages == 4u);

    for (uint32_t i = 0u; i < 4u; ++i) {
        uint64_t out_pa = 0ULL, out_pte = 0ULL;
        assert(PvrMmuLookup(&mmu, va_base + (uint64_t)i * 4096ULL + 0x123ULL, &out_pa, &out_pte));
        assert(out_pa == (pas[i] | 0x123ULL));
        assert((out_pte & PVR_MMU_PTE_VALID) != 0ULL);
        assert((out_pte & PVR_MMU_PTE_READ_ONLY) != 0ULL);
        assert((out_pte & PVR_MMU_PTE_SLC_BYPASS) != 0ULL);
    }

    /* Unmap first 2 pages -> first PT reclaimed, PD still live */
    PvrMmuUnmapRange(&mmu, va_base, 2u);
    assert(mmu.mapped_pages == 2u);
    assert(mock.live_pages == 3u);
    assert(!PvrMmuLookup(&mmu, va_base, NULL, NULL));
    assert(PvrMmuLookup(&mmu, va_base + 2u * 4096ULL, NULL, NULL));

    /* Unmap remaining 2 pages -> second PT AND PD reclaimed, only PC remains */
    PvrMmuUnmapRange(&mmu, va_base + 2u * 4096ULL, 2u);
    assert(mmu.mapped_pages == 0u);
    assert(mock.live_pages == 1u);
    assert(mock.live_meta == 0u);

    /* Reject unaligned or >= 2^40 VA/PA */
    assert(!PvrMmuMapPage(&mmu, 0x123ULL, 0x40000000ULL, 0u));
    assert(!PvrMmuMapPage(&mmu, 1ULL << 40, 0x40000000ULL, 0u));

    PvrMmuDestroy(&mmu);
    assert(mock.live_pages == 0u);
    assert(mock.live_meta == 0u);
}

static void WrLe16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void WrLe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void WrLe64(uint8_t *p, uint64_t v) { WrLe32(p, (uint32_t)v); WrLe32(p + 4, (uint32_t)(v >> 32)); }

static void TestFwParser(void)
{
    /* Synthesize a valid 16 KiB firmware container (8K payload + 4K devinfo + 4K trailer) */
    uint8_t blob[16384];
    memset(blob, 0, sizeof(blob));
    blob[0] = 0x7Fu; blob[1] = 'E'; blob[2] = 'L'; blob[3] = 'F';

    uint8_t *hdr = blob + (sizeof(blob) - PVR_FW_BLOCK_SIZE);
    WrLe32(hdr + 0u, PVR_FW_INFO_VERSION_V3);
    WrLe32(hdr + 4u, 48u);
    WrLe32(hdr + 8u, 2u);  /* 2 layout entries */
    WrLe32(hdr + 12u, 24u);
    WrLe64(hdr + 16u, PvrPackBvnc(36u, 52u, 104u, 182u));
    WrLe32(hdr + 24u, 4096u);
    WrLe32(hdr + 28u, PVR_FW_FLAG_OPEN_SOURCE);
    WrLe16(hdr + 32u, 1u);
    WrLe16(hdr + 34u, 19u);
    WrLe32(hdr + 36u, 6400000u);
    WrLe32(hdr + 40u, 4096u); /* device_info_size */

    uint8_t *e0 = hdr + 48u;
    WrLe32(e0 + 0u, PvrFwSecMipsBootCode);
    WrLe32(e0 + 4u, PvrFwSecTypeCode);
    WrLe32(e0 + 8u, 0xBFC00000u);
    WrLe32(e0 + 12u, 0x4000u);
    WrLe32(e0 + 16u, 0x2000u);
    WrLe32(e0 + 20u, 0u);

    uint8_t *e1 = hdr + 72u;
    WrLe32(e1 + 0u, PvrFwSecMipsBootData);
    WrLe32(e1 + 4u, PvrFwSecTypeData);
    WrLe32(e1 + 8u, 0xC0000000u);
    WrLe32(e1 + 12u, 0x4000u);
    WrLe32(e1 + 16u, 0x1000u);
    WrLe32(e1 + 20u, 0u);

    PVR_BVNC expected = { 36u, 52u, 104u, 182u };
    PVR_FW_IMAGE img;
    assert(PvrFwParseImage(blob, sizeof(blob), &expected, &img));
    assert(img.valid && img.processor == PvrFwProcMips && img.entry_count == 2u);
    assert(img.payload_bytes == 8192u && img.device_info_offset == 8192u);
    assert(PvrFwFindSection(&img, PvrFwSecMipsBootCode) != NULL);
    assert(PvrFwFindSection(&img, PvrFwSecMipsBootData) != NULL);
    assert(PvrFwFindSection(&img, PvrFwSecMipsStack) == NULL);

    /* BVNC mismatch must fail closed */
    PVR_BVNC wrong = { 36u, 56u, 104u, 183u };
    assert(!PvrFwParseImage(blob, sizeof(blob), &wrong, &img));

    /* Mixed META + MIPS entries must fail closed */
    WrLe32(e1 + 0u, PvrFwSecMetaCode);
    assert(!PvrFwParseImage(blob, sizeof(blob), &expected, &img));
}

static void TestCcbRingsAndUapi(void)
{
    PVR_CCB_CTRL kctrl = {0}, fctrl = {0};
    uint8_t kring[4u * PVR_CCB_CMD_SLOT_BYTES];
    uint8_t fring[4u * PVR_CCB_CMD_SLOT_BYTES];
    PVR_CCB_RING kccb, fwccb;

    assert(PvrCcbInit(&kccb, &kctrl, kring, 2u, PVR_CCB_CMD_SLOT_BYTES, 0xC0001000u, 0xC0002000u));
    assert(PvrCcbInit(&fwccb, &fctrl, fring, 2u, PVR_CCB_CMD_SLOT_BYTES, 0xC0003000u, 0xC0004000u));
    assert(PvrCcbFreeSlots(&kccb) == 3u);

    PVR_KCCB_CMD cmd;
    uint32_t slot = 99u;
    PvrKccbBuildHealthCheck(&cmd, 1u);
    assert(PvrKccbSubmit(&kccb, &cmd, &slot) && slot == 0u);
    PvrKccbBuildMmuCacheInval(&cmd, 0xC0010000u, 3u, 2u);
    assert(PvrKccbSubmit(&kccb, &cmd, &slot) && slot == 1u);
    PvrKccbBuildKick(&cmd, PVR_MTS_SCHEDULE_DM_GEOM, 0xC0020000u, 128u, 3u);
    assert(PvrKccbSubmit(&kccb, &cmd, &slot) && slot == 2u);
    /* Ring is now full (3 of 4 slots used) */
    assert(PvrCcbFreeSlots(&kccb) == 0u);
    assert(!PvrKccbSubmit(&kccb, &cmd, &slot));

    /* Simulate firmware consuming 2 slots -> wrap-around submit succeeds */
    kctrl.read_offset = 2u;
    assert(PvrCcbFreeSlots(&kccb) == 2u);
    PvrKccbBuildSlcFlushInval(&cmd, true, 4u);
    assert(PvrKccbSubmit(&kccb, &cmd, &slot) && slot == 3u);
    assert(kctrl.write_offset == 0u); /* wrapped */

    /* Bad magic command rejected */
    cmd.cmd_type = 0x12340001u;
    assert(!PvrKccbSubmit(&kccb, &cmd, &slot));

    /* Simulate FW pushing one FWCCB command */
    PVR_FWCCB_CMD fcmd = {0};
    fcmd.cmd_type = PVR_FWCCB_CMD_UPDATE_STATS;
    fcmd.status = 42u;
    memcpy(fring, &fcmd, sizeof(fcmd));
    fctrl.write_offset = 1u;

    PVR_FWCCB_CMD popped = {0};
    assert(PvrFwccbPop(&fwccb, &popped));
    assert(popped.cmd_type == PVR_FWCCB_CMD_UPDATE_STATS && popped.status == 42u);
    assert(!PvrFwccbPop(&fwccb, &popped));

    /* UAPI ABI sanity checks */
    assert(sizeof(SUNXI_GPU_ESC_HEADER) == 24u);
    assert((sizeof(SUNXI_GPU_ESC_DEV_QUERY) % 8u) == 0u);
    assert((sizeof(SUNXI_GPU_ESC_VM_MAP) % 8u) == 0u);
    assert((sizeof(SUNXI_GPU_ESC_SUBMIT) % 8u) == 0u);
}

static void TestMipsFwLoaderAndAbi(void)
{
    /* 1. Verify exact upstream v1 FWIF offsets */
    assert(sizeof(PVR_MIPS_BOOT_DATA) == 64u);
    assert(sizeof(PVR_FWIF_CONNECTION_CTL) == 16u);
    assert(sizeof(PVR_FWIF_OSINIT) == 104u);
    assert(sizeof(PVR_FWIF_SYSINIT) == 544u);
    assert(offsetof(PVR_FWIF_SYSINIT, firmware_started) == 0x160u);
    assert(offsetof(PVR_FWIF_SYSINIT, bvnc_km_feature_flags) == 0x17Cu);
    assert(offsetof(PVR_FWIF_SYSINIT, tfbc_compression_control) == 0x21Cu);

    /* 2. MIPS PTE encoding & range mapping */
    assert(PvrMipsIsSensitivePhysAddr(0x1FC00000ULL));
    assert(PvrMipsIsSensitivePhysAddr(0x1FC03000ULL));
    assert(!PvrMipsIsSensitivePhysAddr(0x1FC04000ULL));
    assert(!PvrMipsIsSensitivePhysAddr(0x40000000ULL));

    uint32_t pte = PvrMipsEncodePte(0x0000000140000000ULL, 40u, true);
    assert((pte & 0x3Fu) == ((PVR_MIPS_PTE_CACHE_UC << 3) | PVR_MIPS_PTE_DIRTY | PVR_MIPS_PTE_VALID | PVR_MIPS_PTE_GLOBAL));
    assert(((pte & PVR_MIPS_PTE_PFN_MASK_GT32) >> 6) == (0x0000000140000000ULL >> 12));

    uint32_t pt[PVR_MIPS_PT_ENTRIES];
    memset(pt, 0, sizeof(pt));
    assert(PvrMipsMapRange(pt, 0x00100000u, 0x40000000ULL, 0x2000u, 40u, true));
    assert(pt[0x100u] == PvrMipsEncodePte(0x40000000ULL, 40u, true));
    assert(pt[0x101u] == PvrMipsEncodePte(0x40001000ULL, 40u, true));
    assert(pt[0x102u] == 0u);
    /* Out-of-bounds offset must fail */
    assert(!PvrMipsMapRange(pt, PVR_MIPS_FW_HEAP_SIZE, 0x40000000ULL, 0x1000u, 40u, true));

    /* 3. ELF32 PT_LOAD segment loading + BSS zero-fill */
    uint8_t blob[16384];
    memset(blob, 0, sizeof(blob));
    blob[0] = 0x7Fu; blob[1] = 'E'; blob[2] = 'L'; blob[3] = 'F';
    blob[4] = 1u; /* ELFCLASS32 */
    blob[5] = 1u; /* ELFDATA2LSB */
    WrLe32(blob + 28u, 52u); /* e_phoff */
    WrLe16(blob + 42u, 32u); /* e_phentsize */
    WrLe16(blob + 44u, 2u);  /* e_phnum */

    /* Segment 0: code @ 0xBFC00000, filesz=8, memsz=16 */
    WrLe32(blob + 52u + 0u,  1u);          /* PT_LOAD */
    WrLe32(blob + 52u + 4u,  0x200u);      /* p_offset */
    WrLe32(blob + 52u + 8u,  0xBFC00000u); /* p_vaddr */
    WrLe32(blob + 52u + 16u, 8u);          /* p_filesz */
    WrLe32(blob + 52u + 20u, 16u);         /* p_memsz */
    for (uint32_t i = 0; i < 8u; ++i) blob[0x200u + i] = (uint8_t)(0xA0u + i);

    /* Segment 1: data @ 0xC0080010, filesz=4, memsz=12 */
    WrLe32(blob + 84u + 0u,  1u);          /* PT_LOAD */
    WrLe32(blob + 84u + 4u,  0x300u);      /* p_offset */
    WrLe32(blob + 84u + 8u,  0xC0080010u); /* p_vaddr */
    WrLe32(blob + 84u + 16u, 4u);          /* p_filesz */
    WrLe32(blob + 84u + 20u, 12u);         /* p_memsz */
    blob[0x300u] = 0x11u; blob[0x301u] = 0x22u; blob[0x302u] = 0x33u; blob[0x303u] = 0x44u;

    /* Trailer for BVNC 36.56.104.183 */
    uint8_t *hdr = blob + (sizeof(blob) - PVR_FW_BLOCK_SIZE);
    WrLe32(hdr + 0u, PVR_FW_INFO_VERSION_V3);
    WrLe32(hdr + 4u, 48u);
    WrLe32(hdr + 8u, 2u);
    WrLe32(hdr + 12u, 24u);
    WrLe64(hdr + 16u, PvrPackBvnc(36u, 56u, 104u, 183u));
    WrLe32(hdr + 24u, 4096u);
    WrLe32(hdr + 28u, PVR_FW_FLAG_OPEN_SOURCE);
    WrLe16(hdr + 32u, 1u);
    WrLe16(hdr + 34u, 25u);
    WrLe32(hdr + 36u, 6500000u);
    WrLe32(hdr + 40u, 4096u);

    uint8_t *e0 = hdr + 48u;
    WrLe32(e0 + 0u, PvrFwSecMipsBootCode);
    WrLe32(e0 + 4u, PvrFwSecTypeCode);
    WrLe32(e0 + 8u, 0xBFC00000u);
    WrLe32(e0 + 12u, 0x4000u);
    WrLe32(e0 + 16u, 0x2000u);
    WrLe32(e0 + 20u, 0x1000u); /* alloc_offset */

    uint8_t *e1 = hdr + 72u;
    WrLe32(e1 + 0u, PvrFwSecMipsPrivateData);
    WrLe32(e1 + 4u, PvrFwSecTypeData);
    WrLe32(e1 + 8u, 0xC0080000u);
    WrLe32(e1 + 12u, 0x4000u);
    WrLe32(e1 + 16u, 0x2000u);
    WrLe32(e1 + 20u, 0x0000u);

    PVR_BVNC expected = { 36u, 56u, 104u, 183u };
    PVR_FW_IMAGE img;
    assert(PvrFwParseImage(blob, sizeof(blob), &expected, &img));

    uint32_t csz = 0u, dsz = 0u, ccsz = 0u, cdsz = 0u;
    PvrFwComputeSectionSizes(&img, &csz, &dsz, &ccsz, &cdsz);
    assert(csz == 0x2000u && dsz == 0x2000u && ccsz == 0u && cdsz == 0u);

    uint8_t code_buf[0x4000];
    uint8_t data_buf[0x2000];
    memset(code_buf, 0xEE, sizeof(code_buf));
    memset(data_buf, 0xDD, sizeof(data_buf));
    assert(PvrFwLoadElfSegments(&img, blob, sizeof(blob), code_buf, sizeof(code_buf),
                                data_buf, sizeof(data_buf), NULL, 0u, NULL, 0u));
    /* Segment 0 copied to code_buf + 0x1000 and BSS zeroed */
    assert(code_buf[0x1000u] == 0xA0u && code_buf[0x1007u] == 0xA7u);
    assert(code_buf[0x1008u] == 0x00u && code_buf[0x100Fu] == 0x00u);
    /* Segment 1 copied to data_buf + 0x10 and BSS zeroed */
    assert(data_buf[0x10u] == 0x11u && data_buf[0x13u] == 0x44u);
    assert(data_buf[0x14u] == 0x00u && data_buf[0x1Bu] == 0x00u);

    /* 4. Boot data & FWIF init & HEALTH_CHECK command */
    PVR_MIPS_BOOT_DATA bd;
    uint64_t pt_pas[4] = { 0x41000000ULL, 0x41001000ULL, 0x41002000ULL, 0x41003000ULL };
    assert(PvrMipsFillBootData(&bd, 0x42000000ULL, 0x01800000ULL, pt_pas));
    assert(bd.reg_base == 0x01800000ULL && bd.pt_log2_page_size == 12u && bd.pt_num_pages == 4u);

    PVR_FWIF_OSINIT osi;
    PvrMipsInitOsInit(&osi, 0xC0100000u, 0xC0101000u, 0xC0103000u, 0xC0104000u, 0xC0105000u, 0xC0106000u, 0xC0116000u);
    assert(osi.rogue_comp_checks.hw_bvnc.layout_version == 3u);
    assert(osi.rogue_comp_checks.fw_bvnc.layout_version == 3u);

    PVR_FWIF_SYSINIT sysi;
    PvrMipsInitSysInit(&sysi, 0x43000000ULL, 0xC0120000u, 0xC0121000u, 0xC0122000u, 0xC0126000u, 0u, 420000000u);
    assert(sysi.pds_exec_base == 0xDA00000000ULL && sysi.usc_exec_base == 0xE000000000ULL);
    assert(sysi.initial_core_clock_speed == 420000000u && sysi.marker_val == 1u && sysi.firmware_started == 0u);

    uint32_t hc[32];
    PvrMipsBuildHealthCheckCmd(hc, sizeof(hc));
    assert(hc[0] == PVR_KCCB_CMD_HEALTH_CHECK && hc[1] == 0u);
}

static void TestFwifSubmitAbiAndCccb(void)
{
    /* 1. Verify exact upstream v1 FWIF struct field offsets (pvr_rogue_fwif_check.h) */
    assert(sizeof(PVR_CCB_CTRL) == 144u);
    assert(offsetof(PVR_CCB_CTRL, write_offset) == 0u);
    assert(offsetof(PVR_CCB_CTRL, read_offset) == 128u);
    assert(offsetof(PVR_CCB_CTRL, wrap_mask) == 132u);
    assert(offsetof(PVR_CCB_CTRL, cmd_size) == 136u);
    assert(offsetof(PVR_FWIF_FWMEMCONTEXT, pc_dev_paddr) == 0u);
    assert(offsetof(PVR_FWIF_FWMEMCONTEXT, page_cat_base_reg_set) == 8u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, context_state_addr) == 24u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, priority) == 32u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, dm) == 60u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, max_deadline_ms) == 104u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, fw_mem_context_fw_addr) == 136u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, server_common_context_id) == 140u);
    assert(offsetof(PVR_FWIF_FWCOMMONCONTEXT, geom_oom_disabled) == 148u);
    assert(offsetof(PVR_FWIF_HWRTDATA, hwrt_data_common_fw_addr) == 164u);
    assert(offsetof(PVR_FWIF_HWRTDATA, freelists_fw_addr) == 176u);
    assert(offsetof(PVR_FWIF_HWRTDATA, rta_ctl) == 208u);
    assert(offsetof(PVR_FWIF_HWRTDATA, tail_ptrs_dev_addr) == 240u);
    assert(offsetof(PVR_FWIF_HWRTDATA, cleanup_state) == 320u);
    assert(offsetof(PVR_FWIF_CCB_CMD_HEADER, work_est) == 16u);
    assert(offsetof(PVR_FWIF_KCCB_CMD, data) == 8u);
    assert(sizeof(PVR_FWIF_CMD_COMPUTE) == 96u);
    assert(offsetof(PVR_FWIF_CMD_COMPUTE, regs) == 8u);
    assert(offsetof(PVR_FWIF_CMD_COMPUTE, regs.cdm_ctrl_stream_base) == 40u);
    assert(offsetof(PVR_FWIF_CMD_COMPUTE, regs.cdm_context_state_base_addr) == 48u);
    assert(offsetof(PVR_FWIF_CMD_COMPUTE, flags) == 80u);
    assert(offsetof(PVR_FWIF_CMD_COMPUTE, execute_count) == 92u);
    assert(PVR_CDMCTRL_STREAM_LINK0(0x0080011000ULL) == 0x40000000u);
    assert(PVR_CDMCTRL_STREAM_LINK1(0x0080011000ULL) == 0x80011000u);
    assert(PVR_CDMCTRL_STREAM_TERMINATE == 0x80000000u);

    /* 2. Client CCB ring reset, command append, alignment, and wrap-around padding */
    PVR_FWIF_CCCB_CTL ctrl;
    uint8_t ring[4096];
    PVR_CCCB_WRITER w;
    ctrl.write_offset = 0x1234u;
    assert(PvrCccbInit(&w, &ctrl, ring, sizeof(ring)));
    assert(ctrl.write_offset == 0u && ctrl.read_offset == 0u && ctrl.dep_offset == 0u);
    assert(ctrl.wrap_mask == 4095u && w.write_offset == 0u);

    uint8_t payload[60];
    memset(payload, 0x5Au, sizeof(payload));
    assert(PvrCccbCmdSeqFits(&w, 200u));
    assert(PvrCccbAppendFence(&w, 0xC0200000u, 1u, false));
    assert(PvrCccbAppendCmd(&w, PVR_CCCB_CMD_CDM, 7u, 11u, payload, sizeof(payload)));
    assert(PvrCccbAppendUpdate(&w, 0xC0200000u, 2u));
    uint32_t woff = PvrCccbFinishSeq(&w);
    assert((woff & 15u) == 0u && woff > 0u);

    /* Wait list: one FENCE command with several UFOs. */
    {
        const uint32_t before = w.write_offset;
        const uint32_t addrs[3] = {0xC0200010u, 0xC0200014u, 0xC0200018u};
        assert(!PvrCccbAppendFences(&w, addrs, 0u, 1u, false));
        assert(PvrCccbAppendFences(&w, addrs, 3u, 1u, false));
        const PVR_FWIF_CCB_CMD_HEADER *h = (const PVR_FWIF_CCB_CMD_HEADER *)(ring + before);
        assert(h->cmd_type == PVR_CCCB_CMD_FENCE && h->cmd_size == 24u);
        const PVR_FWIF_UFO *u = (const PVR_FWIF_UFO *)(h + 1);
        assert(u[0].addr == 0xC0200010u && u[2].addr == 0xC0200018u && u[1].value == 1u);
        assert(w.write_offset == before + sizeof(*h) + 24u);
        woff = PvrCccbFinishSeq(&w);
        assert((woff & 15u) == 0u);
    }
    assert(sizeof(SUNXI_GPU_ESC_WAIT_LIST) == 8u + 8u * SUNXI_GPU_SUBMIT_MAX_WAITS);

    /* Force wrap-around near end of 4 KiB ring */
    ctrl.read_offset = woff;
    for (uint32_t i = 0; i < 40u; ++i) {
        assert(PvrCccbAppendCmd(&w, PVR_CCCB_CMD_CDM, i, i, payload, sizeof(payload)));
        uint32_t nw = PvrCccbFinishSeq(&w);
        assert((nw & 15u) == 0u && nw < sizeof(ring));
        ctrl.read_offset = nw;
    }

    /* 3. KCCB v1 builders (including expej hwrt-cleanup-accounting) */
    PVR_FWIF_KCCB_CMD kcmd;
    assert(PvrFwKccbBuildKick(&kcmd, sizeof(kcmd), 0xC0300000u, 0x100u, 0x3FFFu, 0xC0400140u));
    assert(kcmd.cmd_type == PVR_KCCB_CMD_KICK);
    assert(kcmd.data.kick.num_cleanup_ctl == 1u && kcmd.data.kick.cleanup_ctl_fw_addr[0] == 0xC0400140u);

    /* Combined GEOM+FRAG final render attaches cleanup-ctl to both; PR-only omits on FRAG */
    assert(PvrFwKccbBuildCombinedGeomFragKick(
        &kcmd, sizeof(kcmd), 0xC0300000u, 0x80u, 0x3FFFu, 0xC0300098u, 0x90u, 0x3FFFu, 0xC0400140u, false));
    assert(kcmd.cmd_type == PVR_KCCB_CMD_COMBINED_GEOM_FRAG);
    assert(kcmd.data.combined_kick.geom.num_cleanup_ctl == 1u);
    assert(kcmd.data.combined_kick.frag.num_cleanup_ctl == 1u);

    assert(PvrFwKccbBuildCombinedGeomFragKick(
        &kcmd, sizeof(kcmd), 0xC0300000u, 0x80u, 0x3FFFu, 0xC0300098u, 0x90u, 0x3FFFu, 0xC0400140u, true));
    assert(kcmd.data.combined_kick.geom.num_cleanup_ctl == 1u);
    assert(kcmd.data.combined_kick.frag.num_cleanup_ctl == 0u);

    assert(PvrFwKccbBuildMmuCache(&kcmd, sizeof(kcmd), PVR_MMU_CACHE_FLAG_ALL, 0xC0500000u, 0u));
    assert(kcmd.cmd_type == PVR_KCCB_CMD_MMUCACHE && kcmd.data.mmu_cache.cache_flags == PVR_MMU_CACHE_FLAG_ALL);

    assert(PvrFwKccbBuildCleanup(&kcmd, sizeof(kcmd), PVR_CLEANUP_HWRTDATA, 0xC0400000u));
    assert(kcmd.cmd_type == PVR_KCCB_CMD_CLEANUP && kcmd.data.cleanup.fw_addr == 0xC0400000u);

    assert(PvrFwKccbBuildPowOff(&kcmd, sizeof(kcmd), true));
    assert(kcmd.cmd_type == PVR_KCCB_CMD_POW && kcmd.data.pow.pow_type == PVR_POW_OFF_REQ && kcmd.data.pow.arg == 1u);

    /* 4. Extended UAPI struct alignment checks */
    assert((sizeof(SUNXI_GPU_ESC_FREELIST_CREATE) % 8u) == 0u);
    assert((sizeof(SUNXI_GPU_ESC_HWRT_CREATE) % 8u) == 0u);
    assert((sizeof(SUNXI_GPU_ESC_SUBMIT) % 8u) == 0u);
    assert((sizeof(SUNXI_GPU_ESC_MMU_FLUSH) % 8u) == 0u);
}

int main(void)
{
    TestRegBoundsAndBvnc();
    TestMmu40Bit();
    TestFwParser();
    TestCcbRingsAndUapi();
    TestMipsFwLoaderAndAbi();
    TestFwifSubmitAbiAndCccb();
    printf("test_pvr_gpu: ALL PASS\n");
    return 0;
}
