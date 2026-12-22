#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../dod/edid.h"
#include "pvr_bvnc.h"
#include "pvr_fw.h"
#include "pvr_ccb.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PowerVR Rogue / BXM-4-64 (36.56.104.183) MIPS Firmware Boot & v1 FWIF ABI.
 *
 * Clean-room implementation matching upstream drm/imagination v1 FWIF
 * (rogue_36.56.104.183_v1.fw) as used by expej-mesa / expej-packaging.
 */

/* MIPS FW heap layout (16 MiB @ 0xC0000000, top 192 KiB config space) */
#define PVR_MIPS_FW_HEAP_BASE           0xC0000000u
#define PVR_MIPS_FW_HEAP_SHIFT          24u
#define PVR_MIPS_FW_HEAP_SIZE           (1u << PVR_MIPS_FW_HEAP_SHIFT)
#define PVR_MIPS_FW_OFFSET_MASK         (PVR_MIPS_FW_HEAP_SIZE - 1u)
#define PVR_MIPS_FW_RESERVED_SIZE       0x00100000u /* 1 MiB */
#define PVR_MIPS_FW_CONFIG_GRANULARITY  0x00010000u /* 64 KiB */
#define PVR_MIPS_FW_CONFIG_OFFSET       (PVR_MIPS_FW_HEAP_SIZE - 3u * PVR_MIPS_FW_CONFIG_GRANULARITY)
#define PVR_MIPS_FWIF_CONN_CTL_OFF      (PVR_MIPS_FW_CONFIG_OFFSET + 0x00000u)
#define PVR_MIPS_FWIF_OSINIT_OFF        (PVR_MIPS_FW_CONFIG_OFFSET + 0x10000u)
#define PVR_MIPS_FWIF_SYSINIT_OFF       (PVR_MIPS_FW_CONFIG_OFFSET + 0x20000u)

/* MIPS 4 KiB page table (4096 PTEs = 16 KiB = 4 pages) */
#define PVR_MIPS_PAGE_SHIFT             12u
#define PVR_MIPS_PAGE_SIZE              4096u
#define PVR_MIPS_PT_MAX_PAGES           4u
#define PVR_MIPS_PT_ENTRIES             (PVR_MIPS_FW_HEAP_SIZE >> PVR_MIPS_PAGE_SHIFT)
#define PVR_MIPS_PT_BYTES               (PVR_MIPS_PT_ENTRIES * 4u)

/* MIPS EntryLo / PTE encoding */
#define PVR_MIPS_PTE_GLOBAL             (1u << 0)
#define PVR_MIPS_PTE_VALID              (1u << 1)
#define PVR_MIPS_PTE_DIRTY              (1u << 2)
#define PVR_MIPS_PTE_CACHE_SHIFT        3u
#define PVR_MIPS_PTE_CACHE_WT           1u /* Write-through (>32-bit physical bus) */
#define PVR_MIPS_PTE_CACHE_UC           2u /* Uncached (shared host/FW structures) */
#define PVR_MIPS_PTE_CACHE_WB           3u /* Write-back (32-bit physical bus) */
#define PVR_MIPS_PTE_PFN_SHIFT          6u
#define PVR_MIPS_PTE_PFN_MASK_32        0x03FFFFC0u
#define PVR_MIPS_PTE_PFN_MASK_GT32      0x3FFFFFC0u

/* MIPS wrapper remap input physical windows */
#define PVR_MIPS_BOOT_REMAP_IN          0x1FC00000u
#define PVR_MIPS_DATA_REMAP_IN          0x1FC01000u
#define PVR_MIPS_CODE_REMAP_IN          0x1FC02000u
#define PVR_MIPS_REMAP_LOG2_SIZE        12u
#define PVR_MIPS_REGISTERS_VBASE        0xCF800000u
#define PVR_MIPS_WRAPPER_CFG_MICROMIPS  0x00010000u
#define PVR_MIPS_BOOT_STAGE_OFFSET      0x400u

