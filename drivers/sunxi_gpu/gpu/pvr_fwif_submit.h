#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../dod/edid.h"
#include "pvr_fw_mips.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PowerVR Rogue / BXM-4-64 (36.56.104.183) v1 FWIF Context, FreeList, HWRT,
 * Client CCB (CCCB), and Kernel CCB (KCCB) Submission ABI.
 *
 * Binary layouts match upstream drm/imagination v1 FWIF (rogue_36.56.104.183_v1.fw)
 * and are verified at compile time with size and offset assertions.
 */

/* Data Master IDs (matching firmware PVR_FWIF_DM_*) */
#define PVR_FWIF_DM_GP                      0u
#define PVR_FWIF_DM_TDM                     1u
#define PVR_FWIF_DM_GEOM                    2u
#define PVR_FWIF_DM_FRAG                    3u
#define PVR_FWIF_DM_CDM                     4u
#define PVR_FWIF_DM_RAY                     5u

/* Command magic & task bit (KCCB command IDs come from pvr_ccb.h) */
#define PVR_CMD_MAGIC_SHIFTED               PVR_FWIF_CMD_MAGIC_SHIFTED
#define PVR_CCB_TYPE_TASK_BIT               (1u << 15)

/* Client CCB command types */
#define PVR_CCCB_CMD_GEOM                   (201u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_TQ_3D                  (202u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_FRAG                   (203u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_FRAG_PR                (204u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_CDM                    (205u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_TQ_TDM                 (206u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_NULL                   (210u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK_BIT)
#define PVR_CCCB_CMD_FENCE                  (212u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_CCCB_CMD_UPDATE                 (213u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_CCCB_CMD_FENCE_PR               (215u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_CCCB_CMD_PRIORITY               (216u | PVR_CMD_MAGIC_SHIFTED)   /* int32_t: the context's priority from here on */
#define PVR_CCCB_CMD_PADDING                (221u | PVR_CMD_MAGIC_SHIFTED)

/* MMU cache invalidation flags (PVR_KCCB_CMD_MMUCACHE) */
#define PVR_MMU_CACHE_FLAG_PT               0x00000001u
#define PVR_MMU_CACHE_FLAG_PD               0x00000002u
#define PVR_MMU_CACHE_FLAG_PC               0x00000004u
#define PVR_MMU_CACHE_FLAG_TLB              0x00000018u /* PMTLB | BIF TLB1 */
#define PVR_MMU_CACHE_FLAG_CTX_ALL          0x00000800u
#define PVR_MMU_CACHE_FLAG_INTERRUPT        0x04000000u /* ROGUE_FWIF_MMUCACHEDATA_FLAGS_INTERRUPT */
/* Exact match for upstream Linux PVR_MMU_SYNC_LEVEL_2_FLAGS (pvr_mmu.c:72-76) */
#define PVR_MMU_CACHE_FLAG_ALL              \
    (PVR_MMU_CACHE_FLAG_PT | PVR_MMU_CACHE_FLAG_PD | PVR_MMU_CACHE_FLAG_PC | \
     PVR_MMU_CACHE_FLAG_TLB | PVR_MMU_CACHE_FLAG_INTERRUPT)

/* Cleanup request types (PVR_KCCB_CMD_CLEANUP) */
#define PVR_CLEANUP_FWCOMMONCONTEXT         0u
#define PVR_CLEANUP_HWRTDATA                1u
#define PVR_CLEANUP_FREELIST                2u
#define PVR_CLEANUP_ZSBUFFER                3u

/* Power request types (PVR_KCCB_CMD_POW) */
#define PVR_POW_OFF_REQ                     1u
#define PVR_POW_FORCED_IDLE_REQ             2u

/* Power request args for PVR_POW_FORCED_IDLE_REQ */
#define PVR_POW_FORCE_IDLE                  1u
#define PVR_POW_CANCEL_FORCED_IDLE          2u

