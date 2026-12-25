#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
#include "../dod/edid.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Shared KMD <-> UMD (Mesa pvr / sunxi_gpu_umd) WDDM Escape ABI.
 * All structures are fixed-width, naturally aligned, and versioned so both
 * 64-bit ARM64 kernel and user-mode Vulkan/D3D12/OpenGL drivers share one ABI.
 */
#define SUNXI_GPU_UAPI_MAGIC          0x53584750u /* 'SXGP' */
#define SUNXI_GPU_UAPI_VERSION        1u

typedef enum {
    SunxiGpuEscDevQuery       = 1,
    SunxiGpuEscBoCreate       = 2,
    SunxiGpuEscBoDestroy      = 3,
    SunxiGpuEscVmCreate       = 4,
    SunxiGpuEscVmDestroy      = 5,
    SunxiGpuEscVmMap          = 6,
    SunxiGpuEscVmUnmap        = 7,
    SunxiGpuEscCtxCreate      = 8,
    SunxiGpuEscCtxDestroy     = 9,
    SunxiGpuEscFreeListCreate = 10,
    SunxiGpuEscHwrtCreate     = 11,
    SunxiGpuEscSubmit         = 12,
    SunxiGpuEscFenceQuery         = 13,
    SunxiGpuEscNopPing            = 14,
    SunxiGpuEscDisplayPlanesQuery = 15,
    SunxiGpuEscDisplayPlanesCommit = 16,
    SunxiGpuEscFreeListDestroy    = 17,
    SunxiGpuEscHwrtDestroy        = 18,
    SunxiGpuEscMmuFlush           = 19,
    SunxiGpuEscBoCpuMap           = 20,
    SunxiGpuEscBoCpuUnmap         = 21,
    /* 22, 23: SUNXI_WDDM_SHARE_ESC_WRITE/READ, see sunxi_wddm_alloc_priv.h */
    /*
     * Test hooks for the GPU watchdog; refused (STATUS_NOT_SUPPORTED) unless
     * the registry value Parameters\GpuDebugEscapes is 1.
     */
    SunxiGpuEscDebugStall         = 24, /* fake a job that never completes */
    SunxiGpuEscDebugRecover       = 25, /* ask the watchdog for a hard reset now */
    SunxiGpuEscResetQuery         = 26, /* hard reset statistics (always allowed) */
    SunxiGpuEscStats              = 27, /* firmware object usage (always allowed) */
    SunxiGpuEscFenceWait          = 28, /* block until a fence completes (STATUS_NOT_SUPPORTED before 1.0.0.140) */
    SunxiGpuEscBoSync             = 29, /* CPU cache maintenance of a CPU_CACHED BO (STATUS_NOT_SUPPORTED before 1.0.0.142) */
    SunxiGpuEscOrphanRelease      = 30, /* BOs of a stopped device, see below (STATUS_NOT_SUPPORTED before 1.0.0.143) */
    SunxiGpuEscAccelQuery         = 31, /* which 2D / video engines are bound (always allowed), see "Accelerators" below */
    SunxiGpuEscAccelG2d           = 32, /* one G2D operation between SUNXI_GPU_BO_FLAG_CONTIGUOUS BOs */
    SunxiGpuEscScanoutBind        = 33, /* scan a primary out of a BO, see "Direct scan-out" below (STATUS_NOT_SUPPORTED before 1.0.0.159) */
    SunxiGpuEscAccelVeH264        = 34, /* one H.264 slice decoded into SUNXI_GPU_BO_FLAG_CONTIGUOUS BOs, see "Accelerators" below */
    SunxiGpuEscBoExport           = 35, /* offer an own BO under a surface's share token (STATUS_NOT_SUPPORTED before 1.0.0.190) */
    SunxiGpuEscBoImport           = 36, /* a GPU-only alias of the BO offered under a share token, see "Shared surfaces" below */
    /* 37: SUNXI_WDDM_SHARE_ESC_QUERY (reply bits only), 38: SUNXI_WDDM_SHARE_ESC_WAITCOPY, 39: _GPUDST, 40: _GDIPAGES; see sunxi_wddm_alloc_priv.h */
    SunxiGpuEscAccelVeHevc        = 41, /* one HEVC slice segment decoded into BOs, see ACCEL_VE_HEVC below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelVeMpeg12      = 42, /* one MPEG-1/2 picture decoded into BOs, see ACCEL_VE_MPEG12 below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelVeVp8         = 43, /* one VP8 frame decoded into BOs, see ACCEL_VE_VP8 below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelVeMpeg4       = 44, /* one MPEG-4 / H.263 packet decoded into BOs, see ACCEL_VE_MPEG4 below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelVeJpeg        = 45, /* one JPEG picture decoded into a BO, see ACCEL_VE_JPEG below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelVeVp9         = 46, /* one VP9 frame decoded into BOs, see ACCEL_VE_VP9 below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelVeVc1         = 47, /* one VC-1 picture or field decoded into BOs, see ACCEL_VE_VC1 below (STATUS_NOT_SUPPORTED before it) */
    SunxiGpuEscAccelDiQuery      = 48,
    SunxiGpuEscAccelDiOpen       = 49,
    SunxiGpuEscAccelDiClose      = 50,
    SunxiGpuEscAccelDi           = 51,
    SunxiGpuEscAccelVeEncode      = 52, /* linear NV12 from a caller-owned BO */
    SunxiGpuEscDisplayWriteback   = 53, /* DE352 hardware write-back (RTWB) capture of active display */
    SunxiGpuEscDisplayQuery       = 54, /* Read-only DE352 hardware cursor & Gamma/CM live state + MMIO query */
    SunxiGpuEscDisplayExtQuery    = 55, /* Read-only extended display query: HDR10/10-bit, VRR, Dual-Display, HDCP/OPM (#23/#40/#41) */
    SunxiGpuEscDisplayAwonder     = 56, /* DE352 AWonder 1.1 post-processing control & MMIO query (#23: Deband/Sharp/SNR/CDC 17^3 LUT/FCM) */
    SunxiGpuEscVidSchStats        = 57, /* Read-only WDDM native VidSch submission statistics (#70) */
    SunxiGpuEscNodeStats          = 58, /* Read-only 6-node WDDM scheduling telemetry (#77: 3D/Compute/Copy/Dec/VP/Enc) */
    SunxiGpuEscSchedExtStats      = 59, /* Read-only WDDM 3.2 / HAGS / Native GPU Fence telemetry (#82) */
    SunxiGpuEscFwTrace            = 60, /* firmware trace read / log type, see FW_TRACE below; needs GpuDebugEscapes bit 0 */
    SunxiGpuEscFenceMap           = 61, /* map read-only SUNXI_GPU_USER_FENCE_PAGE into caller process for 0-syscall fence polling */
} SUNXI_GPU_ESC_OP;

/*
 * Shared surfaces (zero-copy). The process that creates a shareable surface
 * (a WDDM allocation with a share token: shared resources, swap-chain
 * buffers) EXPORTs the BO that holds its pixels under that token. A process
 * that created or opened the allocation may IMPORT it: it gets its own BO
 * handle on the same pages, which it maps into its own GPU address space
 * (VM_MAP) but not into its CPU address space (BO_CPU_MAP refuses it). The
 * pages live until the exporter and every importer destroyed their handles;
 * a destroyed exporter withdraws the offer. Exporting again under the same
 * token (the surface got new pages) moves the offer.
 */

/*
 * ORPHAN_RELEASE. When the device stops (driver update, restart, removal),
 * the buffers that a process has mapped stay mapped, and their memory stays
 * allocated, because the process may still be writing through the mappings.
 * Each lifetime of the device has a generation number. A process reads it
 * when it opens the adapter (generation = 0 only asks), and once nothing of
 * it touches the mappings of an earlier generation any more, it passes that
 * generation here: the kernel driver unmaps and frees them. A process that
 * never does keeps the memory until it exits.
 * With user_va (1.0.0.145; ignored before) only the buffer mapped at that
 * address in the calling process is released, whatever its generation: for
 * a mapping that the user-mode driver has given up (its munmap), while other
 * buffers of the generation are still in use.
 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t status;
    uint32_t payload_bytes;
    uint32_t reserved;
    uint32_t generation;          /* in: generation to release for the calling process; 0 = none */
    uint32_t current_generation;  /* out: generation of the running device */
    uint64_t released_bytes;      /* out */
    uint64_t orphan_bytes;        /* out: still held, all processes */
    uint64_t user_va;             /* in: 0, or the mapping to release (generation is ignored then) */
} SUNXI_GPU_ESC_ORPHAN_RELEASE;

typedef enum {
    SunxiGpuDmGeom = 1,
    SunxiGpuDmFrag = 2,
    SunxiGpuDmCdm  = 3,
    SunxiGpuDmTdm  = 4,
    SunxiGpuDmTq3d = 5,
} SUNXI_GPU_DM_TYPE;

#define SUNXI_GPU_SUBMIT_FLAG_COMBINED_GEOM_FRAG (1u << 0)
#define SUNXI_GPU_SUBMIT_FLAG_FRAG_PR            (1u << 1)
/*
 * WAIT_LIST (kernel drivers with SUNXI_GPU_DEV_CAP_WAIT_LIST, 1.0.0.347+): a
 * SUNXI_GPU_ESC_WAIT_LIST follows SUNXI_GPU_ESC_SUBMIT and precedes the
 * command payloads. The job waits on the GPU for every fence in it as well
 * as for wait_fence, so the user-mode driver need not wait on the CPU for
 * fences of other firmware queues. A kernel driver without the capability
 * would take the list for command bytes: never set the flag for it.
 */
#define SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST          (1u << 2)
#define SUNXI_GPU_SUBMIT_MAX_WAITS               8u
/*
 * BATCH (kernel drivers with SUNXI_GPU_DEV_CAP_BATCH, 1.0.0.349+): for a
 * single-queue job (not COMBINED_GEOM_FRAG), cmd_bytes holds several commands
 * of frag_bytes each, which go into the client CCB back to back behind one
 * kick; the firmware runs them in order. There is no fragment payload and
 * the job's fence signals after the last command. cmd_bytes may then be up
 * to SUNXI_GPU_SUBMIT_BATCH_MAX_BYTES.
 */
#define SUNXI_GPU_SUBMIT_FLAG_BATCH              (1u << 3)
#define SUNXI_GPU_SUBMIT_BATCH_MAX_BYTES         8192u
#define SUNXI_GPU_SUBMIT_BATCH_MAX_CMDS          16u
/*
 * WAIT_ON_FRAG (kernel drivers with SUNXI_GPU_DEV_CAP_WAIT_ON_FRAG, 1.0.0.387+):
 * for COMBINED_GEOM_FRAG, attach wait_fence and WAIT_LIST to the fragment
 * queue (alongside the geometry->fragment fence) instead of the geometry queue,
 * so geometry can overlap with prior work whose writes only fragment reads.
 */