/* Rogue GPU virtual heap base addresses programmed into SYSINIT */
#define PVR_ROGUE_PDSCODEDATA_HEAP_BASE 0xDA00000000ULL
#define PVR_ROGUE_USCCODE_HEAP_BASE     0xE000000000ULL

/* Rogue CR boot / reset / SLC / AXI-ACE / MTS registers & masks */
#define PVR_CR_SOFT_RESET_PBE2_XE_MASK  0xFFEFFFFFFFFFFC3DULL
#define PVR_CR_SOFT_RESET_STD_MASK      0x00E7FFFFFFFFFC3DULL
#define PVR_CR_SOFT_RESET_RASCALDUSTS   0x000001F8E0000000ULL
#define PVR_CR_SOFT_RESET_GARTEN        0x0000000100000000ULL
#define PVR_CR_SOFT_RESET2              0x0108u
#define PVR_CR_SOFT_RESET2_MASK         0x00000000001FFFFFULL
#define PVR_CR_SYS_BUS_SECURE           0xA100u

#define PVR_CR_SIDEKICK_IDLE            0x03C8u
#define PVR_CR_MARS_IDLE                0x08F8u
#define PVR_CR_MARS_IDLE_CPU_EN         0x00000002u
#define PVR_CR_MARS_IDLE_MH_SYSARB0_EN  0x00000004u
#define PVR_CR_MTS_BGCTX_THREAD0_DM_ASSOC  0x0B30u
#define PVR_CR_MTS_INTCTX_THREAD0_DM_ASSOC 0x0B40u
#define PVR_CR_BIF_READS_EXT_STATUS     0x1320u
#define PVR_CR_BIF_READS_EXT_MASK       0x0FFFFFFFu
#define PVR_CR_BIFPM_READS_EXT_STATUS   0x1338u
#define PVR_CR_BIFPM_READS_EXT_MASK     0x0000FFFFu
#define PVR_CR_BIFPM_STATUS_MMU         0x1350u
#define PVR_CR_BIF_STATUS_MMU           0x1358u
#define PVR_CR_BIF_STATUS_MMU_MASK      0x000000FFu
#define PVR_CR_SLC_CTRL_MISC            0x3800u
#define PVR_CR_SLC_STATUS1              0x3870u
#define PVR_CR_SLC_STATUS1_MASK         0x800003FF03FFFFFFULL

/* rogue_fwif_sysdata::pow_state (at offset 0x08 of SysData) */
#define PVR_FWIF_SYSDATA_POW_STATE_OFF  8u
#define PVR_FWIF_POW_OFF                0u
#define PVR_FWIF_POW_ON                 1u
#define PVR_FWIF_POW_FORCED_IDLE        2u
#define PVR_FWIF_POW_IDLE               3u
#define PVR_CR_SLC_CTRL_MISC_BYPASS_BC  0x00000001u
#define PVR_CR_SLC_CTRL_MISC_PSG_HAZARD 0x00000002u
#define PVR_CR_SLC_CTRL_MISC_PVR_HASH1  0x00200000u

#define PVR_CR_AXI_ACE_LITE_CONFIG      0x38C0u
#define PVR_CR_AXI_ACE_OUTER_CACHE_VAL  \
    ((3ULL << 8) | (3ULL << 10) | (2ULL << 12) | (2ULL << 14) | \
     (2ULL << 16) | (2ULL << 22) | (2ULL << 26) | (2ULL << 30))

#define PVR_CR_MULTICORE_SYSTEM         0xF308u
#define PVR_CR_MULTICORE_SYSTEM_MASK    0x0000000Fu

