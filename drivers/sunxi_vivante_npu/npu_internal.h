/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#ifdef _KERNEL_MODE
#include "../../lib/sunxi_common/sunxi_npu_clock.h"
#include "../sunxi_thermal_sensor/sunxi_ths_interface.h"
#endif
#include <dispmprt.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "npu_hw.h"
#include "vip_v83.h"
#include "vip_nbg.h"
#include "sunxi_npu_compact.h"
#include "sunxi_npu_gpuva.h"
#ifdef _KERNEL_MODE
#include <bcrypt.h>
#endif

#define NPU_POOL_TAG 'upnS'
#define NPU_ALLOC_MAGIC 0x4E50414Cu
#define NPU_SEGMENT_BYTES (4u * 1024u * 1024u)
#define NPU_BUFFER_BYTES (VIP_ARENA_BYTES + NPU_SEGMENT_BYTES)
#define NPU_PAGING_BUF_BYTES (64u * 1024u)
#define NPU_APERTURE_ID 2u
#define NPU_APERTURE_BYTES (64u * 1024u * 1024u)
#define NPU_PTE_SYSTEM 8u
#define NPU_JOB_TIMEOUT_MS 1500LL
#define NPU_ENGINE_NODE_COUNT 1u
#define NPU_FAULT_BITS (VIP_INTR_AXI_BUS_ERROR | VIP_INTR_MMU_EXCEPTION)

#if defined(SUNXI_NPU_A53)
#define NPU_WDDM_VERSION DXGKDDI_WDDMv2_7
#define NPU_DDI_VERSION DXGKDDI_INTERFACE_VERSION_WDDM2_7
#else
#define NPU_WDDM_VERSION DXGKDDI_WDDMv3_1
#define NPU_DDI_VERSION DXGKDDI_INTERFACE_VERSION_WDDM3_1
#endif

typedef struct _NPU_CLOCK_STATE {
#ifdef _KERNEL_MODE
    PFILE_OBJECT File;
    SUNXI_NPU_CLOCK_INTERFACE Pep;
    KTIMER IdleTimer;
    KDPC IdleDpc;
#endif
    KSPIN_LOCK Lock;
    volatile LONG Registered;
    ULONG CurrentHz;
    BOOLEAN Busy;
    BOOLEAN Enabled, Held, Stable, RequestedIdle, Fixed;
    BOOLEAN IdlePending, TimerInit;
    BOOLEAN SawF1, SawF0, BusyIdle;
    ULONG Scale, IdleScale, RestoreScale;
    uint64_t IdleStart, LastIdle100ns, SuspendCount, ResumeCount;
    uint64_t IdleCount, RestoreCount, Errors;
} NPU_CLOCK_STATE;

typedef struct _NPU_THERMAL_STATE {
#ifdef _KERNEL_MODE
    PFILE_OBJECT File;
    PDEVICE_OBJECT Device;
    KMUTEX Lock;
#endif
    ULONGLONG LastReadTime;
    ULONGLONG LastRetryTime;
    volatile LONG LastDeciK;
    BOOLEAN Throttled;
} NPU_THERMAL_STATE;