#define SUNXI_GPU_SUBMIT_FLAG_WAIT_ON_FRAG       (1u << 4)
/*
 * GEOM_FENCE (kernel drivers with SUNXI_GPU_DEV_CAP_GEOM_FENCE, 1.0.0.692+):
 * for COMBINED_GEOM_FRAG, allocate a tracked checkpoint fence slot at
 * (signal_fence - 1) for the geometry->fragment handoff UFO so callers can
 * wait on geometry (TA) completion independently of fragment completion
 * (e.g. dynamic vertex buffer reuse while fragment is still shading).
 */
#define SUNXI_GPU_SUBMIT_FLAG_GEOM_FENCE         (1u << 5)

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t op;          /* SUNXI_GPU_ESC_OP */
    uint32_t status;      /* NTSTATUS / 0 = success */
    uint32_t payload_bytes;
    uint32_t reserved;
} SUNXI_GPU_ESC_HEADER;

/* VE2 input is a BO slice. Mapping ID zero performs a pin/layout check
 * without starting the encoder. No physical or GPU addresses cross the ABI. */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle, offset, stride, rows;
    uint32_t width, height, qp, flags;
    uint64_t mapping_id;
    uint32_t bitstream_bytes, header_bytes;
} SUNXI_GPU_ESC_VE_ENCODE;

/* 1. DEV_QUERY */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t arch;             /* 1 = PowerVR, 2 = Mali */
    uint32_t feature_mask;     /* Active SUNXI_GPU_FEAT_* bitmask */
    uint32_t power_ready;      /* 1 = verified power lease held & GPU ready */
    uint32_t fw_booted;        /* 1 = firmware booted and responding to KCCB */
    uint64_t bvnc;             /* Live packed BVNC (0 if unprobed) */
    uint32_t core_clock_hz;
    uint32_t phys_bus_width;
    uint32_t virt_bus_width;
    uint32_t slc_cache_line_bytes;
    uint32_t num_clusters;
    uint32_t cache_coherent;   /* 0 on A733 (WC non-coherent UMA) */
    char core_name[64];
    char fw_name[32];
} SUNXI_GPU_ESC_DEV_QUERY;

/* 2. BO_CREATE / BO_DESTROY */
#define SUNXI_GPU_BO_FLAG_UNCACHED    (1u << 0)
#define SUNXI_GPU_BO_FLAG_WC          (1u << 1)
#define SUNXI_GPU_BO_FLAG_BELOW_4G    (1u << 2)
/*
 * The CPU mapping is cached instead of write-combined. Reading a
 * write-combined mapping runs at about 145 MB/s on the A733, which made every
 * read-back of a 1080p frame cost 49 ms. The GPU is not cache coherent with
 * the CPUs, so the user-mode driver must call SunxiGpuEscBoSync
 *  - after the CPU wrote the buffer and before the GPU reads or writes it, and
 *  - after the GPU wrote the buffer and before the CPU reads it.
 * A kernel driver before 1.0.0.142 ignores the flag (the mapping is
 * write-combined, and BoSync is refused, which is then harmless).
 */
#define SUNXI_GPU_BO_FLAG_CPU_CACHED  (1u << 3)
/*
 * One physically contiguous run of pages (at most 64 MiB; creation fails
 * instead of falling back to scattered pages). The PowerVR never needs this,
 * it has an MMU. The G2D takes engine addresses of such BOs only (physical,
 * or the IOVA of scattered pages, see IOMMU_OK); so does a DE352 overlay
 * plane (SUNXI_GPU_ESC_PLANE_ITEM::phys_addr), and so does the Cedar video
 * engine unless SunxiGpuEscAccelQuery reports SUNXI_GPU_ACCEL_VE_FLAG_IOMMU
 * (then it takes any BO, see ACCEL_VE_H264). The BO is otherwise an
 * ordinary BO: it maps into a GPU address space and into the process alike,
 * which is what lets a decoded or converted picture be sampled without a
 * copy. BO_CREATE returns its physical address. Add BELOW_4G for the video
 * engine, whose address registers are 32 bits wide. A kernel driver that
 * does not know the flag ignores it: test SunxiGpuEscAccelQuery first.
 */
#define SUNXI_GPU_BO_FLAG_CONTIGUOUS  (1u << 4)
/*
 * With CONTIGUOUS: the BO is for an engine that translates through the
 * IOMMU (the G2D), not for the display engine, so scattered pages at one
 * IOVA run are as good and are tried first; physical runs stay for the
 * primaries the display engine scans out (zero-copy surfaces, 1.0.0.202).
 */
#define SUNXI_GPU_BO_FLAG_IOMMU_OK    (1u << 5)
/*
 * With CONTIGUOUS | BELOW_4G: below 4 GiB preferred (the spare runs are
 * there), but a run anywhere in DRAM is better than scattered pages: a
 * primary for the display engine, whose planes take 40-bit addresses
 * (1.0.0.203). The video engine does not set it (32-bit address registers).
 */
#define SUNXI_GPU_BO_FLAG_HIGH_OK     (1u << 6)
/* VidMm-backed BO: phys_addr carries the caller's SUNXI_WDDM_ALLOC_MESA_BO token. */
#define SUNXI_GPU_BO_FLAG_VIDMM_TOKEN (1u << 7)
/* Metadata: BO holds a PowerVR FBCDC v13 16x4 lossless compressed image (header + body). */
#define SUNXI_GPU_BO_FLAG_TFBC_16X4   (1u << 8)
/* Physical CONTIGUOUS | BELOW_4G run whose last byte fits a 31-bit
 * address field (MPEG-4 auxiliary state when VE uses physical addresses).
 * Incompatible with HIGH_OK, IOMMU_OK and VIDMM_TOKEN. */
#define SUNXI_GPU_BO_FLAG_BELOW_2G    (1u << 9)

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle;    /* in: a BO this process has mapped */
    uint32_t reserved;
    uint64_t offset;       /* in: bytes from the start of the BO */
    uint64_t size;         /* in: bytes; 0 = to the end of the BO */
} SUNXI_GPU_ESC_BO_SYNC;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t size_bytes;   /* in (rounded up to 4 KiB) */
    uint32_t flags;        /* in */
    uint32_t bo_handle;    /* out */
    uint64_t phys_addr;    /* out (diagnostic / kernel-internal) */
} SUNXI_GPU_ESC_BO_CREATE;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle;    /* in */
    uint32_t reserved;
} SUNXI_GPU_ESC_BO_DESTROY;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t bo_handle;    /* in */
    uint32_t reserved;
    uint64_t user_va;      /* out (process-local WC/UC VA) */
} SUNXI_GPU_ESC_BO_CPU_MAP;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t share_token;  /* in */
    uint32_t bo_handle;    /* in: the caller's own BO */
    uint32_t reserved;
} SUNXI_GPU_ESC_BO_EXPORT;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t share_token;  /* in */
    uint64_t size_bytes;   /* out */
    uint32_t bo_handle;    /* out: the caller's alias */
    uint32_t flags;        /* out: the exporter's SUNXI_GPU_BO_FLAG_* */
} SUNXI_GPU_ESC_BO_IMPORT;

/* 3. VM_CREATE / VM_DESTROY / VM_MAP / VM_UNMAP */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;    /* out */
    uint32_t reserved;
    uint64_t pc_phys_addr; /* out */
} SUNXI_GPU_ESC_VM_CREATE;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;    /* in */
    uint32_t reserved;
} SUNXI_GPU_ESC_VM_DESTROY;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;    /* in */
    uint32_t bo_handle;    /* in (ignored on unmap) */
    uint64_t gpu_va;       /* in (4 KiB aligned, < 2^40) */
    uint64_t bo_offset;    /* in (4 KiB aligned) */
    uint64_t size_bytes;   /* in (4 KiB aligned) */
    uint32_t mmu_flags;    /* in (PVR_MMU_FLAG_*) */
    uint32_t reserved;
} SUNXI_GPU_ESC_VM_MAP;

/* 4. CTX_CREATE / CTX_DESTROY */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;    /* in */
    uint32_t ctx_type;     /* in: 1=Render(GEOM+FRAG), 2=Compute(CDM), 3=Transfer(TDM), 4=TransferFrag */
    uint32_t priority;     /* in: 0=Low, 1=Normal, 2=High */
    uint32_t ctx_handle;   /* out */
} SUNXI_GPU_ESC_CTX_CREATE;

/* Extended CTX_CREATE carrying PowerVR hardware context-switch static state (same op). */
#define SUNXI_GPU_CTX_STATIC_STATE_QWORDS 23u /* 184 B = sizeof(PVR_FWIF_GEOM_REGS_CSWITCH) */
typedef struct {
    SUNXI_GPU_ESC_CTX_CREATE base;
    uint64_t callstack_addr;       /* in: VDM callstack GPU VA (Render only, 0 otherwise) */
    uint32_t static_state_bytes;   /* in: 0, 184 (Render GEOM cswitch), or 56 (Compute CDM cswitch) */
    uint32_t reserved;
    uint64_t static_state[SUNXI_GPU_CTX_STATIC_STATE_QWORDS];
} SUNXI_GPU_ESC_CTX_CREATE_EX;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t ctx_handle;   /* in */
    uint32_t reserved;
} SUNXI_GPU_ESC_CTX_DESTROY;

/* 4b. FREELIST / HWRT CREATE & DESTROY */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;         /* in */
    uint32_t init_pages;        /* in */
    uint32_t max_pages;         /* in */
    uint32_t grow_pages;        /* in */
    uint64_t base_dev_addr;     /* in (GPU VA of PB page-index BO) */
    uint32_t freelist_handle;   /* out */
    uint32_t reserved;
} SUNXI_GPU_ESC_FREELIST_CREATE;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t freelist_handle;   /* in */
    uint32_t reserved;
} SUNXI_GPU_ESC_FREELIST_DESTROY;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t vm_handle;               /* in */
    uint32_t local_freelist_handle;   /* in */
    uint32_t global_freelist_handle;  /* in */
    uint32_t max_rts;                 /* in (1 for standard RT) */
    uint32_t screen_pixel_max;        /* in */
    uint32_t tpc_stride;              /* in */
    uint64_t multi_sample_ctl;        /* in */
    uint64_t flipped_multi_sample_ctl;/* in */
    uint32_t tpc_size;                /* in */
    uint32_t te_screen;               /* in */
    uint32_t mtile_stride;            /* in */
    uint32_t teaa;                    /* in */
    uint32_t te_mtile1;               /* in */
    uint32_t te_mtile2;               /* in */
    uint32_t isp_merge_lower_x;       /* in */
    uint32_t isp_merge_lower_y;       /* in */
    uint32_t isp_merge_upper_x;       /* in */
    uint32_t isp_merge_upper_y;       /* in */
    uint32_t isp_merge_scale_x;       /* in */
    uint32_t isp_merge_scale_y;       /* in */
    uint32_t rgn_header_size;         /* in */
    uint32_t isp_mtile_size;          /* in */
    uint64_t pm_mlist_dev_addr[2];    /* in */
    uint64_t vheap_table_dev_addr;    /* in */
    uint64_t tail_ptrs_dev_addr;      /* in */
    uint64_t macrotile_array_dev_addr[2]; /* in */
    uint64_t rgn_header_dev_addr[2];  /* in */
    uint64_t rtc_dev_addr;            /* in */
    uint32_t hwrt_handle;             /* out */
    uint32_t reserved;
} SUNXI_GPU_ESC_HWRT_CREATE;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t hwrt_handle;       /* in */
    uint32_t reserved;
} SUNXI_GPU_ESC_HWRT_DESTROY;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t cache_flags;       /* in (0 = flush all pending) */
    uint32_t reserved;
} SUNXI_GPU_ESC_MMU_FLUSH;

