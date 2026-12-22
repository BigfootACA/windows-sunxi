/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../de352_planes.h"
#include "../../sunxi_gpu_features.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static DE352_PLANE_DESC MakePrimaryUi0(uint32_t w, uint32_t h, uint64_t pa)
{
    DE352_PLANE_DESC p;
    memset(&p, 0, sizeof(p));
    p.enabled = true;
    p.channel = De352ChanUi0;
    p.format = De352FmtXrgb8888;
    p.z_order = 0u;
    p.global_alpha = 255u;
    p.ignore_pixel_alpha = true;
    p.src_w = w;
    p.src_h = h;
    p.dst_w = w;
    p.dst_h = h;
    p.phys_addr[0] = pa;
    p.pitch[0] = w * 4u;
    return p;
}

static void TestSinglePrimary(void)
{
    DE352_PLANE_DESC p = MakePrimaryUi0(1920u, 1080u, 0x0000000180000000ULL);
    DE352_PLANE_PLAN plan;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));
    CHECK(plan.pipe_count == 1u);
    CHECK(plan.bld_base == DE352_BLD0_BASE);
    CHECK(plan.bld_en == ((1u << 8) | 1u));
    CHECK(plan.bld_rout_ctl == 2u); /* UI0 -> BLD0 port 2 */
    CHECK(plan.pipes[0].ovl_base == DE352_OVL_UI0_BASE);
    CHECK(!plan.pipes[0].is_vi);
    CHECK(plan.pipes[0].laddr0 == 0x80000000u);
    CHECK(plan.pipes[0].haddr0 == 0x01u);
    CHECK(plan.pipes[0].mbsize == ((1079u << 16) | 1919u));
    CHECK(plan.pipes[0].attctl == (0xFF000000u | (0x04u << 8) | (1u << 1) | 1u));
}

static void TestPrimaryPlusCursorAndClipping(void)
{
    DE352_PLANE_DESC planes[2];
    planes[0] = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);
    memset(&planes[1], 0, sizeof(planes[1]));
    planes[1].enabled = true;
    planes[1].channel = De352ChanUi1;
    planes[1].format = De352FmtArgb8888;
    planes[1].z_order = 100u;
    planes[1].global_alpha = 255u;
    planes[1].ignore_pixel_alpha = false;
    planes[1].src_w = 32u;
    planes[1].src_h = 32u;
    planes[1].dst_x = 100;
    planes[1].dst_y = 200;
    planes[1].dst_w = 32u;
    planes[1].dst_h = 32u;
    planes[1].phys_addr[0] = 0x50000000ULL;
    planes[1].pitch[0] = 64u * 4u;

    DE352_PLANE_PLAN plan;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, planes, 2u, &plan));
    CHECK(plan.pipe_count == 2u);
    CHECK(plan.bld_en == ((1u << 9) | (1u << 8) | 1u));
    CHECK(plan.bld_rout_ctl == ((3u << 4) | 2u)); /* pipe0=UI0(2), pipe1=UI1(3) */
    CHECK(plan.pipes[1].ovl_base == DE352_OVL_UI1_BASE);
    CHECK(plan.pipes[1].bld_in_coord == ((200u << 16) | 100u));
    CHECK(plan.pipes[1].bld_in_size == ((31u << 16) | 31u));
    CHECK(plan.pipes[1].attctl == (0xFF000000u | (0x00u << 8) | (2u << 1) | 1u));

    /* Negative top-left off-screen hotspot clipping */
    planes[1].dst_x = -10;
    planes[1].dst_y = -6;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, planes, 2u, &plan));
    CHECK(plan.pipe_count == 2u);
    CHECK(plan.pipes[1].bld_in_coord == 0u);
    CHECK(plan.pipes[1].bld_in_size == ((25u << 16) | 21u)); /* 22x26 visible */
    CHECK(plan.pipes[1].laddr0 == 0x50000000u + 6u * 256u + 10u * 4u);

    /* Right/bottom screen edge clipping */
    planes[1].dst_x = 1910;
    planes[1].dst_y = 1070;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, planes, 2u, &plan));
    CHECK(plan.pipe_count == 2u);
    CHECK(plan.pipes[1].bld_in_coord == ((1070u << 16) | 1910u));
    CHECK(plan.pipes[1].bld_in_size == ((9u << 16) | 9u)); /* 10x10 visible */

    /* Completely off-screen cursor is cleanly omitted leaving primary intact */
    planes[1].dst_x = 1920;
    planes[1].dst_y = 1080;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, planes, 2u, &plan));
    CHECK(plan.pipe_count == 1u);
    CHECK(plan.pipes[0].channel == De352ChanUi0);
}

