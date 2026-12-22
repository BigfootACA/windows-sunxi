#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <TraceLoggingProvider.h>
extern "C" {
#include <dispmprt.h>
#include "../../../lib/sunxi_common/sunxi_log.h"
#include "edid.h"
#include "surface.h"
}
#include "handoff.h"
#include "../sunxi_gpu_features.h"
#include "../gpu/gpu_backend.hxx"
#include "../gpu/gpu_accel_clients.hxx"
#include "hotplug/sunxi_hotplug_windows.h"
#include "pipeline.hxx"
#include "dp_alt.hxx"
#include "de352_hw_planes.hxx"
#include "de352_awonder.hxx"
#include "hdmi_audio_provider.hxx"

#define DOD_MAX_OUTPUTS 3u
#define DOD_MAX_SOURCES 2u

struct OutputSlot {
    DOD_OUTPUT_KIND Kind;
    bool Present;
    bool IsGopOutput;
    bool Connected;
    bool IsHdmi;
    bool DpmsOn;
    bool NeedsInitSeq;
    ULONG AcpiUid;
    D3DDDI_VIDEO_PRESENT_SOURCE_ID BoundSource;
    D3DDDI_VIDEO_PRESENT_SOURCE_ID HwBoundSource;
    DOD_TIMING CurrentTiming;
    DOD_TIMING Modes[DOD_MAX_MODES];
    ULONG ModeCount;
    UINT64 EdidGeneration;
    UCHAR Edid[512];
    SIZE_T EdidLength;
    DOD_EDID_COLOR_CAPS ColorCaps;
    DOD_EDID_VRR_CAPS VrrCaps;
    DOD_HDMI_COLOR_STATE ActiveColor;
};

struct SourceSlot {
    DOD_LAYOUT Layout;
    SUNXI_FB_ALLOC AllocFb;
    BYTE *Pixels;
    SIZE_T Bytes;
    ULONGLONG ActivePhys;
    bool ActiveTfbc16x4;
    bool ActiveTfbcRgba;
    bool UsingGopFb;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION ActiveRotation;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION RawRotation;
    bool SourceRotated;
    ULONG TargetWidth;
    ULONG TargetHeight;
    volatile LONG Visible;
    volatile LONG Committed;
    volatile LONG PresentLogged;
    volatile LONG CursorLogged;
    SUNXI_HW_CURSOR Cursor;
    SUNXI_HW_GAMMA Gamma;
    SUNXI_DE352_AWONDER_STATE Awonder;
    DE352_PLANE_DESC Overlays[DE352_MAX_PLANES_PER_DISP];
    ULONG OverlayCount;
};

struct Adapter {
    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxg;
    DOD_HANDOFF Firmware;
    DXGK_DISPLAY_INFORMATION GopPost;
    DXGK_DISPLAY_INFORMATION Post;
    EX_RUNDOWN_REF Access;

    BYTE *GopPixels;
    SIZE_T GopBytes;
    DOD_TIMING GopTiming;

    volatile LONG Started, AdapterD0;
    volatile LONG ModesetSelfTestDone;
    bool RundownComplete;
    bool WindowsValidated;
    bool HpdActive;
    bool HpdResumePending;
    bool RenderDriverMode;

    /* Contiguous WC Local VRAM/Scanout segment for WDDM 1.3 Primary allocations */
    PVOID VramVa;
    PHYSICAL_ADDRESS VramPhys;
    SIZE_T VramBytes;

    /* Software 60 Hz VSync timer for WDDM 1.3 CRTC VSync interrupt pacing */
    KTIMER VsyncTimer;
    KDPC VsyncDpc;
    volatile LONG VsyncEnabled;
    volatile LONG VsyncTimerInit;

