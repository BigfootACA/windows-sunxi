/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_DEINTERLACER_HW_H
#define SUNXI_DEINTERLACER_HW_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef INT32  int32_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#endif
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/*
 * Allwinner A733 (sun60iw2) de-interlacer, DI 3.x "di301": MMIO base
 * 0x05400000, 0x40000 bytes, GIC SPI 52, IOMMU master 9, DE_SYS power
 * domain. The A733 user manual (section 14.4) describes the function but
 * no register. Every register fact below is taken from the GPL Allwinner
 * BSP published by Radxa, radxa/allwinner-bsp commit
 * 65cfe558f1b1fee58e1f128378b98e3ac206500f, drivers/di/drv_div3x/
 * (sun60iw2 builds lowlevel_v3x/di301, see drv_div3x/Makefile):
 *   [R] lowlevel_v3x/di301/di301_reg.h   register layout and bit fields
 *   [C] lowlevel_v3x/di301/di301.c       programming sequence and values
 *   [L] di_client.c                      mode -> input / output slot map
 *   [A] lowlevel_v3x/di301/di301_alg.c   TNR gain control
 * Only facts (offsets, bit positions, codes, constants) are used; the code
 * is our own. Cited as [R:line].
 *
 * No IP version is documented: the version register is read and reported,
 * nothing depends on it.
 */
#define SUNXI_DEINTERLACER_MIN_MMIO_BYTES        0x11000u    /* up to the VOF line buffers */

/* Sub-block bases [C:52-56] */
#define SUNXI_DEINTERLACER_TOP_BASE              0x0000u
#define SUNXI_DEINTERLACER_MD_BASE               0x1000u
#define SUNXI_DEINTERLACER_DIT_BASE              0x2000u
#define SUNXI_DEINTERLACER_FMD_BASE              0x3000u
#define SUNXI_DEINTERLACER_TNR_BASE              0x4000u

/* TOP [R:781-837] */
#define SUNXI_DEINTERLACER_RESET                 0x0000u     /* bit 31: block reset [R:29-35] */
#define SUNXI_DEINTERLACER_FUNC_VSN              0x000Cu     /* [R:37-49] which functions exist */
#define SUNXI_DEINTERLACER_START                 0x0010u     /* bit 0 [R:51-57] */
#define SUNXI_DEINTERLACER_INT_CTL               0x0014u     /* bit 0 finish interrupt enable [R:59-65] */
#define SUNXI_DEINTERLACER_STATUS                0x0018u     /* bit 0 finish (W1C), bit 8 busy [R:67-75] */
#define SUNXI_DEINTERLACER_IP_VERSION            0x001Cu
#define SUNXI_DEINTERLACER_FUNC_EN               0x0020u     /* [R:77-86] */
#define SUNXI_DEINTERLACER_DMA_CTL               0x0024u     /* [R:88-109] */
#define SUNXI_DEINTERLACER_SIZE                  0x0030u     /* [R:131-139] */
#define SUNXI_DEINTERLACER_FMT                   0x0034u     /* [R:141-162] */
#define SUNXI_DEINTERLACER_FIELD_ORDER           0x0038u     /* bit 0 = bottom field first [R:164-170] */
#define SUNXI_DEINTERLACER_IN_F01_PITCH(p)       (0x0040u + 4u * (p))  /* [15:0] frame slot 0, [31:16] slot 1 [R:172-178] */
#define SUNXI_DEINTERLACER_IN_F2_PITCH(p)        (0x0050u + 4u * (p))
#define SUNXI_DEINTERLACER_OUT_TNR_PITCH(p)      (0x0060u + 4u * (p))
#define SUNXI_DEINTERLACER_OUT_DIT_PITCH(p)      (0x0070u + 4u * (p))
#define SUNXI_DEINTERLACER_FLAG_PITCH            0x0080u
#define SUNXI_DEINTERLACER_IN_ADDR(slot, bot)    (0x0090u + 0x20u * (slot) + 0x10u * (bot)) /* laddr[3], haddr [R:198-206] */
#define SUNXI_DEINTERLACER_OUT_TNR_ADDR          0x00F0u
#define SUNXI_DEINTERLACER_OUT_DIT_ADDR(n)       (0x0100u + 0x10u * (n))
#define SUNXI_DEINTERLACER_IN_FLAG_LADDR         0x0120u
#define SUNXI_DEINTERLACER_OUT_FLAG_LADDR        0x0124u
#define SUNXI_DEINTERLACER_FLAG_HADDR            0x0128u     /* [7:0] in, [15:8] out [R:213-220] */
#define SUNXI_DEINTERLACER_BIST_CTL              0x0140u     /* bit 4: BIST mode, opens the VOF line buffers [C:1154] */
#define SUNXI_DEINTERLACER_VOF_BUF               0x10000u    /* 4 x 0x140 bytes [R:23-27] */
#define SUNXI_DEINTERLACER_VOF_BUF_BYTES         0x500u