/*
 * 5. SUBMIT / FENCE_QUERY / NOP_PING
 * Variable-length command payload follows SUNXI_GPU_ESC_SUBMIT in the Escape buffer:
 *   [SUNXI_GPU_ESC_SUBMIT][cmd_bytes of primary DM payload][frag_bytes if COMBINED_GEOM_FRAG]
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t ctx_handle;       /* in */
    uint32_t dm;               /* in: SUNXI_GPU_DM_TYPE */
    uint32_t hwrt_handle;      /* in (0 if CDM/TDM/NULL) */
    uint32_t hwrt_index;       /* in (0 or 1 for double-buffered HWRT) */
    uint32_t ext_job_ref;      /* in */
    uint32_t flags;            /* in: SUNXI_GPU_SUBMIT_FLAG_* */
    uint32_t cmd_bytes;        /* in: bytes of primary command stream following struct */
    uint32_t frag_bytes;       /* in: bytes of paired FRAG command stream (when COMBINED) */
    uint64_t wait_fence;       /* in: wait fence; out: completed_seq (when SUNXI_GPU_DEV_CAP_SUBMIT_COMPLETED) */
    uint64_t signal_fence;     /* out */
} SUNXI_GPU_ESC_SUBMIT;

typedef struct {
    uint32_t count;            /* in: used entries of fences (<= SUNXI_GPU_SUBMIT_MAX_WAITS) */
    uint32_t reserved;
    uint64_t fences[SUNXI_GPU_SUBMIT_MAX_WAITS]; /* in: signal_fence values of earlier jobs */
} SUNXI_GPU_ESC_WAIT_LIST;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t fence_seq;        /* in */
    uint64_t completed_seq;    /* out */
    uint32_t signaled;         /* out (0/1) */
    uint32_t reserved;
} SUNXI_GPU_ESC_FENCE_QUERY;

/*
 * FENCE_WAIT: like FENCE_QUERY, but sleeps in the kernel until the fence
 * completes (woken by the GPU interrupt), a hard reset starts or timeout_ms
 * passes. One call waits at most SUNXI_GPU_FENCE_WAIT_MAX_MS, because the
 * escape keeps the adapter busy for mode changes; the caller loops until
 * signaled or its own deadline. timeout_ms 0 is a plain query.
 */
#define SUNXI_GPU_FENCE_WAIT_MAX_MS 32u

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t fence_seq;        /* in */
    uint64_t completed_seq;    /* out */
    uint32_t timeout_ms;       /* in */
    uint32_t signaled;         /* out (0/1) */
} SUNXI_GPU_ESC_FENCE_WAIT;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t ping_seq;         /* in/out */
    uint32_t kccb_slot;        /* out */
    uint32_t fw_acked;         /* out */
    uint32_t reserved;
} SUNXI_GPU_ESC_NOP_PING;

/*
 * FW_TRACE (diagnostics, refused unless Parameters\GpuDebugEscapes has bit 0).
 * With set_log_type the firmware trace's log_type (Linux ROGUE_FWIF_LOG_TYPE_*:
 * bit 0 trace on, bits 1-14 groups, 0 = off) is changed at run time and the
 * firmware is told with a LOGTYPE_UPDATE command. Then up to
 * SUNXI_GPU_FW_TRACE_CHUNK dwords of trace buffer 0 from index start are
 * copied out. cr_timer is the GPU's CR_TIMER read between qpc_before and
 * qpc_after, to put firmware timestamps on the host clock.
 */
#define SUNXI_GPU_FW_TRACE_CHUNK 4096u

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t set_log_type;     /* in: 1 = apply log_type */
    uint32_t log_type;         /* in (with set_log_type) / out: current */
    uint32_t start;            /* in: first dword */
    uint32_t count;            /* in: dwords wanted (<= CHUNK) / out: copied */
    uint32_t size_dwords;      /* out: trace buffer size */
    uint32_t trace_pointer;    /* out: firmware write index */
    uint64_t cr_timer;         /* out */
    uint64_t qpc_before;       /* out */
    uint64_t qpc_after;        /* out */
    uint64_t qpc_freq;         /* out */
    uint32_t irq_count;        /* out: GPU interrupts taken since the adapter started */
    uint32_t dpc_count;        /* out: DPCs that found one pending */
    uint32_t reset_stats;      /* in: 1 = zero sub_stats after reading them */
    uint32_t reserved;
    /* out: SUBMIT escapes since the last reset: count, command bytes, then QPC
     * ticks summed for MMU flush, waiting for room/lock, building the client CCB
     * commands, the KCCB kick, and the whole submit (1.0.0.347+). */
    uint64_t sub_stats[7];
    uint32_t dvfs_changes;     /* out: core clock changes by the governor (1.0.0.348+) */
    uint32_t gpu_deci_kelvin;  /* out: last GPU temperature the governor read, 0 = none */
    uint32_t dvfs_floor_khz;   /* out: Parameters\GpuDvfsFloorKhz */
    uint32_t core_clock_hz;    /* out */
    uint32_t data[SUNXI_GPU_FW_TRACE_CHUNK];
} SUNXI_GPU_ESC_FW_TRACE;

/*
 * 5b. GPU watchdog: DEBUG_STALL / DEBUG_RECOVER / RESET_QUERY.
 * A hard reset restarts the firmware in place: jobs in flight are dropped
 * (their fences complete), every context / free list / HWRT keeps working.
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t fence_seq;        /* out (DEBUG_STALL): the fence that will never complete by itself */
    uint32_t reset_count;      /* out: hard resets since the adapter started */
    uint32_t reset_failures;   /* out: hard resets whose firmware reboot failed */
    uint32_t dropped_jobs;     /* out: jobs lost in hard resets */
    uint32_t banned_contexts;  /* out: contexts refused after repeated resets */
    uint32_t device_lost;      /* out: 1 = the watchdog gave up, restart the device */
    uint32_t job_stall_ms;     /* out: no-progress time that triggers a reset (0 = check off) */
} SUNXI_GPU_ESC_RESET_INFO;

/*
 * 5c. STATS: firmware objects in use, for all processes together. Every
 * kind has a fixed table in the KMD and every object takes whole pages of
 * the 16 MiB firmware heap; a create escape fails with
 * STATUS_INSUFFICIENT_RESOURCES once either runs out.
 * Index: 0 = memory contexts, 1 = free lists, 2 = HWRT data sets,
 * 3 = contexts (render / compute / transfer).
 */
#define SUNXI_GPU_STATS_KINDS 4u
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t in_use[SUNXI_GPU_STATS_KINDS];     /* out: objects alive now */
    uint32_t peak[SUNXI_GPU_STATS_KINDS];       /* out: most alive at once since the adapter started */
    uint32_t limit[SUNXI_GPU_STATS_KINDS];      /* out: table size */
    uint32_t table_full[SUNXI_GPU_STATS_KINDS]; /* out: creates refused because the table was full */
    uint32_t alloc_failed[SUNXI_GPU_STATS_KINDS]; /* out: creates that failed to get firmware heap or memory */
    uint32_t fw_heap_pages_used;                /* out: 4 KiB pages of the firmware heap in use */
    uint32_t fw_heap_pages_peak;                /* out */
    uint32_t fw_heap_pages_total;               /* out: pages available to objects */
    uint32_t bos;                               /* out: buffer objects alive */
    uint32_t mem_vms;                           /* out: GPU address spaces alive */
    uint32_t mem_ctxs;                          /* out */
} SUNXI_GPU_ESC_STATS;

/* 6. DE352 Multi-Plane Overlay (MPO) Query & Commit */
typedef struct {
    uint32_t enabled;
    uint32_t channel;             /* DE352_CHANNEL_ID: 0=VI0, 1=VI1, 2=UI0, 3=UI1, 4=UI3 */
    uint32_t format;              /* DE352_PIXEL_FORMAT: 0=ARGB, 1=ABGR, 2=XRGB, 3=XBGR, 4=RGB565, 5=NV12, 6=NV21, 7=YUYV */
    uint32_t z_order;
    uint32_t global_alpha;        /* 0..255 */
    uint32_t flags;               /* bit0=ignore_pixel_alpha, bit1=premultiplied */
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_w;
    uint32_t src_h;
    int32_t  dst_x;
    int32_t  dst_y;
    uint32_t dst_w;
    uint32_t dst_h;
    uint64_t phys_addr[2];
    uint32_t pitch[2];
} SUNXI_GPU_ESC_PLANE_ITEM;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t source_id;           /* in */
    uint32_t max_planes;          /* out (4 on disp0, 1 on disp1) */
    uint32_t active_overlays;     /* out */
    uint32_t hw_cursor_enabled;   /* out (0/1) */
    uint32_t hw_cursor_visible;   /* out (0/1) */
    uint32_t max_cursor_dim;      /* out (64) */
    uint32_t supported_formats;   /* out bitmask of (1u << DE352_PIXEL_FORMAT) */
    uint32_t reserved;
} SUNXI_GPU_ESC_DISPLAY_PLANES_QUERY;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t source_id;           /* in */
    uint32_t overlay_count;       /* in (0 = clear overlays, 1..3 = set overlays) */
    SUNXI_GPU_ESC_PLANE_ITEM overlays[4];
} SUNXI_GPU_ESC_DISPLAY_PLANES_COMMIT;