/* KCCB return slot flags & MTS GP kick (PVR_KCCB_CMD_HEALTH_CHECK comes from pvr_ccb.h) */
#define PVR_KCCB_RTN_NO_RESPONSE        0x0u
#define PVR_KCCB_RTN_CMD_EXECUTED       (1u << 0)
#define PVR_KCCB_RTN_CLEANUP_BUSY       (1u << 1)
#define PVR_KCCB_RTN_POLL_FAILURE       (1u << 2)
#define PVR_MTS_SCHEDULE_DM_GP          0x0u

/* FW boot stage markers written by MIPS bootloader at boot_data + 0x400 */
typedef enum {
    PvrFwBootNotStarted      = 0,
    PvrFwBootBldrStarted     = 1,
    PvrFwBootCacheDone       = 2,
    PvrFwBootTlbDone         = 3,
    PvrFwBootMainStarted     = 4,
    PvrFwBootAlignChecksDone = 5,
    PvrFwBootInitDone        = 6,
} PVR_FW_BOOT_STAGE;

/*
 * MIPS bootloader configuration structure at data_buf + boot_data_entry.alloc_offset.
 * Matches struct rogue_mipsfw_boot_data.
 */
typedef struct {
    uint64_t stack_phys_addr;
    uint64_t reg_base;
    uint64_t pt_phys_addr[PVR_MIPS_PT_MAX_PAGES];
    uint32_t pt_log2_page_size;
    uint32_t pt_num_pages;
    uint32_t reserved1;
    uint32_t reserved2;
} PVR_MIPS_BOOT_DATA;

/* Binary-exact upstream v1 FWIF structures */
#define PVR_FWIF_DM_MAX                    9u
#define PVR_FWIF_NUM_OPP_VALUES            16u
#define PVR_FWIF_COMPCHECKS_LAYOUT_VERSION 3u
#define PVR_FWIF_MAX_NUM_OS                8u
#define PVR_FWIF_MAX_THREAD_NUM            2u
#define PVR_FWIF_SLR_LOG_ENTRIES           10u
#define PVR_FWIF_TRACE_DEFAULT_DWORDS      12000u
#define PVR_FWIF_TIME_CORR_ARRAY_SIZE      256u

/* Global firmware init config flags (rogue_fwif_sysdata::config_flags, offset 0x00) */
#define PVR_FWIF_INICFG_CTXSWITCH_MODE_RAND       (1u << 0)
#define PVR_FWIF_INICFG_CTXSWITCH_SRESET_EN       (1u << 1)
#define PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT   16u
#define PVR_FWIF_INICFG_CTXSWITCH_PROFILE_FAST    (1u << PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT)
#define PVR_FWIF_INICFG_CTXSWITCH_PROFILE_MEDIUM  (2u << PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT)
#define PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SLOW    (3u << PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT)
#define PVR_FWIF_INICFG_CTXSWITCH_PROFILE_NODELAY (4u << PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT)
#define PVR_FWIF_INICFG_CTXSWITCH_PROFILE_MASK    (7u << PVR_FWIF_INICFG_CTXSWITCH_PROFILE_SHIFT)

/* Per-OS firmware context-switch flags (PVR_FWIF_OSDATA::fw_os_config_flags, offset 0x00) */
#define PVR_FWIF_INICFG_OS_CTXSWITCH_TDM_EN       (1u << 0)
#define PVR_FWIF_INICFG_OS_CTXSWITCH_GEOM_EN      (1u << 1)
#define PVR_FWIF_INICFG_OS_CTXSWITCH_FRAG_EN      (1u << 2)
#define PVR_FWIF_INICFG_OS_CTXSWITCH_CDM_EN       (1u << 3)
#define PVR_FWIF_INICFG_OS_LOW_PRIO_CS_TDM        (1u << 4)
#define PVR_FWIF_INICFG_OS_LOW_PRIO_CS_GEOM       (1u << 5)
#define PVR_FWIF_INICFG_OS_LOW_PRIO_CS_FRAG       (1u << 6)
#define PVR_FWIF_INICFG_OS_LOW_PRIO_CS_CDM        (1u << 7)
#define PVR_FWIF_INICFG_OS_CTXSWITCH_GFX_CDM      \
    (PVR_FWIF_INICFG_OS_CTXSWITCH_GEOM_EN |       \
     PVR_FWIF_INICFG_OS_CTXSWITCH_FRAG_EN |       \
     PVR_FWIF_INICFG_OS_CTXSWITCH_CDM_EN)