#define SUNXI_DEINTERLACER_RESET_BIT             (1u << 31)
#define SUNXI_DEINTERLACER_STATUS_FINISH         (1u << 0)
#define SUNXI_DEINTERLACER_STATUS_BUSY           (1u << 8)
#define SUNXI_DEINTERLACER_BIST_MODE_EN          (1u << 4)

#define SUNXI_DEINTERLACER_FUNC_DIT              (1u << 0)
#define SUNXI_DEINTERLACER_FUNC_MD               (1u << 1)
#define SUNXI_DEINTERLACER_FUNC_TNR              (1u << 2)
#define SUNXI_DEINTERLACER_FUNC_FMD              (1u << 3)

/* DMA_CTL channel gates [R:88-109] */
#define SUNXI_DEINTERLACER_DMA_C                 (1u << 0)   /* input slot 2 ("C") */
#define SUNXI_DEINTERLACER_DMA_P                 (1u << 4)   /* input slot 1 ("P") */
#define SUNXI_DEINTERLACER_DMA_DI                (1u << 8)   /* input slot 0 */
#define SUNXI_DEINTERLACER_DMA_FR                (1u << 12)  /* motion flags of the previous job, read */
#define SUNXI_DEINTERLACER_DMA_W0                (1u << 16)  /* DIT output 0 */
#define SUNXI_DEINTERLACER_DMA_W1                (1u << 20)  /* DIT output 1 */
#define SUNXI_DEINTERLACER_DMA_TNRW              (1u << 24)  /* TNR output */
#define SUNXI_DEINTERLACER_DMA_FW                (1u << 28)  /* motion flags of this job, written */
#define SUNXI_DEINTERLACER_DMA_MCLK_GATE         (1u << 31)

/* FMT codes [R:141-145] and fields */
#define SUNXI_DEINTERLACER_HWFMT_YUV420P         0u
#define SUNXI_DEINTERLACER_HWFMT_YUV420SP        1u
#define SUNXI_DEINTERLACER_HWFMT_YUV422P         2u
#define SUNXI_DEINTERLACER_HWFMT_YUV422SP        3u
#define SUNXI_DEINTERLACER_FMT_IN_SHIFT(slot)    (4u * (slot))
#define SUNXI_DEINTERLACER_FMT_TNR_SHIFT         12u
#define SUNXI_DEINTERLACER_FMT_DIT_SHIFT         16u
#define SUNXI_DEINTERLACER_FMT_UVSEQ_UV          (1u << 28)  /* 1: U first (NV12), 0: V first (NV21) */

/* MD [R:839-847] */
#define SUNXI_DEINTERLACER_MD_PARA               (SUNXI_DEINTERLACER_MD_BASE + 0x000u)
#define SUNXI_DEINTERLACER_MD_CROPH              (SUNXI_DEINTERLACER_MD_BASE + 0x024u)
#define SUNXI_DEINTERLACER_MD_CROPV              (SUNXI_DEINTERLACER_MD_BASE + 0x028u)