/*
 * 7. Accelerators: the G2D (sunxi_g2d, ACPI\RADXA910) and the Cedar video
 * engine (sunxi_cedar_ve, ACPI\RADXA900). They are separate drivers that own
 * their registers, interrupt and power; sunxi_gpu binds their kernel
 * interfaces when they arrive and lets them work on GPU BOs. The G2D takes
 * SUNXI_GPU_BO_FLAG_CONTIGUOUS BOs only. The video engine takes them too
 * and, when the query reports SUNXI_GPU_ACCEL_VE_FLAG_IOMMU, any BO of the
 * caller: the kernel maps such a BO into the IOMMU (once, kept while the BO
 * lives and the IOVA window has room) and the engine translates for that
 * slice. Either way the kernel checks every rectangle, plane and buffer
 * against its BO before it hands out an engine address: the IOMMU has one
 * page table for every master and confines nothing.
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t abi;               /* out: 1; 0 or STATUS_NOT_SUPPORTED = a kernel driver without accelerators */
    uint32_t enabled;           /* out: registry Parameters\AccelClients (bit 0 = bind the G2D, bit 1 = bind the video engine) */
    uint32_t g2d_bound;         /* out: 0/1 */
    uint32_t g2d_ip_version;    /* out */
    uint32_t g2d_caps;          /* out: SUNXI_GPU_ACCEL_G2D_CAP_* */
    uint32_t g2d_max_width;     /* out */
    uint32_t g2d_max_height;    /* out */
    uint32_t g2d_max_rot_dim;   /* out */
    uint32_t ve_bound;          /* out: 0/1 */
    uint32_t ve_ip_version;     /* out */
    uint32_t ve_codecs;         /* out: bit 0 = H.264 (ACCEL_VE_H264), bit 1 = HEVC (ACCEL_VE_HEVC), bit 2 = MPEG-1/2 (ACCEL_VE_MPEG12), bit 3 = VP8 (ACCEL_VE_VP8), bit 4 = MPEG-4 Part 2 / H.263 / Sorenson (ACCEL_VE_MPEG4), bit 5 = JPEG (ACCEL_VE_JPEG), bit 6 = VP9 Profile 0 (ACCEL_VE_VP9), bit 8 = VC-1 / WMV9 (ACCEL_VE_VC1); bits 1 and up only when this kernel driver has the escape and the video engine driver reports the codec in its interface 4 */
    uint32_t ve_max_width;      /* out */
    uint32_t ve_max_height;     /* out */
    uint32_t ve_flags;          /* out: SUNXI_GPU_ACCEL_VE_FLAG_*; 0 from a kernel driver before them (was reserved) */
    uint64_t g2d_jobs;          /* out: G2D operations completed since the adapter started */
    uint64_t g2d_failures;      /* out: refused by the checks, or failed in the engine */
    uint64_t ve_done;           /* out: completions the video engine reported */
} SUNXI_GPU_ESC_ACCEL_QUERY;

/*
 * ACCEL_VE_H264 takes any BO of the caller (scattered pages, above 4 GiB),
 * not only CONTIGUOUS | BELOW_4G ones: the video engine reaches it through
 * the IOMMU. Set when the kernel driver can map BOs into the IOMMU and the
 * video engine driver can translate (its kernel interface 3), and
 * Parameters\VeIommu is not 0.
 */
#define SUNXI_GPU_ACCEL_VE_FLAG_IOMMU      (1u << 0)

#define SUNXI_GPU_ACCEL_G2D_CAP_FILL       (1u << 0)
#define SUNXI_GPU_ACCEL_G2D_CAP_BLIT       (1u << 1)
#define SUNXI_GPU_ACCEL_G2D_CAP_ROTATE     (1u << 2)
#define SUNXI_GPU_ACCEL_G2D_CAP_BLEND      (1u << 3)
#define SUNXI_GPU_ACCEL_G2D_CAP_SCALE_CSC  (1u << 4)

/* Pixel formats (the values of SUNXI_G2D_FMT_* in sunxi_g2d/g2d_hw.h). */
#define SUNXI_GPU_ACCEL_FMT_BGRA8   1u  /* B8G8R8A8 / B8G8R8X8 in memory order */
#define SUNXI_GPU_ACCEL_FMT_RGB565  2u
#define SUNXI_GPU_ACCEL_FMT_NV12    3u  /* plane 0 = Y, plane 1 = interleaved UV at half height */
#define SUNXI_GPU_ACCEL_FMT_NV21    4u
#define SUNXI_GPU_ACCEL_FMT_YUYV    5u

typedef struct {
    uint32_t bo_handle;         /* a SUNXI_GPU_BO_FLAG_CONTIGUOUS BO */
    uint32_t format;            /* SUNXI_GPU_ACCEL_FMT_* */
    uint32_t width;             /* of the whole surface, in pixels */
    uint32_t height;
    uint32_t pitch[2];          /* bytes per row of plane 0 and of plane 1 (NV12 / NV21 only) */
    uint64_t offset[2];         /* of each plane from the start of the BO */
} SUNXI_GPU_ACCEL_SURFACE;

#define SUNXI_GPU_ACCEL_G2D_FILL       1u  /* dst rectangle = fill_argb */
#define SUNXI_GPU_ACCEL_G2D_BLIT       2u  /* src rectangle -> dst rectangle, same format, no scaling */
#define SUNXI_GPU_ACCEL_G2D_BLEND      3u  /* dst = src (blend_mode) bg; the three surfaces whole, same size and format */
#define SUNXI_GPU_ACCEL_G2D_ROTATE     4u  /* whole src -> whole dst; dst is height x width for 90 and 270 degrees */
#define SUNXI_GPU_ACCEL_G2D_SCALE_CSC  5u  /* whole src -> whole dst, any size, format conversion (e.g. NV12 -> BGRA8) */

#define SUNXI_GPU_ACCEL_G2D_FLAG_BT709 (1u << 0)  /* SCALE_CSC: BT.709 matrix instead of BT.601 */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t op;                /* in: SUNXI_GPU_ACCEL_G2D_* */
    uint32_t flags;             /* in: SUNXI_GPU_ACCEL_G2D_FLAG_* */
    SUNXI_GPU_ACCEL_SURFACE src; /* in: BLIT, BLEND, ROTATE, SCALE_CSC */
    SUNXI_GPU_ACCEL_SURFACE bg;  /* in: BLEND */
    SUNXI_GPU_ACCEL_SURFACE dst; /* in */
    uint32_t src_x;             /* in: BLIT */
    uint32_t src_y;
    uint32_t dst_x;             /* in: FILL, BLIT */
    uint32_t dst_y;
    uint32_t width;             /* in: FILL, BLIT: size of the rectangle */
    uint32_t height;
    uint32_t fill_argb;         /* in: FILL */
    uint32_t blend_mode;        /* in: BLEND: 0 src, 1 src-over, 2 dst-over, 3 src-in, 4 dst-in, 5 add */
    uint32_t alpha_mode;        /* in: BLEND: 0 pixel alpha, 1 global_alpha, 2 pixel x global */
    uint32_t global_alpha;      /* in: BLEND: 0..255 */
    uint32_t rotate_mode;       /* in: ROTATE: 0 none, 1 = 90, 2 = 180, 3 = 270 degrees, 4 flip H, 5 flip V */
    uint32_t reserved;
} SUNXI_GPU_ESC_ACCEL_G2D;

/*
 * ACCEL_VE_H264: the video engine decodes one H.264 slice from a BO into
 * BOs. The request is this structure followed at once by a
 * SUNXI_VE_SLICE_DESC (drivers/sunxi_cedar_ve/ve_hw.h: the
 * parameter sets, the slice header, the reference lists and the frame
 * slots). That structure is the video engine driver's and is not repeated
 * here; desc_abi and desc_bytes say which one the caller was built with,
 * and a kernel driver built with another answers STATUS_REVISION_MISMATCH.
 *
 * In the SUNXI_VE_SLICE_DESC of a request every address ("...Phys") is an
 * offset in bytes into the BO named for it below:
 *
 *   BitstreamPhys                bitstream_bo (a multiple of 16)
 *   PicInfoPhys                  pic_info_bo
 *   NeighborPhys                 neighbor_bo
 *   DeblockPhys, IntraPredPhys   deblock_bo, intra_pred_bo (BO 0: none)
 *   Frames[i].LumaPhys           frames[i].picture_bo
 *   Frames[i].ChromaPhys         frames[i].picture_bo
 *   Frames[i].MvColPhys          frames[i].mv_col_bo
 *
 * frames[i].picture_bo == 0 makes slot i empty, whatever the structure says.
 *
 * Which BOs: SUNXI_GPU_BO_FLAG_CONTIGUOUS | BELOW_4G ones always. With
 * SUNXI_GPU_ACCEL_VE_FLAG_IOMMU (SunxiGpuEscAccelQuery) any BO of the
 * caller, e.g. the BO of an ordinary D3D11 NV12 texture: the kernel maps
 * the whole BO at an IOVA the first time a slice names it and keeps the
 * mapping for the next slices, until the BO is destroyed or the IOVA window
 * needs the room (then the least recently used mapping that no slice is
 * running on goes, and is made again when named again). Such a slice is
 * refused, nothing started, with hdr.status STATUS_INSUFFICIENT_RESOURCES
 * (window full) or STATUS_INVALID_DEVICE_REQUEST (pages the IOMMU cannot
 * reach), or with fits 0 (the engine could not translate); contiguous BOs
 * below 4 GiB still work then. Without the flag a BO that is not contiguous
 * below 4 GiB is refused (STATUS_INVALID_DEVICE_REQUEST, or check
 * SunxiVeSliceAddressAbove4G).
 *
 * The engine wants its neighbour buffer on a 16 KiB boundary of the
 * addresses it emits (physical memory, or the IOVA when it translates),
 * which user mode cannot see: the kernel moves that one address up to the
 * next boundary, so leave 16 KiB of slack behind NeighborPhys. The
 * sizes of the work buffers: SunxiVeHwH264BufferSizes (ve_hw.c, plain C
 * that user mode can compile in). A picture is 4:2:0 in two planes with
 * rows of PicWidthInMbs * 16 bytes.
 *
 * The kernel checks the slice and that everything the engine reads or
 * writes for it lies inside the BOs, and waits for the engine. hdr.status
 * is 0 whenever the request itself was understood: a slice that was refused
 * (check, fits) or that failed in the engine (irq_status) is reported in
 * the out fields. The CPU reads what the engine wrote like any other DMA
 * write: a SUNXI_GPU_BO_FLAG_CPU_CACHED BO needs SunxiGpuEscBoSync first.
 */
#define SUNXI_GPU_ACCEL_VE_FRAMES 18u   /* SUNXI_VE_H264_MAX_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_SLICE_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_SLICE_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t pic_info_bo;       /* in */
    uint32_t neighbor_bo;       /* in */
    uint32_t deblock_bo;        /* in: 0 = none */
    uint32_t intra_pred_bo;     /* in: 0 = none */
    uint32_t reserved;
    struct {
        uint32_t picture_bo;    /* in: 0 = empty slot */
        uint32_t mv_col_bo;     /* in */
    } frames[SUNXI_GPU_ACCEL_VE_FRAMES];
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK, 0 = the slice is well formed */
    uint32_t fits;              /* out: 1 = every buffer is large enough; 0 = refused, nothing was started */
    uint32_t irq_status;        /* out: the engine's status register when it stopped */
    uint32_t decoded_mbs;       /* out: macroblocks the engine counted for the picture so far */
} SUNXI_GPU_ESC_ACCEL_VE_H264;