typedef struct _NPU_ADAPTER {
    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    PUCHAR Regs;
    SIZE_T RegBytes;
    PDMA_ADAPTER Dma;
    PVOID Buffer;
    PHYSICAL_ADDRESS BusAddress;
    PUCHAR Graph;
    PHYSICAL_ADDRESS GraphAddress;
    BOOLEAN GraphCached;
    VIP_LARGE_MAP *LargeGraph;
    PUCHAR LargeImage; // Pageable, immutable, never contains input or output tensors.
    BOOLEAN LargeResume;
    VIP_NBG_INFO LargeInfo;
    SUNXI_NPU_MEMORY_INFO Memory;
    uint64_t LargeGeneration;
    UCHAR LargeDigest[32];
    VIP_NBG_INFO GraphInfo;
    BOOLEAN GraphResume;
    UCHAR GraphDigest[32];
    uint64_t GraphGeneration; // Never recycled, including after reset.
    uint64_t GraphActive;
    VIP_NBG_IMAGE *GraphImage, *GraphStandby;
    PHYSICAL_ADDRESS HighestSystemAddress;
    SUNXI_NPU_CHIP_INFO ChipInfo;
    ULONG HandoffHz; // _DSD boot contract, never a measured clock
    NPU_CLOCK_STATE Clock;
    NPU_THERMAL_STATE Thermal;
    KMUTEX HwLock;
    KEVENT IrqEvent;
    ULONG NextEventId;
    volatile LONG PendingMask;
    volatile LONG LastIrqStatus;
    ULONG LastPingIrq;
    ULONG CommandBytes;
    ULONG CommandAddress;
    ULONG Sequence;
    BOOLEAN NnInitialized;
    BOOLEAN DmaOutstanding;
    BOOLEAN DualPassVerify;
    BOOLEAN PwVerified;
    BOOLEAN PwUnsupported;
    ULONG VerifiedDepths[(SUNXI_WIDE_CHANNELS + 31u) / 32u];
    // Nonpaged, serialized by HwLock. Keep tile payloads off the kernel stack.
    VIP_COEFF_CACHE Coefficients;
    VIP_BANK_COEFF_CACHE *BankCoeffCache;
    SUNXI_QCONV_WIDE VerifyTile;
    // One reusable, CPU-only buffer. All submit paths hold HwLock.
    // Stage both passes here so the captured request stays untouched
    // on failure, including failure on the very last output byte.
    union {
        SUNXI_NPU_ESCAPE_BATCH Tiles;
        // Encoded coefficients are consumed before the first readback.
        uint32_t BankCoefficients[4096u/sizeof(uint32_t)];
        uint32_t BankCmd[0x5000u/sizeof(uint32_t)];
        UCHAR BankOutput[SUNXI_BANK_FILTERS * SUNXI_BATCH_MAX * SUNXI_QCONV_MAX_OUTPUT];
        NPU_VA_COPY Copy;
        struct {
            SUNXI_NPU_ESCAPE_WIDE Job;
            NPU_VA_OUTPUT Dest;
        } Va;
    } Work;
    volatile LONG TdrActive;
    volatile LONG SnapshotGeneration;
    SUNXI_NPU_FAULT_DIAG Snapshot;
    volatile LONG64 AxiFaults;
    volatile LONG64 MmuFaults;
    BOOLEAN V83;
    BOOLEAN VidMmVa;
    PHYSICAL_ADDRESS CpuSegment;
    volatile LONG Online;  // PnP start to stop, including runtime Dx
    volatile LONG Started; // hardware accessible in D0
    volatile LONG Removed;
    volatile LONG Faulted;
    BOOLEAN PacketActive;
    BOOLEAN PreemptPending;
    ULONG DeferredPreemption;
    ULONG LastCompletedFence;
    ULONG LastSubmittedFence;
    volatile LONG64 JobsSubmitted;
    volatile LONG64 JobsCompleted;
    volatile LONG64 FaultCount;
    // Escape repair accounting is serialized by HwLock.
    uint64_t Timeouts, BadWritebacks, Recovered, RecoveryFailed, BankFallbacks;
    ULONG LastOp, LastFailure, LastRecovery;
#ifdef SUNXI_NPU_BOARD_VERIFY
    ULONG TestCase, TestSerial;
    BOOLEAN TestDropCompletion;
#endif
} NPU_ADAPTER;

typedef struct _NPU_PROCESS {
    NPU_ADAPTER *Adapter;
    HANDLE Owner;
} NPU_PROCESS;

typedef struct _NPU_DEVICE_OBJ {
    NPU_PROCESS *Process;
    NPU_ADAPTER        *Adapter;
    HANDLE              DxgkDevice;
    uint64_t GraphGrant; // Zero on creation, accessed only while holding HwLock.
    ULONG               Flags;
} NPU_DEVICE_OBJ;

typedef struct _NPU_CONTEXT_OBJ {
    ULONG RootEntries;
    ULONG RootOffset;
    NPU_DEVICE_OBJ     *Device;
    ULONG               NodeOrdinal;
    ULONG               EngineAffinity;
    ULONG               Flags;
} NPU_CONTEXT_OBJ;