    /* Deferred/periodic WDDM fence re-notify timer (prevents lost tail DMA_COMPLETED) */
    KTIMER FenceTimer;
    KDPC FenceDpc;
    volatile LONG FenceTimerInit;
    volatile LONG FenceTimerRunning;
    volatile LONG FenceSubmitGen;
    volatile LONG FenceIdleTicks;
    /* One-shot timer for duration-held video engine tracking packets (Nodes 3/4) */
    KTIMER TrackDurationTimer;
    KDPC TrackDurationDpc;
    volatile LONG TrackDurationTimerInit;
    /*
     * Per-node DMA fences of THIS adapter (were globals g_WddmNodeLast*: a
     * second adapter instance, or a stopped one's late DPC, could then report
     * another instance's fence; task 11, bugcheck 0x119 (1, 0x12, 0x12) right
     * after an adapter start). Index = WDDM node ordinal (kWddmEngineNodeCount).
     */
    volatile LONG NodeLastSubmitted[6];
    volatile LONG NodeLastCompleted[6];
    /*
     * A preemption request that arrived while a deferred zero-copy present
     * was still queued on the node (task 11: reporting it at once declared
     * that job preempted, and its later completion was a cancelled fence ->
     * 0x119/1). ZcWorker reports it once the node's queue is empty.
     */
    volatile LONG PreemptPending[6];
    volatile LONG PreemptFence[6];
    volatile LONG PreemptEngine[6];
    volatile LONG PreemptInProgress[6];

    ULONG RegistryFeatureMask;
    ULONG FeatureMask;

    KMUTEX Lifecycle;

    OutputSlot Outputs[DOD_MAX_OUTPUTS];
    ULONG OutputCount;
    ULONG HdmiTargetId;
    ULONG DpTargetId;
    ULONG DsiTargetId;

    SourceSlot Sources[DOD_MAX_SOURCES];
    ULONG SourceCount;

    SUNXI_PIPELINE Pipe;
    SUNXI_GPU_BACKEND Gpu;
    SUNXI_GPU_ACCEL_CLIENTS Accel;  /* G2D and video engine, bound when their drivers are present */
    SUNXI_HOTPLUG *Hotplug;
    SUNXI_DP_ALT_CLIENT DpAlt;
    SUNXI_HDMI_AUDIO_PROVIDER HdmiAudio;

    WCHAR AdapterName[128];
    WCHAR ChipType[128];
};

NTSTATUS APIENTRY Supported(HANDLE, DXGKARG_ISSUPPORTEDVIDPN *);
NTSTATUS APIENTRY EnumModes(HANDLE, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *);
NTSTATUS APIENTRY Commit(HANDLE, const DXGKARG_COMMITVIDPN *);
NTSTATUS APIENTRY RecommendMonitor(HANDLE, const DXGKARG_RECOMMENDMONITORMODES *);
NTSTATUS APIENTRY UpdatePath(HANDLE, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *);

void ProbeStageB(Adapter *a);
void StopStageB(Adapter *a);

/* The driver object and service registry path from DriverEntry. */
extern PDRIVER_OBJECT g_SunxiDriverObject;
extern WCHAR g_SunxiServiceRegPath[260];
void RefreshOutputModes(Adapter *a, ULONG targetId);
void RefreshAllOutputModes(Adapter *a);
NTSTATUS ApplyOutputMode(
    Adapter *a,
    ULONG targetId,
    ULONG sourceId,
    const DOD_TIMING &mode,
    ULONGLONG phys,
    ULONG pitch,
    ULONG *outPllReg);
NTSTATUS SetOutputDpms(Adapter *a, ULONG targetId, bool on);
void MaybeRunModesetSelfTest(Adapter *a);
NTSTATUS ReapplySourcePlanes(Adapter *a, ULONG sourceId);

struct LifecycleGuard {
    KMUTEX *lock;
    explicit LifecycleGuard(Adapter *a) : lock(&a->Lifecycle) {
        KeWaitForSingleObject(lock, Executive, KernelMode, FALSE, nullptr);
    }
    ~LifecycleGuard() { KeReleaseMutex(lock, FALSE); }
};