/*
 * ACCEL_VE_HEVC: as ACCEL_VE_H264 for one HEVC (Main or Main 10, 4:2:0) slice
 * segment. Offered when SunxiGpuEscAccelQuery reports ve_codecs bit 1. The
 * request is this structure followed at once by a SUNXI_VE_HEVC_SLICE_DESC
 * (drivers/sunxi_cedar_ve/ve_hw.h); desc_abi and desc_bytes as
 * for H.264 (SUNXI_VE_HEVC_SLICE_DESC_ABI; another one: STATUS_REVISION_MISMATCH).
 *
 * Every address of the descriptor is an offset into the BO named for it:
 *
 *   BitstreamPhys                bitstream_bo
 *   NeighborPhys                 neighbor_bo (the kernel moves it up to the next 256-byte
 *                                boundary of the engine's address: leave 256 bytes of slack)
 *   EntryPointsPhys              entry_points_bo (BO 0: none, NumEntryPoints must be 0)
 *   Frames[i].LumaPhys           frames[i].picture_bo
 *   Frames[i].ChromaPhys         frames[i].picture_bo
 *   Frames[i].MvColPhys          frames[i].mv_col_bo
 *   SecondaryLumaPhys            secondary_bo (0 when SecondaryFormat is NONE)
 *   SecondaryChromaPhys          secondary_bo
 *
 * frames[i].picture_bo == 0 makes slot i empty. Slots 0..15 are the
 * references a slice's RefPicList names, slot 16 the picture being decoded.
 * The engine takes its addresses >> 8: the bitstream, the planes, the motion
 * data and the entry point table must be on 256-byte boundaries of the
 * engine's address space, which for a BO means 256-byte aligned offsets
 * (BOs start on a page, physically or in the IOVA window). The entry point
 * table is written by user mode: NumEntryPoints entries of 4 bytes (wavefront
 * parallel processing: the byte offset of each substream) or 16 bytes
 * (tiles: offset, 0, tile start, tile end), as ve_hw.h says. Sizes of the
 * neighbour and motion data buffers: SunxiVeHwHevcBufferSizes (ve_hw_hevc.c,
 * plain C that user mode compiles in). Which BOs, the IOMMU, the checks and
 * the out fields: as ACCEL_VE_H264; decoded_ctbs counts coding tree blocks.
 */
#define SUNXI_GPU_ACCEL_VE_HEVC_FRAMES 17u  /* SUNXI_VE_HEVC_MAX_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_HEVC_SLICE_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_HEVC_SLICE_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t neighbor_bo;       /* in */
    uint32_t entry_points_bo;   /* in: 0 = none */
    uint32_t secondary_bo;      /* in: the secondary (P010) output; 0 = none */
    struct {
        uint32_t picture_bo;    /* in: 0 = empty slot */
        uint32_t mv_col_bo;     /* in */
    } frames[SUNXI_GPU_ACCEL_VE_HEVC_FRAMES];
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK, 0 = the slice is well formed */
    uint32_t fits;              /* out: 1 = every buffer is large enough; 0 = refused, nothing was started */
    uint32_t irq_status;        /* out: the H.265 block's status register when it stopped (SUNXI_VE_HEVC_STAT_*) */
    uint32_t decoded_ctbs;      /* out: coding tree blocks the engine counted for the picture so far */
} SUNXI_GPU_ESC_ACCEL_VE_HEVC;

/*
 * ACCEL_VE_MPEG12: one MPEG-1 or MPEG-2 picture (a frame, or one field),
 * all its slices in one run. Offered when ve_codecs has bit 2. The request
 * is this structure followed by a SUNXI_VE_MPEG12_DESC (ve_hw.h); desc_abi
 * SUNXI_VE_MPEG12_DESC_ABI. Offsets into the BOs named here:
 *
 *   BitstreamPhys                bitstream_bo (a multiple of 16; the slices with their start codes)
 *   Frames[i].LumaPhys           frames[i].picture_bo (i: 0 current, 1 forward, 2 backward reference)
 *   Frames[i].ChromaPhys         frames[i].picture_bo
 *
 * frames[i].picture_bo == 0 for a reference: the engine uses the current
 * frame instead (field pictures, and P pictures' backward reference). The
 * planes are on 256-byte boundaries. Which BOs, the IOMMU, the checks and
 * the out fields: as ACCEL_VE_H264.
 */
#define SUNXI_GPU_ACCEL_VE_MPEG12_FRAMES 3u  /* SUNXI_VE_MPEG_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_MPEG12_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_MPEG12_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t reserved;
    uint32_t picture_bo[SUNXI_GPU_ACCEL_VE_MPEG12_FRAMES];  /* in: current, forward, backward; 0 = none */
    uint32_t reserved2;
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK */
    uint32_t fits;              /* out */
    uint32_t irq_status;        /* out: the MPEG engine's status register (SUNXI_VE_MPEG_STAT_*) */
    uint32_t decoded_mbs;       /* out */
} SUNXI_GPU_ESC_ACCEL_VE_MPEG12;

/*
 * ACCEL_VE_VP8: one VP8 frame. Offered when ve_codecs has bit 3. The request
 * is this structure followed by a SUNXI_VE_VP8_DESC (ve_hw.h); desc_abi
 * SUNXI_VE_VP8_DESC_ABI. Offsets into the BOs named here:
 *
 *   BitstreamPhys                bitstream_bo (a multiple of 16; the frame from its frame tag on)
 *   EntropyPhys                  entropy_bo (256-aligned; SUNXI_VE_VP8_ENTROPY_BYTES of probability
 *                                table, written by user mode and updated by the engine)
 *   Frames[i].Luma/ChromaPhys    picture_bo[i] (0 current, 1 last, 2 golden, 3 altref; a reference
 *                                0 = the current frame)
 *
 * Which BOs, the IOMMU, the checks and the out fields: as ACCEL_VE_H264.
 */
#define SUNXI_GPU_ACCEL_VE_VP8_FRAMES 4u  /* SUNXI_VE_VP8_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_VP8_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_VP8_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t entropy_bo;        /* in */
    uint32_t picture_bo[SUNXI_GPU_ACCEL_VE_VP8_FRAMES];     /* in: current, last, golden, altref; 0 = none */
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK */
    uint32_t fits;              /* out */
    uint32_t irq_status;        /* out: the H.264 block's status register */
    uint32_t decoded_mbs;       /* out */
} SUNXI_GPU_ESC_ACCEL_VE_VP8;

/*
 * ACCEL_VE_MPEG4: one MPEG-4 Part 2 video packet, H.263 / Sorenson GOB, or
 * a whole VOP without resync markers. Offered when ve_codecs has bit 4. The
 * request is this structure followed by a SUNXI_VE_MPEG4_DESC (ve_hw.h);
 * desc_abi SUNXI_VE_MPEG4_DESC_ABI. Offsets into the BOs named here:
 *
 *   BitstreamPhys                bitstream_bo (a multiple of 16; the VOP from its start code on)
 *   Frames[i].Luma/ChromaPhys    picture_bo[i] (0 current, 1 forward, 2 backward; a reference 0 =
 *                                the current frame)
 *   MbInfoPhys, DcAcPhys,        aux_bo (each on a 1 KiB boundary; SunxiVeHwMpeg4AuxBytes of each;
 *   NotCodedPhys                 kept by user mode for the whole stream: P-VOPs leave state there
 *                                for the B-VOPs after them)
 *
 * The engine's aux address fields end at bit 30: with the IOMMU the BO
 * gets an IOVA (always low); without it the BO must lie below 2 GiB, or
 * the check says SunxiVeSliceAddressAbove4G. Which BOs, the IOMMU, the
 * other checks and the out fields: as ACCEL_VE_H264.
 */
#define SUNXI_GPU_ACCEL_VE_MPEG4_FRAMES 3u  /* SUNXI_VE_MPEG4_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_MPEG4_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_MPEG4_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t aux_bo;            /* in */
    uint32_t picture_bo[SUNXI_GPU_ACCEL_VE_MPEG4_FRAMES];   /* in: current, forward, backward; 0 = none */
    uint32_t reserved;
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK */
    uint32_t fits;              /* out */
    uint32_t irq_status;        /* out: the MPEG engine's status register */
    uint32_t decoded_mbs;       /* out: macroblocks decoded in this packet */
} SUNXI_GPU_ESC_ACCEL_VE_MPEG4;

/*
 * ACCEL_VE_JPEG: one baseline JPEG picture (MJPEG frame). Offered when
 * ve_codecs has bit 5. The request is this structure followed by a
 * SUNXI_VE_JPEG_DESC (ve_hw.h, with the quantiser tables and the Huffman
 * SRAM image); desc_abi SUNXI_VE_JPEG_DESC_ABI. Offsets into the BOs:
 *
 *   BitstreamPhys                bitstream_bo (a multiple of 16)
 *   Output.Luma/ChromaPhys       picture_bo (256-byte boundaries; NV12 rows of Pitch bytes,
 *                                McuRows * MCU height of luma)
 *
 * Which BOs, the IOMMU, the checks and the out fields: as ACCEL_VE_H264;
 * decoded_mbs is 0 (the engine has no counter for JPEG that is known).
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_JPEG_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_JPEG_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t picture_bo;        /* in */
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK */
    uint32_t fits;              /* out */
    uint32_t irq_status;        /* out: done / error / data request, normalised (SunxiVeHwJpegAckIrq) */
    uint32_t decoded_mbs;       /* out: 0 */
} SUNXI_GPU_ESC_ACCEL_VE_JPEG;

/*
 * ACCEL_VE_VP9: one VP9 Profile 0 frame (all its tiles in one run).
 * Offered when ve_codecs has bit 6. The request is this structure followed
 * by a SUNXI_VE_VP9_DESC (ve_hw_vp9.h); desc_abi SUNXI_VE_VP9_DESC_ABI.
 * Offsets into the BOs named here:
 *
 *   BitstreamPhys                bitstream_bo (256-byte aligned; the frame from its uncompressed header on)
 *   TablePhys                    table_bo (1 KiB aligned; tile list and probabilities written by user mode,
 *                                symbol counts and segment ids written by the engine)
 *   NeighbourPhys                neighbour_bo (1 KiB aligned; SUNXI_VE_VP9_NEIGHBOUR_BYTES of engine scratch)
 *   ColMvPhys                    col_mv_bo (1 KiB aligned; one per stream, read and written in place)
 *   Frames[i].Luma/ChromaPhys    picture_bo[i] (0 current, 1 last, 2 golden, 3 altref; 1 KiB aligned planes;
 *                                no references for key / intra-only frames)
 *
 * Which BOs, the IOMMU, the checks and the out fields: as ACCEL_VE_H264;
 * irq_status is the H.265 block's status register.
 */
#define SUNXI_GPU_ACCEL_VE_VP9_FRAMES 4u  /* SUNXI_VE_VP9_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_VP9_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_VP9_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t table_bo;          /* in */
    uint32_t neighbour_bo;      /* in */
    uint32_t col_mv_bo;         /* in */
    uint32_t picture_bo[SUNXI_GPU_ACCEL_VE_VP9_FRAMES];     /* in: current, last, golden, altref; 0 = none */
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK */
    uint32_t fits;              /* out */
    uint32_t irq_status;        /* out: the H.265 block's status register */
    uint32_t decoded_mbs;       /* out */
} SUNXI_GPU_ESC_ACCEL_VE_VP9;