/* DIT [R:849-859], DIT_SETTING bits [R:309-333] */
#define SUNXI_DEINTERLACER_DIT_SETTING           (SUNXI_DEINTERLACER_DIT_BASE + 0x000u)
#define SUNXI_DEINTERLACER_DIT_CHR_PARA0         (SUNXI_DEINTERLACER_DIT_BASE + 0x004u)
#define SUNXI_DEINTERLACER_DIT_CHR_PARA1         (SUNXI_DEINTERLACER_DIT_BASE + 0x008u)
#define SUNXI_DEINTERLACER_DIT_INTRA_PARA        (SUNXI_DEINTERLACER_DIT_BASE + 0x00Cu)
#define SUNXI_DEINTERLACER_DIT_INTER_PARA        (SUNXI_DEINTERLACER_DIT_BASE + 0x010u)
#define SUNXI_DEINTERLACER_DIT_CROPH             (SUNXI_DEINTERLACER_DIT_BASE + 0x014u)
#define SUNXI_DEINTERLACER_DIT_CROPV             (SUNXI_DEINTERLACER_DIT_BASE + 0x018u)
#define SUNXI_DEINTERLACER_DIT_DEMOH             (SUNXI_DEINTERLACER_DIT_BASE + 0x01Cu)
#define SUNXI_DEINTERLACER_DIT_DEMOV             (SUNXI_DEINTERLACER_DIT_BASE + 0x020u)

#define SUNXI_DEINTERLACER_DIT_LUMA_MOTION       (1u << 0)   /* 0 weave, 1 motion adaptive */
#define SUNXI_DEINTERLACER_DIT_LUMA_BLEND        (1u << 4)
#define SUNXI_DEINTERLACER_DIT_DIAG_INTP         (1u << 5)
#define SUNXI_DEINTERLACER_DIT_DEMO_WINDOWS      (7u << 8)   /* ELA, field weave, video blend inside the demo window */
#define SUNXI_DEINTERLACER_DIT_CHROMA_MOTION     (1u << 16)
#define SUNXI_DEINTERLACER_DIT_CHROMA_BLEND      (1u << 20)
#define SUNXI_DEINTERLACER_DIT_ONE_FRAME         (1u << 24)  /* 1: one output frame (from field 2) */

/* DIT_INTER_PARA field weave (film mode) [R:376-400] */
#define SUNXI_DEINTERLACER_INTER_WEAVE_F1        (1u << 0)
#define SUNXI_DEINTERLACER_INTER_VIDEO_F1        (1u << 1)
#define SUNXI_DEINTERLACER_INTER_PHASE_F1_SHIFT  4u
#define SUNXI_DEINTERLACER_INTER_WEAVE_F2        (1u << 16)
#define SUNXI_DEINTERLACER_INTER_VIDEO_F2        (1u << 17)
#define SUNXI_DEINTERLACER_INTER_PHASE_F2_SHIFT  20u
#define SUNXI_DEINTERLACER_INTER_PHASE_MASK      3u