/* FW memory context constants */
#define PVR_FW_BIF_INVALID_PCSET            0xFFFFFFFFu
#define PVR_FW_MAX_FREELISTS                3u
#define PVR_FW_MAX_CLEANUP_CTLS             3u /* PRBUFFER_MAXSUPPORTED(2) + 1 */
#define PVR_FW_NUM_GEOM_CORES_MAX           4u
#define PVR_FW_NUM_GEOM_CORES_SIZE          2u /* ROGUE_NUM_GEOM_CORES_SIZE in static_rendercontext_state */
#define PVR_FW_KCCB_CMD_BYTES               88u
#define PVR_FW_CCCB_CMD_ALIGN               8u
#define PVR_FW_CCCB_WOFF_ALIGN              16u

/* Sync checkpoint states */
#define PVR_SYNC_STATE_UNDEF                0x000u
#define PVR_SYNC_STATE_ACTIVE               0xAC1u
#define PVR_SYNC_STATE_SIGNALED             0x519u
#define PVR_SYNC_STATE_ERRORED              0xEFFu

/*
 * PVR_FWIF_HWRTDATA::state (enum rogue_fwif_rtdata_state). The firmware
 * keeps the whole parameter-management state of a render target data set in
 * the shared structure, so "geometry done, fragment not yet kicked" survives
 * as long as the structure, the free lists and the parameter buffer pages do.
 */
#define PVR_RTDATA_STATE_NONE                  0u
#define PVR_RTDATA_STATE_KICK_GEOM             1u
#define PVR_RTDATA_STATE_KICK_GEOM_FIRST       2u
#define PVR_RTDATA_STATE_GEOM_FINISHED         3u
#define PVR_RTDATA_STATE_KICK_FRAG             4u
#define PVR_RTDATA_STATE_FRAG_FINISHED         5u
#define PVR_RTDATA_STATE_FRAG_CONTEXT_STORED   6u
#define PVR_RTDATA_STATE_GEOM_OUTOFMEM         7u
#define PVR_RTDATA_STATE_PARTIALRENDERFINISHED 8u
#define PVR_RTDATA_STATE_HWR                   9u

/* Basic FWIF building blocks */
typedef struct {
    uint32_t addr;
    uint32_t value;
} PVR_FWIF_UFO;

typedef struct {
    uint32_t next_fw_addr;
    uint32_t prev_fw_addr;
} PVR_FWIF_DLLIST_NODE;

typedef struct {
    uint32_t submitted_commands;
    uint32_t executed_commands;
} PVR_FWIF_CLEANUP_CTL;

typedef struct {
    uint32_t state;
    uint32_t fw_ref_count;
} PVR_FWIF_SYNC_CHECKPOINT;

/* 1. Firmware Memory Context (32 bytes) */
typedef struct {
    uint64_t pc_dev_paddr;
    uint32_t page_cat_base_reg_set;
    uint32_t breakpoint_addr;
    uint32_t bp_handler_addr;
    uint32_t breakpoint_ctl;
    uint32_t fw_mem_ctx_flags;
    uint32_t padding;
} PVR_FWIF_FWMEMCONTEXT;

/* 2. Client CCB Control (32 bytes) */
typedef struct {
    uint32_t write_offset;
    uint32_t read_offset;
    uint32_t dep_offset;
    uint32_t wrap_mask;
    uint32_t read_offset2;
    uint32_t read_offset3;
    uint32_t read_offset4;
    uint32_t padding;
} PVR_FWIF_CCCB_CTL;