static void TestFourPlaneMpoAndZOrder(void)
{
    DE352_PLANE_DESC planes[4];
    /* Intentionally unsorted z-order: UI1(30), VI0 NV12(10), UI0(0), VI1 RGB(20) */
    memset(planes, 0, sizeof(planes));

    planes[0].enabled = true;
    planes[0].channel = De352ChanUi1;
    planes[0].format = De352FmtArgb8888;
    planes[0].z_order = 30u;
    planes[0].global_alpha = 255u;
    planes[0].src_w = planes[0].dst_w = 64u;
    planes[0].src_h = planes[0].dst_h = 64u;
    planes[0].dst_x = 500;
    planes[0].dst_y = 300;
    planes[0].phys_addr[0] = 0x51000000ULL;
    planes[0].pitch[0] = 256u;

    /* VI0 NV12 video underlay/overlay with odd crop/size to verify even rounding */
    planes[1].enabled = true;
    planes[1].channel = De352ChanVi0;
    planes[1].format = De352FmtNv12;
    planes[1].z_order = 10u;
    planes[1].global_alpha = 255u;
    planes[1].ignore_pixel_alpha = true;
    planes[1].src_x = 3u;
    planes[1].src_y = 5u;
    planes[1].src_w = planes[1].dst_w = 641u;
    planes[1].src_h = planes[1].dst_h = 361u;
    planes[1].dst_x = 100;
    planes[1].dst_y = 100;
    planes[1].phys_addr[0] = 0x60000000ULL;
    planes[1].phys_addr[1] = 0x60100000ULL;
    planes[1].pitch[0] = 1280u;
    planes[1].pitch[1] = 1280u;

    planes[2] = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);

    planes[3].enabled = true;
    planes[3].channel = De352ChanVi1;
    planes[3].format = De352FmtArgb8888;
    planes[3].z_order = 20u;
    planes[3].global_alpha = 200u;
    planes[3].premultiplied = true;
    planes[3].src_w = planes[3].dst_w = 400u;
    planes[3].src_h = planes[3].dst_h = 200u;
    planes[3].dst_x = 20;
    planes[3].dst_y = 40;
    planes[3].phys_addr[0] = 0x70000000ULL;
    planes[3].pitch[0] = 400u * 4u;

    DE352_PLANE_PLAN plan;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, planes, 4u, &plan));
    CHECK(plan.pipe_count == 4u);
    CHECK(plan.pipes[0].channel == De352ChanUi0); /* z=0, port 2 */
    CHECK(plan.pipes[1].channel == De352ChanVi0); /* z=10, port 0 */
    CHECK(plan.pipes[2].channel == De352ChanVi1); /* z=20, port 1 */
    CHECK(plan.pipes[3].channel == De352ChanUi1); /* z=30, port 3 */

    CHECK(plan.bld_rout_ctl == ((3u << 12) | (1u << 8) | (0u << 4) | 2u));
    CHECK(plan.bld_premul_ctl == (1u << 2)); /* pipe 2 (VI1) is premultiplied */

    /* Verify NV12 even alignment on VI0 */
    CHECK(plan.pipes[1].is_vi);
    CHECK(plan.pipes[1].mbsize == ((359u << 16) | 639u)); /* 640x360 */
    CHECK(plan.pipes[1].laddr0 == 0x60000000u + 4u * 1280u + 2u);
    CHECK(plan.pipes[1].laddr1 == 0x60100000u + 2u * 1280u + 2u);
    CHECK(((plan.pipes[1].attctl >> 15) & 1u) == 0u); /* YUV vi_ui_sel = 0 */

    /* Verify VI1 RGB mode sets vi_ui_sel = 1 and premul bit */
    CHECK(plan.pipes[2].is_vi);
    CHECK(((plan.pipes[2].attctl >> 15) & 1u) == 1u);
    CHECK(((plan.pipes[2].attctl >> 16) & 1u) == 1u);
}