typedef struct {
    uint32_t connection_fw_state;
    uint32_t connection_os_state;
    uint32_t alive_fw_token;
    uint32_t alive_os_token;
} PVR_FWIF_CONNECTION_CTL;

typedef struct {
    uint32_t layout_version;
    uint32_t pad0;
    uint64_t bvnc;
} PVR_FWIF_COMPCHECKS_BVNC;

typedef struct {
    uint8_t os_count_support;
    uint8_t padding[7];
} PVR_FWIF_INIT_OPTIONS;

typedef struct {
    PVR_FWIF_COMPCHECKS_BVNC hw_bvnc;
    PVR_FWIF_COMPCHECKS_BVNC fw_bvnc;
    uint32_t fw_processor_version;
    uint32_t ddk_version;
    uint32_t ddk_build;
    uint32_t build_options;
    PVR_FWIF_INIT_OPTIONS init_options;
    uint32_t updated;
    uint32_t padding;
} PVR_FWIF_COMPCHECKS;

typedef struct {
    uint32_t kernel_ccbctl_fw_addr;
    uint32_t kernel_ccb_fw_addr;
    uint32_t kernel_ccb_rtn_slots_fw_addr;
    uint32_t firmware_ccbctl_fw_addr;
    uint32_t firmware_ccb_fw_addr;
    uint32_t work_est_firmware_ccbctl_fw_addr;
    uint32_t work_est_firmware_ccb_fw_addr;
    uint32_t hwr_info_buf_ctl_fw_addr;
    uint32_t hwr_debug_dump_limit;
    uint32_t fw_os_data_fw_addr;
    PVR_FWIF_COMPCHECKS rogue_comp_checks;
} PVR_FWIF_OSINIT;

typedef struct {
    uint32_t buffer_fw_addr;
    uint32_t left_size_in_regs;
} PVR_FWIF_SIGBUF_CTL;

typedef struct {
    uint32_t volt;
    uint32_t freq;
} PVR_FWIF_PDVFS_OPP_ENTRY;

typedef struct {
    PVR_FWIF_PDVFS_OPP_ENTRY opp_values[PVR_FWIF_NUM_OPP_VALUES];
    uint32_t min_opp_point;
    uint32_t max_opp_point;
} PVR_FWIF_PDVFS_OPP;

typedef struct {
    uint64_t dev_addr;
    uint32_t fw_addr;
    uint32_t padding;
} PVR_FWIF_DMA_ADDR;

typedef struct {
    uint32_t buffer_fw_addr;
    uint32_t size_in_dwords;
} PVR_FWIF_COUNTER_DUMP_CTL;

typedef struct {
    uint16_t block_id;
    uint16_t num_counters;
    uint16_t num_blocks;
    uint16_t reserved;
} PVR_FWIF_HWPERF_BVNC_BLOCK;

typedef struct {
    char bvnc_string[24];
    uint32_t bvnc_km_feature_flags;
    uint16_t num_bvnc_blocks;
    uint16_t bvnc_gpu_cores;
    PVR_FWIF_HWPERF_BVNC_BLOCK bvnc_blocks[16];
} PVR_FWIF_HWPERF_BVNC;