/*
 * ACCEL_VE_VC1: one VC-1 / WMV9 picture, or one field of a field-coded
 * picture. Offered when ve_codecs has bit 8. The request is this structure
 * followed by a SUNXI_VE_VC1_DESC (ve_hw.h); desc_abi SUNXI_VE_VC1_DESC_ABI.
 * User mode parses the picture header and decodes the bitplanes (into the
 * aux BO); the engine starts at StartBit, the macroblock layer. Offsets
 * into the BOs named here:
 *
 *   BitstreamPhys                bitstream_bo (a multiple of 16)
 *   Frames[i].Luma/ChromaPhys    picture_bo[i] (0 current, 1 the older anchor, 2 the most recent
 *                                anchor; 1 KiB aligned planes; 0 = none)
 *   AuxPhys                      aux_bo (1 KiB aligned, SUNXI_VE_VC1_AUX_BYTES: bitplanes, DC/AC
 *                                prediction, MV info; kept for the whole stream)
 *
 * Which BOs, the IOMMU, the checks and the out fields: as ACCEL_VE_H264;
 * irq_status is the VC-1 block's status register, decoded_mbs 0.
 */
#define SUNXI_GPU_ACCEL_VE_VC1_FRAMES 3u  /* SUNXI_VE_VC1_FRAMES */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t desc_abi;          /* in: SUNXI_VE_VC1_DESC_ABI */
    uint32_t desc_bytes;        /* in: sizeof(SUNXI_VE_VC1_DESC), which follows this structure */
    uint32_t bitstream_bo;      /* in */
    uint32_t aux_bo;            /* in */
    uint32_t picture_bo[SUNXI_GPU_ACCEL_VE_VC1_FRAMES];     /* in: current, older anchor, recent anchor; 0 = none */
    uint32_t reserved;
    uint32_t check;             /* out: SUNXI_VE_SLICE_CHECK */
    uint32_t fits;              /* out */
    uint32_t irq_status;        /* out: the VC-1 block's status register */
    uint32_t decoded_mbs;       /* out: 0 */
} SUNXI_GPU_ESC_ACCEL_VE_VC1;

/*
 * Direct scan-out. On a WDDM 2.x adapter a primary lives in scattered
 * aperture pages, which the display engine cannot scan out (no IOMMU), so
 * every flip used to copy the frame twice on the CPU: the user-mode driver
 * from its render target into the allocation, the kernel driver from there
 * into the firmware's frame buffer (8 MiB each at 1080p, the second one in
 * the flip itself). Instead the user-mode driver renders the primary into a
 * SUNXI_GPU_BO_FLAG_CONTIGUOUS BO and names that BO here; a flip of the
 * primary then points the display engine at the BO and copies nothing.
 *
 * The primary is named by the key its allocation was created with
 * (SUNXI_WDDM_ALLOC_SCANOUT_KEY, sunxi_wddm_alloc_priv.h). The frame starts
 * at offset 0 of the BO, in the format of the primary, rows `pitch` bytes
 * apart. The user-mode driver sends this before every present of the
 * primary, after the GPU finished the frame: binding again what is bound
 * costs nothing.
 *
 * bo_handle 0 takes the binding away (the allocation going away does the
 * same). The kernel driver keeps the pages while the display engine still
 * shows them and says so in on_screen: the BO cannot be destroyed until a
 * later flip moved the screen elsewhere (BO_DESTROY answers
 * STATUS_DEVICE_BUSY), so ask again, with the same key, before freeing it.
 */
#define SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4 (1u << 0) /* PowerVR FBCDC v13 lossless 16x4 (DE352 TFBD) */
#define SUNXI_GPU_SCANOUT_FLAG_RGBA      (1u << 1) /* RGBA/RGBX byte order (default: BGRA/BGRX) */

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t key;               /* in: scan-out key of the primary's allocation */
    uint32_t bo_handle;         /* in: a SUNXI_GPU_BO_FLAG_CONTIGUOUS BO; 0 = take the binding away */
    uint32_t width;             /* in: of the frame, in pixels (32 bits per pixel) */
    uint32_t height;
    uint32_t pitch;             /* in: bytes per row */
    uint32_t on_screen;         /* out, bo_handle 0: 1 = pages of this key are still shown and kept */
    uint32_t flags;             /* in: SUNXI_GPU_SCANOUT_FLAG_* (0 = linear BGRA/BGRX) */
} SUNXI_GPU_ESC_SCANOUT_BIND;

/*
 * GPU engine time for the OS (Task Manager, "GPU Engine" counters). DXGKRNL
 * measures an engine's running time from the DMA packets of that node: how
 * long each one stays submitted and not completed. Jobs sent by
 * SunxiGpuEscSubmit never reach DXGKRNL, so their engine shows idle.
 *
 * A tracking packet fixes that: right after a SUBMIT escape (or after the
 * last one of a flush), the user-mode driver submits a command buffer
 * (pfnRenderCb, no allocations, no patch locations) that consists of exactly
 * this record, on a context of the node that matches the job:
 *   node 0 (3D)      geometry, fragment, combined render, TQ 3D
 *   node 1 (Compute) CDM
 *   node 2 (Copy)    TDM / transfer
 * The kernel driver completes that packet only when GPU sequence gpu_seq
 * (signal_fence of the SUBMIT) has completed, so the packet is "running"
 * exactly while the GPU works on the job, and the time is charged to the
 * submitting process. The packet itself costs no GPU work. A packet still
 * held after ~1.5 s is completed anyway (below the OS timeout detection).
 */
#define SUNXI_GPU_TRACK_MAGIC 0x4B435254u   /* 'TRCK' */
#define SUNXI_GPU_TRACK_FLAG_DURATION_US (1u << 0) /* gpu_seq holds duration in microseconds (non-PVR engines) */

/*
 * Kernel driver capabilities, answered in the DEV_QUERY header's reserved
 * field (the user-mode side sends 0 there; a kernel driver from before
 * these bits leaves it 0).
 */
#define SUNXI_GPU_DEV_CAP_TRACK (1u << 0)   /* holds SUNXI_GPU_TRACK_CMD packets */
#define SUNXI_GPU_DEV_CAP_WAIT_LIST (1u << 1)   /* SUBMIT takes SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST */
#define SUNXI_GPU_DEV_CAP_BATCH     (1u << 2)   /* SUBMIT takes SUNXI_GPU_SUBMIT_FLAG_BATCH */
#define SUNXI_GPU_DEV_CAP_WAIT_ON_FRAG (1u << 3) /* SUBMIT takes SUNXI_GPU_SUBMIT_FLAG_WAIT_ON_FRAG */
#define SUNXI_GPU_DEV_CAP_MPO       (1u << 4)   /* WDDM 2.1 Multi-Plane Overlay (MPO3 on DE352) */
#define SUNXI_GPU_DEV_CAP_CTXSWITCH (1u << 5)   /* PowerVR FW hardware context switching + finer preemption */
#define SUNXI_GPU_DEV_CAP_RUNTIME_PM (1u << 6)  /* WDDM PoFx runtime power management (idle F1 power-gating + D3) */
#define SUNXI_GPU_DEV_CAP_SUBMIT_COMPLETED (1u << 7) /* SUBMIT returns completed_seq in wait_fence */
#define SUNXI_GPU_DEV_CAP_SCANOUT_TFBD (1u << 8) /* DE352 direct compressed scanout (SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) */
#define SUNXI_GPU_DEV_CAP_SHARE_FENCE  (1u << 9) /* SHARE_ESC_QUERY pitch=3/4 cross-process GPU fence pipelining */
#define SUNXI_GPU_DEV_CAP_VIDMM_BO     (1u << 10) /* BO_CREATE accepts SUNXI_GPU_BO_FLAG_VIDMM_TOKEN (D3DKMT VidMm BOs) */
#define SUNXI_GPU_DEV_CAP_DISPLAY_WB   (1u << 11) /* DE352 hardware write-back (SunxiGpuEscDisplayWriteback = 53) */
#define SUNXI_GPU_DEV_CAP_VIDEO_NODES  (1u << 12) /* WDDM nodes 3 (Video Decode) & 4 (Video Processing) + DURATION_US track */
#define SUNXI_GPU_DEV_CAP_HW_GAMMA     (1u << 13) /* DE352 hardware Gamma LUT (1024x10b) + 3x4 CM + HW Cursor (op 54 query) */
#define SUNXI_GPU_DEV_CAP_DISPLAY_EXT  (1u << 14) /* 10-bit HDR scanout, VRR TCON-TV0, DSI/DSC/LVDS/RGB, HDCP/OPM (op 55) */
#define SUNXI_GPU_DEV_CAP_DISPLAY_AWONDER (1u << 15) /* DE352 AWonder 1.1: Deband, Sharp, SNR, CDC 17x17x17 3D LUT, FCM (op 56) */
#define SUNXI_GPU_DEV_CAP_VIDSCH          (1u << 16) /* WDDM native VidSch D3DKMTSubmitCommand -> SubmitCommandVirtual (#70) */
#define SUNXI_GPU_DEV_CAP_MULTINODE_6     (1u << 17) /* 6 WDDM engine nodes (incl. Copy/TQ3D & Video Encode) + op 58 (#77) */
#define SUNXI_GPU_DEV_CAP_WDDM32_HAGS_NF  (1u << 18) /* WDDM 3.2 + HAGS Hardware Queues + Native GPU Fence + op 59 (#82) */
#define SUNXI_GPU_DEV_CAP_GEOM_FENCE      (1u << 19) /* COMBINED_GEOM_FRAG takes SUNXI_GPU_SUBMIT_FLAG_GEOM_FENCE */
#define SUNXI_GPU_DEV_CAP_FENCE_PAGE      (1u << 20) /* SunxiGpuEscFenceMap (op 61): PAGE_READONLY user fence progress page */

#define SUNXI_GPU_USER_FENCE_MAGIC        0x53584650u /* 'SXFP' */
#define SUNXI_GPU_USER_FENCE_SLOTS        512u

typedef struct {
    uint32_t magic;                                    /* SUNXI_GPU_USER_FENCE_MAGIC */
    uint32_t slot_count;                               /* SUNXI_GPU_USER_FENCE_SLOTS (power of two) */
    uint64_t completed_seq;                            /* monotonic global CompletedFenceSeq */
    uint64_t signaled_seq[SUNXI_GPU_USER_FENCE_SLOTS]; /* per-slot signaled seq (out-of-order, incl. geomFence) */
} SUNXI_GPU_USER_FENCE_PAGE;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t user_va;                                  /* out: PAGE_READONLY view of SUNXI_GPU_USER_FENCE_PAGE */
    uint32_t map_bytes;                                /* out: mapped byte size */
    uint32_t reserved;
} SUNXI_GPU_ESC_FENCE_MAP;

#define SUNXI_GPU_SUBMIT_FLAG_RAW_KMD_FENCE (1u << 31) /* UMD hint: bypass VidSch and return global KMD fence_seq */
#define SUNXI_VIDSCH_FENCE_TAG              (1ULL << 62) /* Process-local WDDM monitored fence handle: bit62 | (node<<56) | val */

#define SUNXI_WDDM_VIDSCH_CTX_MAGIC   0x53585643u /* 'SXVC' */
#define SUNXI_WDDM_VIDSCH_PRIV_MAGIC  0x53585653u /* 'SXVS' */
#define SUNXI_WDDM_VIDSCH_PRIV_MAX    3840u       /* fits safely inside 4096 B DmaBufferPrivateData */