/* FMD [R:861-892] */
#define SUNXI_DEINTERLACER_FMD_DIFF_TH0          (SUNXI_DEINTERLACER_FMD_BASE + 0x000u)
#define SUNXI_DEINTERLACER_FMD_DIFF_TH1          (SUNXI_DEINTERLACER_FMD_BASE + 0x004u)
#define SUNXI_DEINTERLACER_FMD_DIFF_TH2          (SUNXI_DEINTERLACER_FMD_BASE + 0x008u)
#define SUNXI_DEINTERLACER_FMD_FID12             (SUNXI_DEINTERLACER_FMD_BASE + 0x00Cu)
#define SUNXI_DEINTERLACER_FMD_FID23             (SUNXI_DEINTERLACER_FMD_BASE + 0x010u)
#define SUNXI_DEINTERLACER_FOD_FID30             (SUNXI_DEINTERLACER_FMD_BASE + 0x014u)
#define SUNXI_DEINTERLACER_FOD_FID32             (SUNXI_DEINTERLACER_FMD_BASE + 0x018u)
#define SUNXI_DEINTERLACER_FOD_FID10             (SUNXI_DEINTERLACER_FMD_BASE + 0x01Cu)
#define SUNXI_DEINTERLACER_FOD_FID12             (SUNXI_DEINTERLACER_FMD_BASE + 0x020u)
#define SUNXI_DEINTERLACER_FMD_FRD02             (SUNXI_DEINTERLACER_FMD_BASE + 0x024u)
#define SUNXI_DEINTERLACER_FMD_FRD13             (SUNXI_DEINTERLACER_FMD_BASE + 0x028u)
#define SUNXI_DEINTERLACER_FMD_FEAT_TH0          (SUNXI_DEINTERLACER_FMD_BASE + 0x02Cu)
#define SUNXI_DEINTERLACER_FMD_FEAT_TH1          (SUNXI_DEINTERLACER_FMD_BASE + 0x030u)
#define SUNXI_DEINTERLACER_FMD_FEAT_TH2          (SUNXI_DEINTERLACER_FMD_BASE + 0x034u)
#define SUNXI_DEINTERLACER_FMD_MOT_TH            (SUNXI_DEINTERLACER_FMD_BASE + 0x038u)
#define SUNXI_DEINTERLACER_FMD_TEXT_TH           (SUNXI_DEINTERLACER_FMD_BASE + 0x03Cu)
#define SUNXI_DEINTERLACER_FMD_BLK_TH            (SUNXI_DEINTERLACER_FMD_BASE + 0x040u)
#define SUNXI_DEINTERLACER_FMD_ROW_TH            (SUNXI_DEINTERLACER_FMD_BASE + 0x044u)
#define SUNXI_DEINTERLACER_FMD_FIELD_HIST0       (SUNXI_DEINTERLACER_FMD_BASE + 0x048u)
#define SUNXI_DEINTERLACER_FMD_FIELD_HIST1       (SUNXI_DEINTERLACER_FMD_BASE + 0x04Cu)
#define SUNXI_DEINTERLACER_FMD_GLB               (SUNXI_DEINTERLACER_FMD_BASE + 0x050u)
#define SUNXI_DEINTERLACER_FMD_FIELD03_CUMUL     (SUNXI_DEINTERLACER_FMD_BASE + 0x054u)
#define SUNXI_DEINTERLACER_FMD_FIELD12_CUMUL     (SUNXI_DEINTERLACER_FMD_BASE + 0x058u)
#define SUNXI_DEINTERLACER_FMD_INTRAFRM_CUMUL    (SUNXI_DEINTERLACER_FMD_BASE + 0x064u)
#define SUNXI_DEINTERLACER_FMD_FIELD30_CUMUL     (SUNXI_DEINTERLACER_FMD_BASE + 0x068u)
#define SUNXI_DEINTERLACER_FMD_FIELD21_CUMUL     (SUNXI_DEINTERLACER_FMD_BASE + 0x06Cu)
#define SUNXI_DEINTERLACER_FMD_CROPH             (SUNXI_DEINTERLACER_FMD_BASE + 0x070u)
#define SUNXI_DEINTERLACER_FMD_CROPV             (SUNXI_DEINTERLACER_FMD_BASE + 0x074u)

#define SUNXI_DEINTERLACER_FMD_HIST_MASK         0x3FFFFFFFu /* 30-bit counters [R:433-447] */
#define SUNXI_DEINTERLACER_FMD_GLB_VOF_EN        (1u << 31)  /* [R:534-543] */
#define SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_SHIFT 4u
#define SUNXI_DEINTERLACER_FMD_GLB_VOF_SEL_MASK  (3u << 4)