typedef struct {
    uint64_t fault_phys_addr;
    uint64_t pds_exec_base;
    uint64_t usc_exec_base;
    uint64_t fbcdc_state_table_base;
    uint64_t fbcdc_large_state_table_base;
    uint64_t texture_heap_base;
    uint64_t hw_perf_filter;
    uint64_t slc3_fence_dev_addr;
    uint32_t tpu_trilinear_frac_mask[4];
    PVR_FWIF_SIGBUF_CTL sigbuf_ctl[PVR_FWIF_DM_MAX];
    PVR_FWIF_PDVFS_OPP pdvfs_opp_info;
    PVR_FWIF_DMA_ADDR coremem_data_store;
    PVR_FWIF_COUNTER_DUMP_CTL counter_dump_ctl;
    uint32_t filter_flags;
    uint32_t runtime_cfg_fw_addr;
    uint32_t trace_buf_ctl_fw_addr;
    uint32_t fw_sys_data_fw_addr;
    uint32_t gpu_util_fw_cb_ctl_fw_addr;
    uint32_t reg_cfg_fw_addr;
    uint32_t hwperf_ctl_fw_addr;
    uint32_t align_checks;
    uint32_t initial_core_clock_speed;
    uint32_t active_pm_latency_ms;
    uint32_t firmware_started;          /* Set non-zero by FW after init */
    uint32_t marker_val;
    uint32_t firmware_started_timestamp;
    uint32_t jones_disable_mask;
    uint32_t firmware_perf;
    uint32_t core_clock_rate_fw_addr;
    uint32_t gpio_validation_mode;
    PVR_FWIF_HWPERF_BVNC bvnc_km_feature_flags;
    uint32_t tfbc_compression_control;
} PVR_FWIF_SYSINIT;

typedef struct {
    uint32_t active_pm_latency_ms;
    uint32_t runtime_cfg_flags;
    uint32_t active_pm_latency_persistant;
    uint32_t core_clock_speed;
    uint32_t default_dusts_num_init;
    uint32_t phr_mode;
    uint32_t hcs_deadline_ms;
    uint32_t wdg_period_us;
    uint32_t osid_priority[PVR_FWIF_MAX_NUM_OS];
    uint32_t hwperf_buf_fw_addr;
    uint32_t padding;
} PVR_FWIF_RUNTIME_CFG;

typedef struct {
    uint64_t timestamp;
    uint32_t fw_ctx_addr;
    uint32_t num_ufos;
    char ccb_name[30];
    char padding[2];
} PVR_FWIF_SLR_ENTRY;

typedef struct {
    uint32_t fw_os_config_flags;
    uint32_t fw_sync_check_mark;
    uint32_t host_sync_check_mark;
    uint32_t forced_updates_requested;
    uint8_t  slr_log_wp;
    uint8_t  pad_slr[7];
    PVR_FWIF_SLR_ENTRY slr_log_first;
    PVR_FWIF_SLR_ENTRY slr_log[PVR_FWIF_SLR_LOG_ENTRIES];
    uint64_t last_forced_update_time;
    uint32_t interrupt_count[PVR_FWIF_MAX_THREAD_NUM];
    uint32_t kccb_cmds_executed;
    uint32_t power_sync_fw_addr;
    uint32_t fw_os_data_flags;
    uint32_t padding;
} PVR_FWIF_OSDATA;

typedef struct {
    char path[200];
    char info[200];
    uint32_t line_num;
    uint32_t padding;
} PVR_FWIF_FILE_INFO_BUF;

typedef struct {
    uint32_t trace_pointer;
    uint32_t trace_buffer_fw_addr;
    uint64_t trace_buffer_host_ptr; /* matches u32 *trace_buffer on 64-bit host */
    PVR_FWIF_FILE_INFO_BUF assert_buf;
} PVR_FWIF_TRACEBUF_SPACE;

typedef struct {
    uint32_t log_type;
    uint32_t pad0;
    PVR_FWIF_TRACEBUF_SPACE tracebuf[PVR_FWIF_MAX_THREAD_NUM];
    uint32_t tracebuf_size_in_dwords;
    uint32_t tracebuf_flags;
} PVR_FWIF_TRACEBUF;