typedef struct {
    uint32_t magic;            /* SUNXI_WDDM_VIDSCH_CTX_MAGIC */
    uint32_t version;          /* 1 */
    uint32_t flags;            /* reserved */
    uint32_t reserved;
} SUNXI_WDDM_VIDSCH_CTX_PRIV;

typedef struct {
    uint32_t magic;            /* SUNXI_WDDM_VIDSCH_PRIV_MAGIC */
    uint32_t total_bytes;      /* sizeof(SUNXI_WDDM_VIDSCH_PRIV) + optional wait_list + cmd_bytes + frag_bytes */
    SUNXI_GPU_ESC_SUBMIT req;  /* identical submit header to SunxiGpuEscSubmit */
} SUNXI_WDDM_VIDSCH_PRIV;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t worker_running;       /* out: 1 if VidSch worker thread is active */
    uint32_t active_contexts;      /* out: live VidSch virtual contexts */
    uint64_t submitted[5];         /* out: jobs accepted via WddmSubmitCommandVirtual per node (0=3D,1=Compute,2=Copy) */
    uint64_t completed[5];         /* out: jobs submitted to PowerVR KCCB & tracked via VidSch per node */
    uint64_t failed[5];            /* out: jobs rejected/failed in VidSch worker per node */
    uint64_t queue_full_drops;     /* out: ring full count */
    uint64_t total_wait_us;        /* out: cumulative queue->KCCB latency (us) */
} SUNXI_GPU_ESC_VIDSCH_STATS;

#define SUNXI_WDDM_MAX_NODES 6u /* 0=3D, 1=Compute, 2=Copy, 3=VideoDecode, 4=VideoProcessing, 5=VideoEncode */
#define SUNXI_NODE_SCHED_FLAG_MULTI_ENGINE     (1u << 0)
#define SUNXI_NODE_SCHED_FLAG_PREEMPT          (1u << 1)
#define SUNXI_NODE_SCHED_FLAG_CANCEL           (1u << 2)
#define SUNXI_NODE_SCHED_FLAG_VIDSCH           (1u << 3)
#define SUNXI_NODE_SCHED_FLAG_HW_QUEUE_DEPTH8  (1u << 4)
#define SUNXI_NODE_SCHED_FLAG_VSYNC_POWERSAVE  (1u << 5)
#define SUNXI_NODE_SCHED_FLAG_WDDM32           (1u << 6)
#define SUNXI_NODE_SCHED_FLAG_HAGS             (1u << 7)
#define SUNXI_NODE_SCHED_FLAG_NATIVE_FENCE     (1u << 8)

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t node_count;                           /* out: active WDDM engine node count (6) */
    uint32_t wddm_version;                         /* out: active DXGK_WDDMVERSION (e.g. 0x3200) */
    uint32_t ddi_version;                          /* out: active DXGKDDI_INTERFACE_VERSION */
    uint32_t sched_flags;                          /* out: SUNXI_NODE_SCHED_FLAG_* */
    uint32_t hw_queue_packet_cap;                  /* out: DXGK_VIDSCHCAPS.HwQueuePacketCap */
    uint32_t reserved;
    uint64_t wddm_submits[SUNXI_WDDM_MAX_NODES];   /* out: total WDDM submits per node */
    uint64_t wddm_preempts[SUNXI_WDDM_MAX_NODES];  /* out: total WDDM preempts per node */
    uint64_t vidsch_sub[SUNXI_WDDM_MAX_NODES];     /* out: VidSch PowerVR submits per node */
    uint64_t vidsch_cmp[SUNXI_WDDM_MAX_NODES];     /* out: VidSch PowerVR completions per node */
    uint64_t vidsch_fail[SUNXI_WDDM_MAX_NODES];    /* out: VidSch failures per node */
} SUNXI_GPU_ESC_NODE_STATS;

/*
 * SCHED_EXT_STATS (op 59): Read-only WDDM 3.2 / HAGS Hardware Queue / Native GPU Fence telemetry (#82).
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t wddm_version;              /* out: active DXGK_WDDMVERSION (0x3200 = WDDM 3.2) */
    uint32_t ddi_version;               /* out: active DXGKDDI_INTERFACE_VERSION */
    uint32_t hags_enabled;              /* out: 1 if HAGS hardware queues active */
    uint32_t native_fence_enabled;      /* out: 1 if WDDM 3.2 Native GPU Fence active */
    uint32_t feature_queries;           /* out: total QueryFeatureSupport/2 calls */
    uint32_t feature_hwsch_queries;     /* out: DXGK_FEATURE_HWSCH queries */
    uint32_t feature_nf_queries;        /* out: DXGK_FEATURE_NATIVE_FENCE queries */
    uint32_t hw_ctx_created;            /* out: total DxgkDdiCreateHwContext calls */
    uint32_t hw_ctx_active;             /* out: live WddmHwContext objects */
    uint32_t hw_queue_created;          /* out: total DxgkDdiCreateHwQueue calls */
    uint32_t hw_queue_active;           /* out: live WddmHwQueue objects */
    uint32_t suspend_ctx_calls;         /* out: total DxgkDdiSuspendContext calls */
    uint32_t priority_band_calls;       /* out: total DxgkDdiSetupPriorityBands calls */
    uint32_t sched_prop_calls;          /* out: total DxgkDdiSetContextSchedulingProperties calls */
    uint32_t reset_hw_engine_calls;     /* out: total DxgkDdiResetHwEngine calls */
    uint32_t nf_created;                /* out: total DxgkDdiCreateNativeFence calls */
    uint32_t nf_active;                 /* out: live global WddmNativeFence objects */
    uint32_t nf_opened;                 /* out: total DxgkDdiOpenNativeFence calls */
    uint32_t dbg_info2_calls;           /* out: total DxgkDdiCollectDbgInfo2 calls */
    uint32_t ctx_prio_calls;            /* out: total DxgkDdiNotifyContextPriorityChange calls */
    uint64_t hw_queue_submits;          /* out: total DxgkDdiSubmitCommandToHwQueue calls */
    uint64_t hw_queue_presents;         /* out: total DxgkDdiPresentToHwQueue calls */
    uint64_t hw_queue_signals;          /* out: total DxgkDdiSignalMonitoredFence calls */
    uint64_t nf_monitored_updates;      /* out: total DxgkDdiUpdateMonitoredValues fence updates */
    uint64_t nf_cpu_current_updates;    /* out: total DxgkDdiUpdateCurrentValuesFromCpu fence updates */
    uint64_t nf_interrupts_signaled;    /* out: total DXGK_INTERRUPT_NATIVE_FENCE_SIGNALED fired */
} SUNXI_GPU_ESC_SCHED_EXT_STATS;

/*
 * DISPLAY_QUERY (op 54): Read-only inspection of live DE352 hardware cursor
 * plane (UI1 / BLD) and hardware Gamma LUT + 3x4 Color Matrix state & MMIO.
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t disp_index;          /* in: 0 = primary HDMI, 1 = secondary */
    uint32_t feature_mask;        /* out: effective adapter FeatureMask */
    uint32_t active_width;        /* out: active DE352 display width */
    uint32_t active_height;       /* out: active DE352 display height */
    /* Hardware cursor plane state (UI1 / BLD pipe) */
    uint32_t cursor_allocated;    /* out: 1 if contiguous cursor BO allocated */
    uint32_t cursor_has_shape;    /* out: 1 if DxgkDdiSetPointerShape succeeded */
    uint32_t cursor_visible;      /* out: 1 if cursor currently visible */
    uint32_t cursor_width;        /* out: active cursor width (1..64) */
    uint32_t cursor_height;       /* out: active cursor height (1..64) */
    int32_t  cursor_x;            /* out: screen X position */
    int32_t  cursor_y;            /* out: screen Y position */
    int32_t  cursor_hot_x;        /* out: hotspot X */
    int32_t  cursor_hot_y;        /* out: hotspot Y */
    uint32_t hw_ui1_ctl;          /* out: live MMIO DE352_OVL_UI1_BASE + 0x00 */
    uint32_t hw_bld_en;           /* out: live MMIO DE352_BLD{0,1}_BASE + 0x00 */
    uint32_t hw_bld_rout;         /* out: live MMIO DE352_BLD{0,1}_BASE + 0x80 */
    /* Hardware Gamma LUT (1024x10-bit) + 3x4 Color Matrix state */
    uint32_t gamma_type;          /* out: D3DDDI_GAMMARAMP_TYPE */
    uint32_t gamma_lut_en;        /* out: software shadow LUT enabled */
    uint32_t gamma_cm_en;         /* out: software shadow 3x4 CM enabled */
    uint32_t gamma_updates;       /* out: monotonic count of Gamma updates */
    uint32_t hw_gamma_ctl;        /* out: live MMIO DE + 0x289040 / 0x2A9040 */
    uint32_t hw_cm_en;            /* out: live MMIO DE + 0x289000 / 0x2A9000 */
    uint32_t hw_lut_samples[8];   /* out: live MMIO GAMMA_TAB[0,128,256,384,512,640,768,1023] */
    uint32_t hw_cm_diag[3];       /* out: live MMIO CM_C00, CM_C11, CM_C22 (Q10 signed 20b) */
} SUNXI_GPU_ESC_DISPLAY_QUERY;

