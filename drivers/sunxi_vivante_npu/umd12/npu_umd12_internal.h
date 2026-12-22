/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Internal definitions shared across A733 D3D12 compute UMD translation units. */
#pragma once

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
typedef LONG NTSTATUS;
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WDDM2_6
#include <d3d12umddi.h>

#include "../sunxi_npu_mcdm_uapi.h"
#include "ordered_queue.h"
#include "../vip_half.h"

constexpr UINT kDescriptorSizeBytes = 64u;
constexpr UINT kMaxCmdListOps = 256u;

/* ---------- Core UMD object definitions ---------- */

struct NpuUmdAdapter {
    D3D12DDI_HRTADAPTER            hRTAdapter;
    D3D12DDI_HRTTABLE              CommandListTable;
    D3DDDI_ADAPTERCALLBACKS        Callbacks;
    SUNXI_NPU_ADAPTER_PRIVATE_DATA Info;
};

struct NpuUmdDevice {
    D3DDDICB_CREATEPAGINGQUEUE Paging;
    NpuUmdAdapter                 *Adapter;
    D3D12DDI_HRTDEVICE             hRTDevice;
    D3DDDI_DEVICECALLBACKS         KTCallbacks;
    D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 UMCallbacks;
};

struct NpuUmdHeapResource {
    NpuUmdDevice                  *Device;
    void                          *CpuBase;
    UINT64                         SizeBytes;
    D3D12DDI_GPU_VIRTUAL_ADDRESS   GpuVa;
    D3DKMT_HANDLE                  KmtAlloc;
};

struct NpuUmdDescriptorHeap {
    NpuUmdDevice                  *Device;
    UINT                           NumDescriptors;
    BYTE                          *Storage;
};

struct NpuUmdFence {
    NpuUmdDevice                  *Device;
    volatile UINT64                Value;
};

struct NpuUmdRecordedOp {
    enum Kind : UINT {
        OpNone = 0,
        OpCopyBuffer,
        OpFillBuffer,
        OpQConv3
    } OpKind;
    UINT Period, Pattern[4];
    SUNXI_QCONV_CREATE Create;
    SUNXI_QCONV_EXECUTE Bindings;
    void                          *DstPtr;
    const void                    *SrcPtr;
    UINT64                         SizeBytes;
    UINT64                         DstVa;
    UINT64                         SrcVa;
};

struct NpuUmdCommandPool {
    NpuUmdDevice                  *Device;
    UINT                           NodeMask;
};

struct NpuUmdCommandList {
    NpuUmdDevice                  *Device;
    NpuUmdCommandPool             *Pool;
    UINT                           OpCount;
    NpuUmdRecordedOp               Ops[kMaxCmdListOps];
};

struct NpuUmdCommandQueue {
    NpuUmdDevice                  *Device;
    D3D12DDI_COMMAND_QUEUE_FLAGS   Flags;
    UINT                           NodeMask;
    D3D12DDI_HRTCOMMANDQUEUE       RuntimeQueue;
    HANDLE                         KmtContext;
    PacketPage<NpuUmdHeapResource> Command;
    const volatile UINT64          *Progress;
    D3DKMT_HANDLE                  Fence;
    UINT64                         FenceValue;
    bool                           Failed;
};

struct NpuUmdDummyObj {
    UINT64                         Tag;
};

HRESULT WaitFence(NpuUmdDevice *dev, D3DKMT_HANDLE fence, UINT64 value);
HRESULT AllocateBuffer(NpuUmdDevice *dev, UINT64 bytes, NpuUmdHeapResource *resource);
void ReleaseBuffer(NpuUmdHeapResource *resource);
void FillDeviceCoreDdiTable(D3D12DDI_DEVICE_FUNCS_CORE_0052 *t);