static void TestValidationErrors(void)
{
    DE352_PLANE_PLAN plan;
    DE352_PLANE_DESC p = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);

    /* YUV on UI channel must fail */
    p.format = De352FmtNv12;
    p.phys_addr[1] = 0x41000000ULL;
    p.pitch[1] = 1920u;
    CHECK(!De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));

    /* UI0 on disp1 must fail (disp1 only has UI3) */
    p = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);
    CHECK(!De352PlanPlanes(1u, 1920u, 1080u, &p, 1u, &plan));

    /* UI3 on disp1 succeeds */
    p.channel = De352ChanUi3;
    CHECK(De352PlanPlanes(1u, 1920u, 1080u, &p, 1u, &plan));
    CHECK(plan.bld_base == DE352_BLD1_BASE);
    CHECK(plan.bld_rout_ctl == 0u);

    /* Valid hardware downscale via VSU8 (1920 -> 1280) succeeds */
    p = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);
    p.dst_w = 1280u;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));
    CHECK(plan.pipes[0].scale_en);
    CHECK(!plan.pipes[0].is_asu);
    CHECK(plan.pipes[0].scaler_base == DE352_SCALER_UI0_BASE);
    CHECK(plan.pipes[0].scale_y_hstep == 0x180000u); /* 1.5x in Q20 */
    CHECK(plan.pipes[0].bld_in_size == ((1079u << 16) | 1279u));

    /* Excessive downscale (> 4x) and excessive upscale (> 8x) must fail */
    p = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);
    p.dst_w = 400u; /* 4.8x shrink > 4x */
    CHECK(!De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));
    p = MakePrimaryUi0(100u, 100u, 0x40000000ULL);
    p.dst_w = 900u; /* 9x stretch > 8x */
    CHECK(!De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));

    /* NV12 on VI0 with 2x ASU upscale + BT.709 limited CCSC */
    DE352_PLANE_DESC nv = {};
    nv.enabled = true;
    nv.channel = De352ChanVi0;
    nv.format = De352FmtNv12;
    nv.csc_mode = De352CscBt709Limited;
    nv.z_order = 1u;
    nv.global_alpha = 255u;
    nv.ignore_pixel_alpha = true;
    nv.src_w = 640u; nv.src_h = 360u;
    nv.dst_x = 100; nv.dst_y = 50; nv.dst_w = 1280u; nv.dst_h = 720u;
    nv.phys_addr[0] = 0x50000000ULL; nv.pitch[0] = 640u;
    nv.phys_addr[1] = 0x50038400ULL; nv.pitch[1] = 640u;
    CHECK(De352PlanPlanes(0u, 3840u, 2160u, &nv, 1u, &plan));
    CHECK(plan.pipes[0].is_asu);
    CHECK(plan.pipes[0].csc_en && plan.pipes[0].csc_mode == De352CscBt709Limited);
    CHECK(plan.pipes[0].csc_base == DE352_CSC_VI0_BASE);
    CHECK(plan.pipes[0].scale_en && plan.pipes[0].scale_mode == 1u);
    CHECK(plan.pipes[0].scale_y_hstep == 0x080000u); /* 0.5 in Q20 */
    CHECK(plan.pipes[0].scale_c_hstep == 0x040000u); /* 0.25 in Q20 */
    CHECK(plan.pipes[0].scale_c_vphase == 0xFC0000u); /* -0.25 in Q20 */
    CHECK(plan.pipes[0].scale_c_in_size == ((179u << 16) | 319u));
    CHECK(plan.pipes[0].bld_in_size == ((719u << 16) | 1279u));

    /* Duplicate channel must fail */
    DE352_PLANE_DESC dup[2] = {
        MakePrimaryUi0(1920u, 1080u, 0x40000000ULL),
        MakePrimaryUi0(1920u, 1080u, 0x42000000ULL)
    };
    CHECK(!De352PlanPlanes(0u, 1920u, 1080u, dup, 2u, &plan));
}