typedef struct {
    uint64_t os_timestamp;
    uint64_t os_mono_timestamp;
    uint64_t cr_timestamp;
    uint64_t cr_delta_to_os_delta_kns;
    uint32_t core_clock_speed;
    uint32_t reserved;
} PVR_FWIF_TIME_CORR;

typedef struct {
    PVR_FWIF_TIME_CORR time_corr[PVR_FWIF_TIME_CORR_ARRAY_SIZE];
    uint32_t time_corr_seq_count;
    uint32_t gpu_util_flags;
    uint64_t last_word;
    uint64_t stats_counters[3];
} PVR_FWIF_GPU_UTIL_FWCB;

/* Helper to convert a MIPS FW heap offset into a MIPS FW virtual address. */
static __inline uint32_t PvrMipsOffsetToFwAddr(uint32_t fw_offset)
{
    return (fw_offset & PVR_MIPS_FW_OFFSET_MASK) | PVR_MIPS_FW_HEAP_BASE;
}

/* Returns true if a physical address falls inside the MIPS remap windows [0x1FC00000, 0x1FC04000). */
bool PvrMipsIsSensitivePhysAddr(uint64_t phys_addr);

/* Encode a single MIPS 32-bit EntryLo PTE for a 4 KiB page. */
uint32_t PvrMipsEncodePte(uint64_t phys_addr, uint32_t phys_bus_width, bool uncached);

/* Map a contiguous physical range into the 4096-entry MIPS page table. */
bool PvrMipsMapRange(
    uint32_t *pt,
    uint32_t fw_offset,
    uint64_t phys_addr,
    uint32_t size_bytes,
    uint32_t phys_bus_width,
    bool uncached);

/* Compute total section allocation sizes from a parsed PVR_FW_IMAGE layout table. */
void PvrFwComputeSectionSizes(
    const PVR_FW_IMAGE *img,
    uint32_t *out_code_size,
    uint32_t *out_data_size,
    uint32_t *out_core_code_size,
    uint32_t *out_core_data_size);

/*
 * Parse ELF32 PT_LOAD segments from a validated PVR_FW_IMAGE and load them
 * into code/data/core_code/core_data buffers according to layout entries.
 */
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
    uint32_t core_data_size);

/* Populate PVR_MIPS_BOOT_DATA at data_buf + boot_data_entry.alloc_offset. */
bool PvrMipsFillBootData(
    PVR_MIPS_BOOT_DATA *boot_data,
    uint64_t stack_phys_addr,
    uint64_t gpu_reg_phys_base,
    const uint64_t pt_phys_pages[PVR_MIPS_PT_MAX_PAGES]);

/* Populate PVR_FWIF_OSINIT with CCB/OS addresses and layout_version=3 compchecks. */
void PvrMipsInitOsInit(
    PVR_FWIF_OSINIT *osinit,
    uint32_t kccb_ctrl_fw,
    uint32_t kccb_ring_fw,
    uint32_t kccb_rtn_fw,
    uint32_t fwccb_ctrl_fw,
    uint32_t fwccb_ring_fw,
    uint32_t hwr_info_fw,
    uint32_t osdata_fw);

/* Populate PVR_FWIF_SYSINIT with fault page, heap bases, runtime_cfg, tracebuf, sysdata. */
void PvrMipsInitSysInit(
    PVR_FWIF_SYSINIT *sysinit,
    uint64_t fault_phys_addr,
    uint32_t runtime_cfg_fw,
    uint32_t trace_buf_ctl_fw,
    uint32_t sysdata_fw,
    uint32_t gpu_util_fwcb_fw,
    uint32_t coremem_data_fw,
    uint32_t core_clock_hz);

/* Build a KCCB HEALTH_CHECK command packet. */
void PvrMipsBuildHealthCheckCmd(void *cmd_slot, uint32_t slot_bytes);

#ifdef __cplusplus
}
#endif