typedef struct _NPU_ALLOCATION {
    ULONG               Magic;
    ULONG               Alignment;
    SIZE_T              SizeBytes;
    struct _NPU_ALLOCATION *NextRelease;
} NPU_ALLOCATION;

/* ---------- Shared core helpers (driver.c) ---------- */

SUNXI_NPU_HW_IO MakeNpuIo(NPU_ADAPTER *a);
BOOLEAN NpuReady(NPU_ADAPTER *a);
BOOLEAN NpuAllIdle(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io);
ULONG NpuCapabilities(NPU_ADAPTER *a);
NTSTATUS NpuSynchronize(NPU_ADAPTER *a, PKSYNCHRONIZE_ROUTINE routine, PVOID ctx);
void NpuCaptureFault(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io, ULONG irq);
BOOLEAN NpuReadSnapshot(NPU_ADAPTER *a, SUNXI_NPU_FAULT_DIAG *diag);
NTSTATUS NpuSubmitPrepared(NPU_ADAPTER *a, BOOLEAN init, const SUNXI_QCONV_WIDE *conv,
                           UCHAR poison, ULONG id, uint32_t *status);
NTSTATUS NpuRunTransaction(NPU_ADAPTER *a, BOOLEAN init, const SUNXI_QCONV_WIDE *conv, UCHAR poison,
                           uint32_t *eventId, uint32_t *status);
NTSTATUS NpuExecute(NPU_ADAPTER *a, const SUNXI_QCONV_WIDE *conv, UCHAR poison,
                    uint32_t *eventId, uint32_t *status);
NTSTATUS NpuVerifyConv(NPU_ADAPTER *a, unsigned depth);
NTSTATUS NpuQConv(NPU_ADAPTER *a, SUNXI_NPU_ESCAPE_WIDE *job,
                  SUNXI_NPU_ESCAPE_BATCH *batch, UINT packetBytes);

/* Clock / thermal / power helpers (included in driver.c) */
NTSTATUS NpuClockHold(NPU_ADAPTER *a, BOOLEAN hold);
void NpuClockStable(NPU_ADAPTER *a, BOOLEAN enabled);
NTSTATUS NpuClockComponent(NPU_ADAPTER *a, const DXGKARG_QUERYADAPTERINFO *q);
NTSTATUS NpuClockSnapshot(NPU_ADAPTER *a, SUNXI_NPU_ESCAPE_CLOCK *p, UINT size);
ULONG NpuThermalReadDeciK(NPU_ADAPTER *a);
NTSTATUS NpuThermalGate(NPU_ADAPTER *a);
NTSTATUS NpuRecover(NPU_ADAPTER *a);

/* ---------- MCDM / WDDM DDIs (npu_mcdm.c) ---------- */

NTSTATUS APIENTRY NpuDdiQueryAdapterInfo(HANDLE adapter, CONST DXGKARG_QUERYADAPTERINFO *q);
NTSTATUS APIENTRY NpuDdiGetNodeMetadata(
    _In_ CONST HANDLE hAdapter,
    _In_ UINT NodeOrdinal,
    _Out_ DXGKARG_GETNODEMETADATA *pNodeMetadata);
NTSTATUS APIENTRY NpuDdiCreateDevice(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEDEVICE *pCreateDevice);
NTSTATUS APIENTRY NpuDdiDestroyDevice(_In_ CONST HANDLE hDevice);
NTSTATUS APIENTRY NpuDdiCreateContext(
    _In_ CONST HANDLE hDevice,
    _Inout_ DXGKARG_CREATECONTEXT *pCreateContext);
NTSTATUS APIENTRY NpuDdiDestroyContext(_In_ CONST HANDLE hContext);
NTSTATUS APIENTRY NpuDdiGetStandardAllocationDriverData(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pData);
NTSTATUS APIENTRY NpuDdiCreateAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEALLOCATION *pCreateAllocation);
NTSTATUS APIENTRY NpuDdiDestroyAllocation(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_DESTROYALLOCATION *pDestroy);
NTSTATUS APIENTRY NpuDdiDescribeAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_DESCRIBEALLOCATION *pDesc);
NTSTATUS APIENTRY NpuDdiOpenAllocation(
    _In_ CONST HANDLE hDevice,
    _In_ CONST DXGKARG_OPENALLOCATION *pOpen);