/* TNR [R:894-923] */
#define SUNXI_DEINTERLACER_TNR_STRENGTH          (SUNXI_DEINTERLACER_TNR_BASE + 0x000u) /* [7:0] V, [15:8] U, [23:16] Y */
#define SUNXI_DEINTERLACER_TNR_DARK_TH           (SUNXI_DEINTERLACER_TNR_BASE + 0x004u)
#define SUNXI_DEINTERLACER_TNR_DARK_PROTECT      (SUNXI_DEINTERLACER_TNR_BASE + 0x008u)
#define SUNXI_DEINTERLACER_TNR_DARK_PARA_Y       (SUNXI_DEINTERLACER_TNR_BASE + 0x00Cu)
#define SUNXI_DEINTERLACER_TNR_DARK_PARA_U       (SUNXI_DEINTERLACER_TNR_BASE + 0x010u)
#define SUNXI_DEINTERLACER_TNR_DARK_PARA_V       (SUNXI_DEINTERLACER_TNR_BASE + 0x014u)
#define SUNXI_DEINTERLACER_TNR_FTH_DETECT        (SUNXI_DEINTERLACER_TNR_BASE + 0x018u)
#define SUNXI_DEINTERLACER_TNR_DT_FILTER         (SUNXI_DEINTERLACER_TNR_BASE + 0x01Cu)
#define SUNXI_DEINTERLACER_TNR_WEIGHT_LBOUND     (SUNXI_DEINTERLACER_TNR_BASE + 0x020u)
#define SUNXI_DEINTERLACER_TNR_ABN_DETECT        (SUNXI_DEINTERLACER_TNR_BASE + 0x024u)
#define SUNXI_DEINTERLACER_TNR_TH_SUM            (SUNXI_DEINTERLACER_TNR_BASE + 0x028u)
#define SUNXI_DEINTERLACER_TNR_SUM_FIRST         (SUNXI_DEINTERLACER_TNR_BASE + 0x02Cu) /* 0x2C..0x4C: nine accumulators */
#define SUNXI_DEINTERLACER_TNR_SUM_COUNT         9u
#define SUNXI_DEINTERLACER_TNR_SUM_GAIN_Y        (SUNXI_DEINTERLACER_TNR_BASE + 0x038u)
#define SUNXI_DEINTERLACER_TNR_SUM_STILL_OUT     (SUNXI_DEINTERLACER_TNR_BASE + 0x044u)
#define SUNXI_DEINTERLACER_TNR_SUM_GAIN_Y_CNT    (SUNXI_DEINTERLACER_TNR_BASE + 0x04Cu)
#define SUNXI_DEINTERLACER_TNR_TH_DARK_DTH       (SUNXI_DEINTERLACER_TNR_BASE + 0x050u)
#define SUNXI_DEINTERLACER_TNR_RANDOM_CFG        (SUNXI_DEINTERLACER_TNR_BASE + 0x054u)
#define SUNXI_DEINTERLACER_TNR_RANDOM_GEN        (SUNXI_DEINTERLACER_TNR_BASE + 0x058u)
#define SUNXI_DEINTERLACER_TNR_MD_RESULT         (SUNXI_DEINTERLACER_TNR_BASE + 0x05Cu)
#define SUNXI_DEINTERLACER_TNR_CROPH             (SUNXI_DEINTERLACER_TNR_BASE + 0x060u)
#define SUNXI_DEINTERLACER_TNR_CROPV             (SUNXI_DEINTERLACER_TNR_BASE + 0x064u)
#define SUNXI_DEINTERLACER_TNR_DEMOH             (SUNXI_DEINTERLACER_TNR_BASE + 0x068u)
#define SUNXI_DEINTERLACER_TNR_DEMOV             (SUNXI_DEINTERLACER_TNR_BASE + 0x06Cu)

/* Limits: 11-bit size fields [R:131-139], 2048 x 1280 per the user manual 14.4. */
#define SUNXI_DEINTERLACER_MIN_WIDTH             32u
#define SUNXI_DEINTERLACER_MIN_HEIGHT            32u
#define SUNXI_DEINTERLACER_MAX_WIDTH             2048u
#define SUNXI_DEINTERLACER_MAX_HEIGHT            1280u
#define SUNXI_DEINTERLACER_SIZE_ALIGN            4u          /* crop windows are 4-aligned [C:499-505] */
#define SUNXI_DEINTERLACER_PITCH_MAX             0xFFFFu     /* 16-bit pitch fields; input field pitch = 2 x line pitch */
#define SUNXI_DEINTERLACER_ADDR_LIMIT            (1ull << 40) /* 32-bit low + 8-bit high address [R:188-196] */