/* 3. Firmware Common Context (152 bytes, exact offsets from pvr_rogue_fwif_check.h) */
typedef struct {
    uint32_t ccbctl_fw_addr;            /* 0x00 */
    uint32_t ccb_fw_addr;               /* 0x04 */
    PVR_FWIF_DMA_ADDR ccb_meta_dma_addr;/* 0x08 (16 B) */
    uint32_t context_state_addr;        /* 0x18 */
    uint32_t fw_com_ctx_flags;          /* 0x1C */
    uint32_t priority;                  /* 0x20 */
    uint32_t priority_seq_num;          /* 0x24 */
    uint32_t rf_cmd_addr;               /* 0x28 */
    uint32_t stats_pending;             /* 0x2C (bool aligned 4) */
    int32_t  stats_num_stores;          /* 0x30 */
    int32_t  stats_num_out_of_memory;   /* 0x34 */
    int32_t  stats_num_partial_renders; /* 0x38 */
    uint32_t dm;                        /* 0x3C */
    uint64_t wait_signal_address;       /* 0x40 */
    PVR_FWIF_DLLIST_NODE wait_signal_node; /* 0x48 */
    PVR_FWIF_DLLIST_NODE buf_stalled_node; /* 0x50 */
    uint64_t cbuf_queue_ctrl_addr;      /* 0x58 */
    uint64_t robustness_address;        /* 0x60 */
    uint32_t max_deadline_ms;           /* 0x68 */
    uint32_t read_offset_needs_reset;   /* 0x6C (bool + 3B pad to 8B align) */
    PVR_FWIF_DLLIST_NODE waiting_node;  /* 0x70 */
    PVR_FWIF_DLLIST_NODE run_node;      /* 0x78 */
    PVR_FWIF_UFO last_failed_ufo;       /* 0x80 */
    uint32_t fw_mem_context_fw_addr;    /* 0x88 */
    uint32_t server_common_context_id;  /* 0x8C */
    uint32_t pid;                       /* 0x90 */
    uint32_t geom_oom_disabled;         /* 0x94 (bool aligned 4) */
} PVR_FWIF_FWCOMMONCONTEXT;

/* Geometry / Compute static context switch register blocks */
typedef struct {
    uint64_t vdm_ctx_state_base_addr;
    uint64_t vdm_ctx_state_resume_addr;
    uint64_t ta_ctx_state_base_addr;
    struct {
        uint64_t store_task0;
        uint64_t store_task1;
        uint64_t store_task2;
        uint64_t resume_task0;
        uint64_t resume_task1;
        uint64_t resume_task2;
        uint64_t store_task3;
        uint64_t store_task4;
        uint64_t resume_task3;
        uint64_t resume_task4;
    } geom_state[2];
} PVR_FWIF_GEOM_REGS_CSWITCH;

typedef struct {
    PVR_FWIF_GEOM_REGS_CSWITCH ctxswitch_regs[PVR_FW_NUM_GEOM_CORES_SIZE];
} PVR_FWIF_STATIC_RENDER_STATE;

typedef struct {
    uint64_t cdm_ctx_pds0;
    uint64_t cdm_ctx_pds1;
    uint64_t cdm_term_pds;
    uint64_t cdm_term_pds1;
    uint64_t cdm_resume_pds0;
    uint64_t cdm_ctx_pds0_b;
    uint64_t cdm_resume_pds0_b;
} PVR_FWIF_CDM_REGS_CSWITCH;

typedef struct {
    PVR_FWIF_FWCOMMONCONTEXT geom_context;
    PVR_FWIF_FWCOMMONCONTEXT frag_context;
    PVR_FWIF_STATIC_RENDER_STATE static_render_state;
    uint32_t work_est_ccb_submitted;
    uint32_t fw_render_ctx_flags;
} PVR_FWIF_FWRENDERCONTEXT;

typedef struct {
    PVR_FWIF_FWCOMMONCONTEXT cdm_context;
    PVR_FWIF_CDM_REGS_CSWITCH static_compute_state;
    uint32_t work_est_ccb_submitted;
    uint32_t compute_ctx_flags;
    uint32_t wgp_state;
    uint32_t wgp_checksum;
    uint32_t core_mask_a;
    uint32_t core_mask_b;
} PVR_FWIF_FWCOMPUTECONTEXT;

typedef struct {
    PVR_FWIF_FWCOMMONCONTEXT tdm_context;
    uint32_t work_est_ccb_submitted;
    uint32_t pad0;
} PVR_FWIF_FWTDMCONTEXT;