NTSTATUS APIENTRY NpuDdiCloseAllocation(
    _In_ CONST HANDLE hDevice,
    _In_ CONST DXGKARG_CLOSEALLOCATION *pClose);
NTSTATUS APIENTRY NpuDdiCreateProcess(HANDLE adapter, DXGKARG_CREATEPROCESS *args);
NTSTATUS APIENTRY NpuDdiDestroyProcess(HANDLE adapter, HANDLE process);
SIZE_T APIENTRY NpuDdiGetRootPageTableSize(HANDLE adapter, DXGKARG_GETROOTPAGETABLESIZE *args);
void APIENTRY NpuDdiSetRootPageTable(HANDLE adapter, const DXGKARG_SETROOTPAGETABLE *args);
NTSTATUS APIENTRY NpuDdiBuildPagingBuffer(HANDLE adapter, DXGKARG_BUILDPAGINGBUFFER *p);
NTSTATUS APIENTRY NpuDdiRender(HANDLE context, DXGKARG_RENDER *render);
NTSTATUS APIENTRY NpuDdiPatch(HANDLE adapter, const DXGKARG_PATCH *p);
NTSTATUS APIENTRY NpuDdiSubmitCommand(HANDLE adapter, const DXGKARG_SUBMITCOMMAND *p);
NTSTATUS APIENTRY NpuDdiSubmitCommandVirtual(HANDLE adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *p);
NTSTATUS APIENTRY NpuDdiPreemptCommand(HANDLE adapter, const DXGKARG_PREEMPTCOMMAND *p);
NTSTATUS APIENTRY NpuDdiQueryDependentEngineGroup(HANDLE adapter,
    DXGKARG_QUERYDEPENDENTENGINEGROUP *p);
NTSTATUS APIENTRY NpuDdiQueryEngineStatus(HANDLE adapter, DXGKARG_QUERYENGINESTATUS *p);
NTSTATUS APIENTRY NpuDdiResetFromTimeout(HANDLE adapter);
NTSTATUS APIENTRY NpuDdiRestartFromTimeout(HANDLE adapter);
NTSTATUS APIENTRY NpuDdiResetEngine(HANDLE adapter, DXGKARG_RESETENGINE *p);
NTSTATUS APIENTRY NpuDdiCollectDbgInfo(HANDLE adapter, const DXGKARG_COLLECTDBGINFO *p);
NTSTATUS APIENTRY NpuDdiQueryChildRelations(PVOID context,
    PDXGK_CHILD_DESCRIPTOR children, ULONG size);
NTSTATUS APIENTRY NpuDdiQueryChildStatus(PVOID context,
    PDXGK_CHILD_STATUS status, BOOLEAN nonDestructive);
NTSTATUS APIENTRY NpuDdiQueryDeviceDescriptor(PVOID context, ULONG uid,
    PDXGK_DEVICE_DESCRIPTOR descriptor);
NTSTATUS APIENTRY NpuDdiFormatHistoryBuffer(HANDLE context, DXGKARG_FORMATHISTORYBUFFER *p);
NTSTATUS APIENTRY NpuDdiCalibrateGpuClock(HANDLE adapter, UINT32 node, UINT32 engine,
    DXGK_GPUCLOCKDATA *clock);
VOID APIENTRY NpuDdiSetStablePowerState(HANDLE adapter, const DXGKARG_SETSTABLEPOWERSTATE *p);
NTSTATUS APIENTRY NpuDdiSetVirtualMachineData(HANDLE adapter,
    const DXGKARG_SETVIRTUALMACHINEDATA *p);

/* ---------- Escape / Graph / Bank path (npu_escape.c) ---------- */

#ifdef _KERNEL_MODE
void NpuFreeGraphImages(NPU_ADAPTER *a);
void NpuFreeLargeMap(NPU_ADAPTER *a, VIP_LARGE_MAP *map);
#endif
NTSTATUS APIENTRY NpuDdiEscape(HANDLE adapter, const DXGKARG_ESCAPE *p);