static void TestCursorConversions(void)
{
    uint32_t out[64 * 64];

    /* 1. Monochrome 4x1 cursor:
     * px0: AND=0, XOR=0 -> opaque black (0xFF000000)
     * px1: AND=0, XOR=1 -> opaque white (0xFFFFFFFF)
     * px2: AND=1, XOR=0 -> transparent  (0x00000000)
     * px3: AND=1, XOR=1 -> inverted     (0xC0FFFFFF)
     */
    const uint8_t mono[2] = { 0x30u /* 0011_0000 */, 0x50u /* 0101_0000 */ };
    CHECK(De352ConvertCursorToArgb(0u, 4u, 1u, 1u, mono, out));
    CHECK(out[0] == 0xFF000000u);
    CHECK(out[1] == 0xFFFFFFFFu);
    CHECK(out[2] == 0x00000000u);
    CHECK(out[3] == 0xC0FFFFFFu);
    CHECK(out[4] == 0x00000000u);

    /* 2. Color 32bpp ARGB */
    const uint32_t color[2] = { 0x80112233u, 0xFF445566u };
    CHECK(De352ConvertCursorToArgb(1u, 2u, 1u, 8u, (const uint8_t *)color, out));
    CHECK(out[0] == 0x80112233u);
    CHECK(out[1] == 0xFF445566u);

    /* 3. MaskedColor 32bpp */
    const uint32_t masked[3] = { 0x00112233u, 0xFF000000u, 0xFFABCDEFu };
    CHECK(De352ConvertCursorToArgb(2u, 3u, 1u, 12u, (const uint8_t *)masked, out));
    CHECK(out[0] == 0xFF112233u); /* mask=0 -> opaque */
    CHECK(out[1] == 0x00000000u); /* mask!=0, rgb=0 -> transparent */
    CHECK(out[2] == 0xC0ABCDEFu); /* mask!=0, rgb!=0 -> inverted tint */

    /* Oversized cursor rejected */
    CHECK(!De352ConvertCursorToArgb(1u, 65u, 1u, 65u * 4u, (const uint8_t *)color, out));
}

static void TestFeatureMaskDependencies(void)
{
    /* GOP-only cannot enable HW_CURSOR or HW_PLANES (requires DE352 MMIO grant) */
    uint32_t m = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_DISPLAY_ALL,
        SUNXI_GPU_FEAT_GOP_SCANOUT | SUNXI_GPU_FEAT_HW_CURSOR | SUNXI_GPU_FEAT_HW_PLANES,
        0xFFFFFFFFu,
        0xFFFFFFFFu);
    CHECK(m == SUNXI_GPU_FEAT_GOP_SCANOUT);

    /* With HDMI_MODESET, HW_CURSOR and HW_PLANES can be individually toggled via registry */
    uint32_t mCur = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_DISPLAY_ALL,
        SUNXI_GPU_FEAT_GOP_SCANOUT | SUNXI_GPU_FEAT_HDMI_DDC_HPD | SUNXI_GPU_FEAT_HDMI_MODESET |
            SUNXI_GPU_FEAT_HW_CURSOR | SUNXI_GPU_FEAT_HW_PLANES,
        0xFFFFFFFFu,
        0x0207u);
    CHECK(SunxiGpuHasFeature(mCur, SUNXI_GPU_FEAT_HW_CURSOR));
    CHECK(!SunxiGpuHasFeature(mCur, SUNXI_GPU_FEAT_HW_PLANES));

    uint32_t mLegacy = SunxiGpuResolveFeatureMask(
        SUNXI_GPU_FEAT_DISPLAY_ALL,
        SUNXI_GPU_FEAT_DISPLAY_ALL,
        0xFFFFFFFFu,
        0x0007u);
    CHECK(mLegacy == 0x0007u);
}