/* Geometry / Fragment / Compute suspend state buffers */
typedef struct {
    uint64_t vdm_call_stack_ptr;
    uint64_t vdm_call_stack_ptr_init;
    uint32_t vbs_so_prim[4];
    uint16_t geom_current_idx;
    uint16_t pad[3];
} PVR_FWIF_GEOM_CTX_STATE_PER_CORE;

typedef struct {
    PVR_FWIF_GEOM_CTX_STATE_PER_CORE geom_core[PVR_FW_NUM_GEOM_CORES_MAX];
} PVR_FWIF_GEOM_CTX_STATE;

typedef struct {
    uint32_t pm_deallocated_mask_status;
    uint32_t dm_pds_mtilefree_status;
    uint32_t ctx_state_flags;
    uint32_t isp_store[16]; /* generous for 1-cluster BXM-4-64 */
    uint32_t pad0;
} PVR_FWIF_FRAG_CTX_STATE;

typedef struct {
    uint32_t ctx_state_flags;
    uint32_t pad0;
} PVR_FWIF_COMPUTE_CTX_STATE;

/* 4. FreeList (64 bytes) */
typedef struct {
    uint64_t freelist_dev_addr;
    uint64_t current_dev_addr;
    uint32_t current_stack_top;
    uint32_t max_pages;
    uint32_t grow_pages;
    uint32_t current_pages;
    uint32_t allocated_page_count;
    uint32_t allocated_mmu_page_count;
    uint32_t freelist_id;
    uint32_t grow_pending;
    uint32_t ready_pages;
    uint32_t freelist_flags;
    uint32_t pm_global_pb;
    uint32_t padding;
} PVR_FWIF_FREELIST;

/* 5. RTA control (32 bytes) & HWRT Data Common (88 bytes) & HWRT Data (384 bytes) */
typedef struct {
    uint32_t render_target_index;
    uint32_t current_render_target;
    uint32_t active_render_targets;
    uint32_t cumul_active_render_targets;
    uint32_t valid_render_targets_fw_addr;
    uint32_t rta_num_partial_renders_fw_addr;
    uint32_t max_rts;
    uint32_t rta_ctl_flags;
} PVR_FWIF_RTA_CTL;

typedef struct {
    uint32_t geom_caches_need_zeroing;  /* 0x00 */
    uint32_t screen_pixel_max;          /* 0x04 */
    uint64_t multi_sample_ctl;          /* 0x08 */
    uint64_t flipped_multi_sample_ctl;  /* 0x10 */
    uint32_t tpc_stride;                /* 0x18 */
    uint32_t tpc_size;                  /* 0x1C */
    uint32_t te_screen;                 /* 0x20 */
    uint32_t mtile_stride;              /* 0x24 */
    uint32_t teaa;                      /* 0x28 */
    uint32_t te_mtile1;                 /* 0x2C */
    uint32_t te_mtile2;                 /* 0x30 */
    uint32_t isp_merge_lower_x;         /* 0x34 */
    uint32_t isp_merge_lower_y;         /* 0x38 */
    uint32_t isp_merge_upper_x;         /* 0x3C */
    uint32_t isp_merge_upper_y;         /* 0x40 */
    uint32_t isp_merge_scale_x;         /* 0x44 */
    uint32_t isp_merge_scale_y;         /* 0x48 */
    uint32_t rgn_header_size;           /* 0x4C */
    uint32_t isp_mtile_size;            /* 0x50 */
    uint32_t padding;                   /* 0x54 */
} PVR_FWIF_HWRTDATA_COMMON;