/*
 * Interface-level formats (the hardware code plus the chroma order).
 * YUV420P: three planes, Cb then Cr addresses (I420 and YV12 differ only
 * in where the caller's planes are). Semi-planar: two planes.
 */
typedef enum _SUNXI_DEINTERLACER_FORMAT {
    SunxiDeinterlacerFmtNone = 0,
    SunxiDeinterlacerFmtNv12 = 1,
    SunxiDeinterlacerFmtNv21 = 2,
    SunxiDeinterlacerFmtYuv420p = 3,
    SunxiDeinterlacerFmtYuv422p = 4,
} SUNXI_DEINTERLACER_FORMAT;

/* Hardware operating modes [L:276-380, di_client_check_para]. */
typedef enum _SUNXI_DEINTERLACER_HW_MODE {
    SunxiDeinterlacerHwWeave = 1,       /* current frame, one output: the two fields woven */
    SunxiDeinterlacerHwBob = 2,         /* current frame, one output: one field interpolated */
    SunxiDeinterlacerHwMotion1 = 3,     /* previous + current, one output ("30 Hz" mode) */
    SunxiDeinterlacerHwMotion2 = 4,     /* previous + current + next, two outputs ("60 Hz" mode) */
    SunxiDeinterlacerHwTnrOnly = 5,     /* previous + current, TNR output only */
} SUNXI_DEINTERLACER_HW_MODE;

typedef struct _SUNXI_DEINTERLACER_HW_SURFACE {
    uint64_t Addr[3];          /* device addresses of the planes; Addr[0] == 0: slot unused */
    uint32_t Pitch[2];         /* luma line pitch, chroma line pitch (both chroma planes) */
    uint32_t Format;           /* SUNXI_DEINTERLACER_FORMAT */
} SUNXI_DEINTERLACER_HW_SURFACE;

/* Slots of the input DMA channels [R:88-109, L]. */
#define SUNXI_DEINTERLACER_SLOT_DI   0u
#define SUNXI_DEINTERLACER_SLOT_P    1u
#define SUNXI_DEINTERLACER_SLOT_C    2u

/* One job, already validated (deinterlacer_validate.c) and mapped onto the slots. */
typedef struct _SUNXI_DEINTERLACER_HW_JOB {
    uint32_t Mode;              /* SUNXI_DEINTERLACER_HW_MODE */
    uint32_t Width;
    uint32_t Height;
    bool TopFieldFirst;
    uint32_t BaseField;         /* bob: 0 interpolate from the top field, 1 from the bottom field */
    bool Tnr;
    bool Fmd;
    uint32_t TnrStrength;       /* 0..255, Y = U = V */
    SUNXI_DEINTERLACER_HW_SURFACE In[3];  /* SUNXI_DEINTERLACER_SLOT_* */
    SUNXI_DEINTERLACER_HW_SURFACE Out[2]; /* DIT outputs 0 and 1 */
    SUNXI_DEINTERLACER_HW_SURFACE TnrOut;
    uint64_t MdIn;              /* motion flags: read (previous job), written (this job) */
    uint64_t MdOut;
    uint32_t MdPitch;
    uint32_t InterPara;         /* DIT_INTER_PARA weave bits (film mode), 0 = none */
} SUNXI_DEINTERLACER_HW_JOB;

typedef struct _SUNXI_DEINTERLACER_HW_IO {
    void *Ctx;
    uint32_t (*Read32)(void *ctx, uint32_t off);
    void (*Write32)(void *ctx, uint32_t off, uint32_t val);
    void (*StallUs)(void *ctx, uint32_t us);   /* optional */
} SUNXI_DEINTERLACER_HW_IO;

/* What the engine measured during a job [C:794-856]. */
typedef struct _SUNXI_DEINTERLACER_HW_STATS {
    uint32_t Fid12, Fid23;          /* field differences (film mode p1) */
    uint32_t FodFid30, FodFid32, FodFid10, FodFid12;  /* field order detection */
    uint32_t Frd02, Frd13;          /* same-parity field differences (film mode p2) */
    uint32_t FieldHist0, FieldHist1;/* VOF video / text histograms of the two fields */
    uint32_t Field03, Field30, Field12, Field21, IntraFrame;  /* interlace detection sums */
    uint32_t TnrSum[SUNXI_DEINTERLACER_TNR_SUM_COUNT];  /* weight Y/U/V, gain Y/U/V, still, weight-Y count, gain-Y count */
} SUNXI_DEINTERLACER_HW_STATS;