static void TestTfbdCompressedScanout(void)
{
    /* Verify 16x4 TFBC header size matches PowerVR FBCDC v13 & Allwinner de_tfbd.c:
     * 1920x1080: (1920/16)*(1080/4)*8 = 120*270*8 = 259200 -> ALIGN(259200, 256) = 259328 (0x3F500) */
    CHECK(De352Tfbc16x4HeaderBytes(1920u, 1080u) == 259328u);
    CHECK(De352Tfbc16x4HeaderBytes(800u, 600u) == 60160u); /* 50*150*8 = 60000 -> ALIGN 256 = 60160 */

    /* Verify channel TFBD base addresses */
    CHECK(De352ChannelTfbdBase(De352ChanVi0) == DE352_TFBD_VI0_BASE);
    CHECK(De352ChannelTfbdBase(De352ChanVi1) == DE352_TFBD_VI1_BASE);
    CHECK(De352ChannelTfbdBase(De352ChanUi0) == DE352_TFBD_UI0_BASE);
    CHECK(De352ChannelTfbdBase(De352ChanUi1) == DE352_TFBD_UI1_BASE);
    CHECK(De352ChannelTfbdBase(De352ChanUi3) == 0u);

    /* Full-screen 1920x1080 TFBC primary on UI0 above 4 GiB */
    DE352_PLANE_DESC p = MakePrimaryUi0(1920u, 1080u, 0x0000000180000000ULL);
    p.tfbc_16x4 = true;
    p.fb_width = 1920u;
    p.fb_height = 1080u;
    DE352_PLANE_PLAN plan;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));
    CHECK(plan.pipe_count == 1u);
    CHECK(plan.pipes[0].tfbd_en);
    CHECK(plan.pipes[0].tfbd_base == DE352_TFBD_UI0_BASE);
    /* ctrl: en=1, alpha_mode=1 (opaque)<<2, fmt=0x0c<<8, glb_alpha=0xFF<<24 */
    CHECK(plan.pipes[0].tfbd_ctrl == (0xFF000000u | (0x0Cu << 8) | (1u << 2) | 1u));
    CHECK(plan.pipes[0].tfbd_src_size == ((1079u << 16) | 1919u));
    CHECK(plan.pipes[0].tfbd_crop_coor == 0u);
    CHECK(plan.pipes[0].tfbd_crop_size == ((1079u << 16) | 1919u));
    CHECK(plan.pipes[0].tfbd_y_laddr == (0x80000000u + 259328u));
    CHECK(plan.pipes[0].tfbd_haddr == 0x01u);
    CHECK(plan.pipes[0].tfbd_ovl_size == ((1079u << 16) | 1919u));
    CHECK(plan.pipes[0].tfbd_ovl_coor == 0u);
    CHECK(plan.pipes[0].tfbd_fmt_seq == 0x2103u);

    /* ABGR/XBGR format sequence = 0x0123 and alpha_mode = 2 when pixel alpha enabled */
    p.format = De352FmtAbgr8888;
    p.ignore_pixel_alpha = false;
    p.src_x = 16u;
    p.src_y = 8u;
    p.src_w = p.dst_w = 800u;
    p.src_h = p.dst_h = 600u;
    p.dst_x = 100;
    p.dst_y = 50;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, &p, 1u, &plan));
    CHECK(plan.pipes[0].tfbd_en);
    CHECK(plan.pipes[0].tfbd_ctrl == (0xFF000000u | (0x0Cu << 8) | (2u << 2) | 1u));
    CHECK(plan.pipes[0].tfbd_fmt_seq == 0x0123u);
    CHECK(plan.pipes[0].tfbd_src_size == ((1079u << 16) | 1919u));
    CHECK(plan.pipes[0].tfbd_crop_coor == ((8u << 16) | 16u));
    CHECK(plan.pipes[0].tfbd_crop_size == ((599u << 16) | 799u));
    CHECK(plan.pipes[0].bld_in_coord == ((50u << 16) | 100u));

    /* Unaligned width/height rejected for TFBC 16x4 */
    DE352_PLANE_DESC bad = MakePrimaryUi0(1366u, 768u, 0x40000000ULL);
    bad.tfbc_16x4 = true;
    CHECK(!De352PlanPlanes(0u, 1366u, 768u, &bad, 1u, &plan));

    /* UI3 on disp1 has no TFBD -> must fail */
    DE352_PLANE_DESC ui3 = MakePrimaryUi0(1920u, 1080u, 0x40000000ULL);
    ui3.channel = De352ChanUi3;
    ui3.tfbc_16x4 = true;
    CHECK(!De352PlanPlanes(1u, 1920u, 1080u, &ui3, 1u, &plan));
}

static void TestTenBitHdrFormats(void)
{
    uint32_t sel = 0u, bpp = 0u;
    CHECK(De352FormatHwCode(De352FmtArgb2101010, &sel, &bpp) == 0x14u && sel == 1u && bpp == 4u);
    CHECK(De352FormatHwCode(De352FmtAbgr2101010, &sel, &bpp) == 0x16u && sel == 1u && bpp == 4u);

    DE352_PLANE_DESC hdr = MakePrimaryUi0(1920u, 1080u, 0x60000000ULL);
    hdr.format = De352FmtAbgr2101010;
    DE352_PLANE_PLAN plan;
    CHECK(De352PlanPlanes(0u, 1920u, 1080u, &hdr, 1u, &plan));
    CHECK(plan.pipe_count == 1u);
    CHECK(((plan.pipes[0].attctl >> 8) & 0x1Fu) == 0x16u);
}

int main(void)
{
    TestSinglePrimary();
    TestPrimaryPlusCursorAndClipping();
    TestFourPlaneMpoAndZOrder();
    TestValidationErrors();
    TestCursorConversions();
    TestFeatureMaskDependencies();
    TestTfbdCompressedScanout();
    TestTenBitHdrFormats();
    printf("test_de352_planes: ALL PASS\n");
    return 0;
}