typedef struct {
    uint64_t pm_mlist_dev_addr;             /* 0x000 */
    uint64_t vce_cat_base[4];               /* 0x008 */
    uint64_t vce_last_cat_base[4];          /* 0x028 */
    uint64_t te_cat_base[4];                /* 0x048 */
    uint64_t te_last_cat_base[4];           /* 0x068 */
    uint64_t alist_cat_base;                /* 0x088 */
    uint64_t alist_last_cat_base;           /* 0x090 */
    uint64_t pm_alist_stack_pointer;        /* 0x098 */
    uint32_t pm_mlist_stack_pointer;        /* 0x0A0 */
    uint32_t hwrt_data_common_fw_addr;      /* 0x0A4 */
    uint32_t hwrt_data_flags;               /* 0x0A8 */
    uint32_t state;                         /* 0x0AC */
    uint32_t freelists_fw_addr[PVR_FW_MAX_FREELISTS];    /* 0x0B0 */
    uint32_t freelist_hwr_snapshot[PVR_FW_MAX_FREELISTS];/* 0x0BC */
    uint64_t vheap_table_dev_addr;          /* 0x0C8 */
    PVR_FWIF_RTA_CTL rta_ctl;               /* 0x0D0 (32 B) */
    uint64_t tail_ptrs_dev_addr;            /* 0x0F0 */
    uint64_t macrotile_array_dev_addr;      /* 0x0F8 */
    uint64_t rgn_header_dev_addr;           /* 0x100 */
    uint64_t rtc_dev_addr;                  /* 0x108 */
    uint32_t owner_geom_not_used_by_host;   /* 0x110 */
    uint32_t geom_caches_need_zeroing;      /* 0x114 */
    uint8_t  pad_to_cleanup[40];            /* 0x118..0x13F (aligns cleanup_state to 0x140 = 320) */
    PVR_FWIF_CLEANUP_CTL cleanup_state;     /* 0x140 (8 B) */
    uint8_t  pad_tail[56];                  /* 0x148..0x17F (total 384 B) */
} PVR_FWIF_HWRTDATA;

/* 6. Client CCB Command Header (40 bytes) */
typedef struct {
    uint16_t return_data_index;
    uint16_t pad0[3];
    uint32_t cycles_prediction;
    uint32_t pad1;
    uint64_t deadline;
} PVR_FWIF_WORKEST_KICK_DATA;

typedef struct {
    uint32_t cmd_type;                      /* 0x00 */
    uint32_t cmd_size;                      /* 0x04 */
    uint32_t ext_job_ref;                   /* 0x08 */
    uint32_t int_job_ref;                   /* 0x0C */
    PVR_FWIF_WORKEST_KICK_DATA work_est;    /* 0x10 (24 B) */
} PVR_FWIF_CCB_CMD_HEADER;

/* 6b. Client CCB Compute (CDM) Command Payload (96 bytes, exact v1 FWIF ABI) */
typedef struct {
    uint32_t frame_num;
    uint32_t pad0;                          /* aligns following regs to 8 bytes */
} PVR_FWIF_CMD_COMMON;

typedef struct {
    uint64_t tpu_border_colour_table;       /* +0x00: dev_addr >> 2 (CR_TPU_BORDER_COLOUR_TABLE_CDM) */
    uint64_t cdm_cb_queue;                  /* +0x08 */
    uint64_t cdm_cb_base;                   /* +0x10 */
    uint64_t cdm_cb;                        /* +0x18 */
    uint64_t cdm_ctrl_stream_base;          /* +0x20: 40-bit GPU VA (4B aligned) */
    uint64_t cdm_context_state_base_addr;   /* +0x28: 40-bit GPU VA (16B aligned) */
    uint32_t tpu;                           /* +0x30 */
    uint32_t cdm_resume_pds1;               /* +0x34 */
    uint32_t cdm_item;                      /* +0x38 */
    uint32_t compute_cluster;               /* +0x3C */
    uint32_t tpu_tag_cdm_ctrl;              /* +0x40 */
    uint32_t padding;                       /* +0x44 */
} PVR_FWIF_CDM_REGS;

typedef struct {
    PVR_FWIF_CMD_COMMON cmn;                /* +0x00 (8 B) */
    PVR_FWIF_CDM_REGS regs;                 /* +0x08 (72 B) */
    uint32_t flags;                         /* +0x50 */
    uint32_t num_temp_regions;              /* +0x54 */
    uint32_t stream_start_offset;           /* +0x58 */
    uint32_t execute_count;                 /* +0x5C (total 96 B) */
} PVR_FWIF_CMD_COMPUTE;