/* Motion flags: 2 bits per pixel, line pitch 32-byte aligned [L:56-92]. */
uint32_t SunxiDeinterlacerHwMdPitch(uint32_t width);
uint64_t SunxiDeinterlacerHwMdBytes(uint32_t width, uint32_t height, uint32_t mode);

uint32_t SunxiDeinterlacerHwHwFormat(uint32_t format);
uint32_t SunxiDeinterlacerHwPlanes(uint32_t format);

void SunxiDeinterlacerHwReset(const SUNXI_DEINTERLACER_HW_IO *io);
uint32_t SunxiDeinterlacerHwReadVersion(const SUNXI_DEINTERLACER_HW_IO *io);
uint32_t SunxiDeinterlacerHwReadFunctions(const SUNXI_DEINTERLACER_HW_IO *io);

/* Per-stream settings, written when the stream (or its configuration) changes [C:970-1134]. */
void SunxiDeinterlacerHwApplyFixed(const SUNXI_DEINTERLACER_HW_IO *io, const SUNXI_DEINTERLACER_HW_JOB *job);
/* Per-job settings [C:441-788]. */
void SunxiDeinterlacerHwApplyJob(const SUNXI_DEINTERLACER_HW_IO *io, const SUNXI_DEINTERLACER_HW_JOB *job);
/* Finish interrupt on, start. */
void SunxiDeinterlacerHwStart(const SUNXI_DEINTERLACER_HW_IO *io);
/* Acknowledge: the finish bit if it was set (W1C) [C:1198-1210]. */
uint32_t SunxiDeinterlacerHwAckIrq(const SUNXI_DEINTERLACER_HW_IO *io);
bool SunxiDeinterlacerHwBusy(const SUNXI_DEINTERLACER_HW_IO *io);
/* Interrupt off, finish cleared, block reset. */
void SunxiDeinterlacerHwQuiesce(const SUNXI_DEINTERLACER_HW_IO *io);
void SunxiDeinterlacerHwReadStats(const SUNXI_DEINTERLACER_HW_IO *io, SUNXI_DEINTERLACER_HW_STATS *stats);

/* VOF line buffers of a "60 Hz" stream, kept across other streams' jobs [C:1136-1182]. */
void SunxiDeinterlacerHwSaveVof(const SUNXI_DEINTERLACER_HW_IO *io, uint32_t *buf /* SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4 */, uint32_t *sel);
void SunxiDeinterlacerHwRestoreVof(const SUNXI_DEINTERLACER_HW_IO *io, const uint32_t *buf, uint32_t sel);

/* TNR gain levels [A:2025-2035]: upper and lower bound of the adaptive gain. */
typedef enum _SUNXI_DEINTERLACER_TNR_LEVEL {
    SunxiDeinterlacerTnrHigh = 0,
    SunxiDeinterlacerTnrMiddle = 1,
    SunxiDeinterlacerTnrLow = 2,
} SUNXI_DEINTERLACER_TNR_LEVEL;
void SunxiDeinterlacerHwTnrBounds(uint32_t level, uint32_t *low, uint32_t *high);
/*
 * Next adaptive TNR gain from the statistics of the last job [A:1802-1860]:
 * the measured noise (gain-Y sum per counted pixel, relative to what the
 * current gain predicts) times the still share of the frame, averaged into
 * the gain with weight 1/32 and kept within the level's bounds. A scene
 * change (not detected in phase A) jumps to the upper bound.
 */
uint32_t SunxiDeinterlacerHwTnrNextGain(const SUNXI_DEINTERLACER_HW_STATS *stats, uint32_t gain,
                              uint32_t width, uint32_t height, uint32_t level);

#endif