/*
 * DISPLAY_EXT_QUERY (op 55): Read-only inspection of extended display capabilities
 * and live hardware state across #23 (10-bit HDR / VRR / Dual-Display), #40
 * (HDMI / DP / DSI+DSC / LVDS / RGB backends), and #41 (DW HDMI HDCP 1.4 + DDC 0x74 + OPM).
 */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t target_id;           /* in: VidPN target index (0 = primary HDMI) */
    uint32_t probe_hdcp_ddc;      /* in: 1 = perform safe read-only DDC 0x74 sink BKSV/BCaps/HDCP2 probe */
    /* Topology & output backends */
    uint32_t source_count;        /* out: active VidPN source count (1 or 2 for dual-mixer RTMX0+RTMX1) */
    uint32_t output_count;        /* out: total enumerated outputs (HDMI, DP, DSI) */
    uint32_t output_kind;         /* out: 0=HDMI, 1=DP, 2=DSI */
    uint32_t connected;           /* out: 1 if connected */
    uint32_t active_width;        /* out: active mode width */
    uint32_t active_height;       /* out: active mode height */
    uint32_t active_refresh_mhz;  /* out: active refresh rate in mHz */
    uint32_t hw_vtotal;           /* out: live TCON-TV0 vtotal (lines) */
    /* HDR / WCG / 10-bit scanout state (#23) */
    uint32_t edid_hdr_flags;      /* out: bit0=bt2020, bit1=dci_p3, bit2=hdr10, bit3=hlg, bit4=deep_color_10b */
    uint32_t active_hdr_flags;    /* out: bit0=bt2020, bit1=hdr10, bit2=hlg, bit3=deep_color_10b */
    uint32_t hw_vp_pr_cd;         /* out: live DW HDMI VP_PR_CD (0x0801) */
    uint32_t hw_fc_aviconf1;      /* out: live DW HDMI FC_AVICONF1 (0x101A) */
    uint32_t hw_fc_aviconf2;      /* out: live DW HDMI FC_AVICONF2 (0x101B) */
    uint32_t support_10bit_fmt;   /* out: 1 (DE352 ARGB2101010/ABGR2101010 supported) */
    /* VRR state (#23) */
    uint32_t vrr_supported;       /* out: 1 if EDID reports VRR/FreeSync/Range */
    uint32_t vrr_source;          /* out: 0=none, 1=EDID 0xFD, 2=HDMI 2.1, 3=FreeSync */
    uint32_t vrr_min_hz;          /* out: EDID VRR min Hz */
    uint32_t vrr_max_hz;          /* out: EDID VRR max Hz */
    /* HDCP / OPM state (#41) */
    uint32_t dw_design_id;        /* out: DW HDMI DESIGN_ID (0x0000) */
    uint32_t dw_config1_id;       /* out: DW HDMI CONFIG1_ID (0x0005) */
    uint32_t dw_hdcp_present;     /* out: 1 if DW HDMI CONFIG1_ID bit 1 (hdcp) is set */
    uint32_t hw_hdcp_cfg0;        /* out: DW HDMI A_HDCPCFG0 (0x5000) */
    uint32_t hw_hdcp_obs0;        /* out: DW HDMI A_HDCPOBS0 (0x5002) */
    uint32_t sink_ddc_ok;         /* out: 1 if DDC 0x74 read succeeded */
    uint32_t sink_bksv_valid;     /* out: 1 if Bksv has exactly 20 ones & 20 zeros */
    uint8_t  sink_bksv[8];        /* out: Bksv[0..4] + zero pad */
    uint32_t sink_bcaps;          /* out: HDCP 1.4 BCaps (offset 0x40) */
    uint32_t sink_bstatus;        /* out: HDCP 1.4 BStatus (offset 0x41..0x42) */
    uint32_t sink_hdcp2_ver;      /* out: HDCP 2.2 version register (offset 0x50) */
    uint32_t opm_connector_type;  /* out: OPM_CONNECTOR_TYPE_* (12=HDMI, 10=DP, 13=DSI/Internal) */
    uint32_t opm_protection_caps; /* out: bit0=HDCP1.4, bit1=HDCP2.2 */
    /* Extra output backend flags (#40) */
    uint32_t display_backends;    /* out: bit0=HDMI, bit1=DP1.4, bit2=DSI0, bit3=DSC1.1, bit4=LVDS, bit5=RGB */
} SUNXI_GPU_ESC_DISPLAY_EXT_QUERY;

/*
 * DISPLAY_AWONDER (op 56): DE352 AWonder 1.1 hardware post-processing (#23):
 *   flags bit 0 = APPLY (program hardware from input fields)
 *   flags bit 1 = RESET_BYPASS (disable all AWonder engines cleanly)
 *   flags == 0  = QUERY_ONLY (read-only state + live MMIO readback)
 */
#define SUNXI_GPU_AWONDER_FLAG_APPLY        (1u << 0)
#define SUNXI_GPU_AWONDER_FLAG_RESET_BYPASS (1u << 1)

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t disp_index;          /* in: 0 = primary HDMI, 1 = secondary */
    uint32_t flags;               /* in: SUNXI_GPU_AWONDER_FLAG_* (0 = query only) */
    /* Engine enables & demo split-screen window */
    uint32_t enable_mask;         /* in/out: bit0=Deband, bit1=Sharp, bit2=SNR, bit3=CDC 17^3 LUT, bit4=FCM */
    uint32_t demo_enable_mask;    /* in/out: split-screen demo bitmask */
    uint32_t demo_left_pct;       /* in/out: 0..100 */
    uint32_t demo_right_pct;      /* in/out: 0..100 */
    uint32_t demo_top_pct;        /* in/out: 0..100 */
    uint32_t demo_bottom_pct;     /* in/out: 0..100 */
    /* Deband (Disp0/1 0x287000) */
    uint32_t deband_output_bits;  /* in/out: 8 or 10 */
    uint32_t deband_color_space;  /* in/out: 0=RGB, 1=YUV, 2=BT2020 */
    uint32_t deband_step_th;      /* in/out: 0..63 */
    uint32_t deband_edge_th;      /* in/out: 0..63 */
    uint32_t deband_dither_en;    /* in/out: 0 or 1 */
    /* Sharpness (VI0 0x106000) */
    uint32_t sharp_lti_level;     /* in/out: 0..9 */
    uint32_t sharp_peak_level;    /* in/out: 0..9 */
    /* SNR (VI0 0x106400) */
    uint32_t snr_strength_y;      /* in/out: 0..31 */
    uint32_t snr_strength_u;      /* in/out: 0..31 */
    uint32_t snr_strength_v;      /* in/out: 0..31 */
    uint32_t snr_line_th_hor;     /* in/out: 0..255 */
    uint32_t snr_line_th_ver;     /* in/out: 0..255 */
    /* CDC 17x17x17 3D LUT + GTM (VI0 0x108000 / UI0 0x1C8000) */
    uint32_t cdc_lut_preset;      /* in/out: 0=Bypass, 1=Identity, 2=Warm, 3=Cool, 4=Vivid, 5=Custom */
    uint32_t cdc_target_ui0;      /* in/out: 0=VI0, 1=UI0, 2=Both */
    uint32_t cdc_gain_r_q8;       /* in/out: Q8 (256=1.0, 64..512) */
    uint32_t cdc_gain_g_q8;       /* in/out: Q8 (256=1.0, 64..512) */
    uint32_t cdc_gain_b_q8;       /* in/out: Q8 (256=1.0, 64..512) */
    uint32_t cdc_contrast_q8;     /* in/out: Q8 (256=1.0, 128..384) */
    uint32_t cdc_saturation_q8;   /* in/out: Q8 (256=1.0, 0..512) */
    uint32_t cdc_gtm_en;          /* in/out: 0 or 1 */
    /* Live MMIO readback */
    uint32_t update_count;        /* out: KMD apply counter */
    uint32_t hw_deband_ctl;       /* out: live 0x287000 */
    uint32_t hw_deband_size;      /* out: live 0x287004 */
    uint32_t hw_sharp_ctl;        /* out: live 0x106000 */
    uint32_t hw_sharp_strengths;  /* out: live 0x106010 */
    uint32_t hw_sharp_d0_boost;   /* out: live 0x106020 */
    uint32_t hw_snr_ctl;          /* out: live 0x106400 */
    uint32_t hw_snr_strength;     /* out: live 0x106408 */
    uint32_t hw_cdc_vi0_ctl;      /* out: live 0x108000 */
    uint32_t hw_cdc_ui0_ctl;      /* out: live 0x1C8000 */
    uint32_t hw_cdc_lut0_min;     /* out: live VI0 CDC lut0[0] */
    uint32_t hw_cdc_lut0_mid;     /* out: live VI0 CDC lut0[364] */
    uint32_t hw_cdc_lut0_max;     /* out: live VI0 CDC lut0[728] */
    uint32_t hw_fcm_ctl;          /* out: live 0x111000 */
} SUNXI_GPU_ESC_DISPLAY_AWONDER;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t disp_index;      /* in: 0 = primary HDMI, 1 = secondary */
    uint32_t format;          /* in: DE352_WB_FORMAT (4=ARGB8888, 6=BGRA8888, 0xD=NV12, 0xC=NV21, etc.) */
    uint32_t crop_x;          /* in: source crop X (0 = full) */
    uint32_t crop_y;          /* in: source crop Y (0 = full) */
    uint32_t crop_width;      /* in: source crop width (0 = active_width - crop_x) */
    uint32_t crop_height;     /* in: source crop height (0 = active_height - crop_y) */
    uint32_t out_width;       /* in/out: destination width (1..2048; 0 = min(crop_width, 2048)) */
    uint32_t out_height;      /* in/out: destination height (0 = scaled proportionally / crop_height) */
    uint32_t out_pitch0;      /* in/out: plane 0 stride in bytes (0 = auto) */
    uint32_t out_pitch1;      /* in/out: plane 1 chroma stride in bytes (0 = auto for YUV) */
    uint32_t bo_handle;       /* in: optional contiguous BO handle (0 = copy to user_dst_va) */
    uint32_t bo_offset;       /* in: byte offset inside bo_handle */
    uint64_t user_dst_va;     /* in: user-mode destination pointer when bo_handle == 0 */
    uint32_t user_dst_bytes;  /* in: byte capacity of user_dst_va */
    uint32_t flags;           /* in: bit 0 = FROM_DISP (0 = FROM_BLENDER) */
    uint32_t active_width;    /* out: active DE352 display width */
    uint32_t active_height;   /* out: active DE352 display height */
    uint32_t wb_raw_status;   /* out: DE352 WB_STATUS register */
    uint32_t elapsed_us;      /* out: hardware capture duration in microseconds */
} SUNXI_GPU_ESC_DISPLAY_WRITEBACK;

typedef struct {
    uint32_t magic;             /* SUNXI_GPU_TRACK_MAGIC */
    uint32_t flags;             /* 0 */
    uint64_t gpu_seq;           /* signal_fence of the job; 0 = complete at once */
} SUNXI_GPU_TRACK_CMD;

#ifdef __cplusplus
}
#endif

/* DI interface 1. Existing ACCEL_QUERY keeps its original size. Query is
 * available with no provider. Open/close/process require a bound provider.
 * A stream belongs to the process that opened it and is invalid after the
 * provider is removed. Close is idempotent for a previously closed stream.
 * Mode, format, flags, and checks use deinterlacer_validate.h values. */
typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t abi;
    uint32_t bound;
    uint32_t ip_version;
    uint32_t functions;
    uint32_t caps;
    uint32_t min_width, min_height, max_width, max_height, size_align;
    uint32_t modes, formats;
} SUNXI_GPU_ESC_ACCEL_DI_QUERY;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint32_t width, height;
    uint64_t stream;  /* out, opaque */
} SUNXI_GPU_ESC_ACCEL_DI_OPEN;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t stream;
} SUNXI_GPU_ESC_ACCEL_DI_CLOSE;

typedef struct {
    uint32_t bo;
    uint32_t format;
    uint64_t offset[3];
    uint32_t pitch[3];
    uint32_t reserved;
} SUNXI_GPU_ESC_DI_SURFACE;

typedef struct {
    SUNXI_GPU_ESC_HEADER hdr;
    uint64_t stream;
    uint32_t mode, flags, width, height, tnr_level;
    uint8_t weave_phase[2];
    uint16_t reserved;
    /* previous, current, next, output 0, output 1, TNR output */
    SUNXI_GPU_ESC_DI_SURFACE surfaces[6];
    uint32_t check, irq_status, tnr_gain, elapsed_us;
    uint64_t sequence;
    uint32_t stats[24];
} SUNXI_GPU_ESC_ACCEL_DI;