/* Rogue CDM control stream packet helpers (cdm.xml) */
#define PVR_CDMCTRL_STREAM_LINK0(va)        (0x40000000u | (uint32_t)(((uint64_t)(va) >> 32) & 0xFFu))
#define PVR_CDMCTRL_STREAM_LINK1(va)        ((uint32_t)((uint64_t)(va) & 0xFFFFFFFCu))
#define PVR_CDMCTRL_STREAM_TERMINATE        0x80000000u

/* 7. Kernel CCB Kick / MMU / Cleanup / Power Data Packets (88-byte KCCB command) */
typedef struct {
    uint32_t context_fw_addr;               /* 0x00 */
    uint32_t client_woff_update;            /* 0x04 */
    uint32_t client_wrap_mask_update;       /* 0x08 */
    uint32_t num_cleanup_ctl;               /* 0x0C */
    uint32_t cleanup_ctl_fw_addr[PVR_FW_MAX_CLEANUP_CTLS]; /* 0x10 (12 B) */
    uint32_t work_est_cmd_header_offset;    /* 0x1C */
} PVR_FWIF_KCCB_KICK_DATA;

typedef struct {
    PVR_FWIF_KCCB_KICK_DATA geom;           /* 0x00 */
    PVR_FWIF_KCCB_KICK_DATA frag;           /* 0x20 */
} PVR_FWIF_KCCB_COMBINED_KICK_DATA;

typedef struct {
    uint32_t cache_flags;
    uint32_t mmu_cache_sync_fw_addr;
    uint32_t mmu_cache_sync_update_value;
} PVR_FWIF_KCCB_MMUCACHE_DATA;

typedef struct {
    uint32_t cleanup_type;
    uint32_t fw_addr;
} PVR_FWIF_KCCB_CLEANUP_DATA;

typedef struct {
    uint32_t pow_type;
    uint32_t arg;
} PVR_FWIF_KCCB_POW_DATA;

typedef struct {
    uint32_t cmd_type;                      /* 0x00 */
    uint32_t kccb_flags;                    /* 0x04 */
    union {
        PVR_FWIF_KCCB_KICK_DATA kick;
        PVR_FWIF_KCCB_COMBINED_KICK_DATA combined_kick;
        PVR_FWIF_KCCB_MMUCACHE_DATA mmu_cache;
        PVR_FWIF_KCCB_CLEANUP_DATA cleanup;
        PVR_FWIF_KCCB_POW_DATA pow;
        uint8_t raw[80];
    } data;                                 /* 0x08 (80 B -> total 88 B) */
} PVR_FWIF_KCCB_CMD;

/* Portable Client CCB ring writer */
typedef struct {
    PVR_FWIF_CCCB_CTL *ctrl;
    uint8_t *buf;
    uint32_t size;
    uint32_t wrap_mask;
    uint32_t write_offset;
    uint32_t pending_start;
} PVR_CCCB_WRITER;

/*
 * Reset CCCB writer & shared control block to offset 0 (expej reset-cccb-offset.patch).
 * size_bytes must be a power of two >= 4096.
 */
bool PvrCccbInit(PVR_CCCB_WRITER *w, PVR_FWIF_CCCB_CTL *ctrl, uint8_t *buf, uint32_t size_bytes);

/* Free bytes currently available in CCCB (conservative against ctrl->read_offset). */
uint32_t PvrCccbFreeSpace(const PVR_CCCB_WRITER *w);

/* Check if a contiguous or wrapped sequence of seq_bytes fits without overwriting unread data. */
bool PvrCccbCmdSeqFits(const PVR_CCCB_WRITER *w, uint32_t seq_bytes);

/* Append a command header + payload (8-byte aligned), inserting PADDING if wrapping end-of-ring. */
bool PvrCccbAppendCmd(
    PVR_CCCB_WRITER *w,
    uint32_t cmd_type,
    uint32_t ext_job_ref,
    uint32_t int_job_ref,
    const void *payload,
    uint32_t payload_bytes);

/* Append a FENCE / FENCE_PR or UPDATE UFO command. */
bool PvrCccbAppendFence(PVR_CCCB_WRITER *w, uint32_t ufo_fw_addr, uint32_t expected_val, bool is_pr);
/* One FENCE command checking count UFOs (each for expected_val). */
bool PvrCccbAppendFences(PVR_CCCB_WRITER *w, const uint32_t *ufo_fw_addrs, uint32_t count, uint32_t expected_val, bool is_pr);
bool PvrCccbAppendUpdate(PVR_CCCB_WRITER *w, uint32_t ufo_fw_addr, uint32_t update_val);

/* Pad write_offset to 16-byte alignment and return new client_woff_update for KCCB KICK. */
uint32_t PvrCccbFinishSeq(PVR_CCCB_WRITER *w);

/* Firmware structure initializers */
void PvrFwifInitMemContext(PVR_FWIF_FWMEMCONTEXT *ctx, uint64_t pc_phys_addr);

void PvrFwifInitCommonContext(
    PVR_FWIF_FWCOMMONCONTEXT *ctx,
    uint32_t ccbctl_fw_addr,
    uint32_t ccb_fw_addr,
    uint32_t ctx_state_fw_addr,
    uint32_t fw_mem_ctx_fw_addr,
    uint32_t dm,
    uint32_t priority,
    uint32_t server_ctx_id,
    uint32_t max_deadline_ms);

void PvrFwifInitFreeList(
    PVR_FWIF_FREELIST *fl,
    uint64_t base_dev_addr,
    uint32_t init_pages,
    uint32_t max_pages,
    uint32_t grow_pages,
    uint32_t freelist_id);

void PvrFwifInitHwrtData(
    PVR_FWIF_HWRTDATA *rt,
    uint32_t hwrt_common_fw_addr,
    uint32_t local_fl_fw_addr,
    uint32_t global_fl_fw_addr,
    uint64_t pm_mlist_dev_addr,
    uint64_t vheap_table_dev_addr,
    uint64_t tail_ptrs_dev_addr,
    uint64_t macrotile_array_dev_addr,
    uint64_t rgn_header_dev_addr,
    uint64_t rtc_dev_addr,
    uint32_t max_rts);

/* KCCB v1 88-byte command builders (slot_bytes must be >= PVR_FW_KCCB_CMD_BYTES) */
bool PvrFwKccbBuildKick(
    void *slot,
    uint32_t slot_bytes,
    uint32_t ctx_fw_addr,
    uint32_t client_woff,
    uint32_t client_wrap_mask,
    uint32_t hwrt_cleanup_fw_addr);

bool PvrFwKccbBuildCombinedGeomFragKick(
    void *slot,
    uint32_t slot_bytes,
    uint32_t geom_ctx_fw_addr,
    uint32_t geom_woff,
    uint32_t geom_wrap_mask,
    uint32_t frag_ctx_fw_addr,
    uint32_t frag_woff,
    uint32_t frag_wrap_mask,
    uint32_t hwrt_cleanup_fw_addr,
    bool frag_is_pr_only);

bool PvrFwKccbBuildMmuCache(
    void *slot,
    uint32_t slot_bytes,
    uint32_t cache_flags,
    uint32_t mmu_sync_fw_addr,
    uint32_t mmu_sync_val);

bool PvrFwKccbBuildCleanup(
    void *slot,
    uint32_t slot_bytes,
    uint32_t cleanup_type,
    uint32_t object_fw_addr);

bool PvrFwKccbBuildPowOff(void *slot, uint32_t slot_bytes, bool forced);
bool PvrFwKccbBuildPowForcedIdle(void *slot, uint32_t slot_bytes, uint32_t req_type);

#ifdef __cplusplus
}
#endif
