/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_internal.h - Shared internal declarations for sunxi_gpu_d3d12.dll
 * Direct3D 12 User-Mode Driver (DDI 0101/0080/0052) for sunxi_gpu
 * (PowerVR BXM-4-64 MC1, WDDM 2.1 + 40-bit 3-level GpuMmu).
 */
#ifndef SUNXI_GPU_D3D12_INTERNAL_H
#define SUNXI_GPU_D3D12_INTERNAL_H

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
typedef LONG NTSTATUS;
#include <evntprov.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WDDM2_6
#include <d3d12umddi.h>

#include "../../gpu/sunxi_gpu_uapi.h"
#include "../../gpu/sunxi_wddm_alloc_priv.h"
#include "sunxi_pvr_d12_bridge.h"
#include "../../../sunxi_cedar_ve/sunxi_cedar_ve_enc_ioctl.h"

namespace sunxi_d3d12 {

inline size_t MinSize(size_t a, size_t b) { return (a < b) ? a : b; }

constexpr UINT kDescriptorSizeBytes = 64u;
constexpr UINT kMaxCmdListOps = 256u;
constexpr UINT kMaxRootParams = 32u;
constexpr UINT kMaxRootRanges = 16u;
constexpr UINT kMaxRootConstDwords = 64u;
constexpr UINT64 kGpuPageBytes = 4096ULL;
constexpr UINT64 kTileBytes = 65536ULL;
constexpr UINT64 kMinGpuVa = 0x0001000000ULL;       /* 16 MiB */
constexpr UINT64 kMaxGpuVa = 0x00FFFFFFFFFULL;      /* 64 GiB inside 40-bit VA */
constexpr UINT kMaxCmdSigArgs = 16u;
constexpr UINT32 kSunxiD12EncHwMetaMagic = 0x4D455853u; /* 'SXEM' */

struct PvrD12Bridge {
    HMODULE                       Module;
    PFN_SunxiPvrD12CreateContext  CreateContext;
    PFN_SunxiPvrD12DestroyContext DestroyContext;
    PFN_SunxiPvrD12CompileShader  CompileShader;
    PFN_SunxiPvrD12DestroyShader  DestroyShader;
    PFN_SunxiPvrD12Dispatch       Dispatch;
    PFN_SunxiPvrD12Draw           Draw;
    PFN_SunxiPvrD12SyncCpu        SyncCpu;
    PFN_SunxiPvrD12EvictPtr       EvictPtr;
    PFN_SunxiPvrD12InvalidateTex  InvalidateTex;
    PFN_SunxiPvrD12CopyTex        CopyTex;
    PFN_SunxiPvrD12ShareExport    ShareExport;
    PFN_SunxiPvrD12ShareImport    ShareImport;
    PFN_SunxiPvrD12Present        Present;
    PFN_SunxiPvrD12CacheControl   CacheControl;
    PFN_SunxiPvrD12CacheStats     CacheStats;
    PFN_SunxiPvrD12VideoDecodeCreate  VideoDecodeCreate;
    PFN_SunxiPvrD12VideoDecodeDestroy VideoDecodeDestroy;
    PFN_SunxiPvrD12VideoDecodeFrame   VideoDecodeFrame;
    PFN_SunxiPvrD12CopyBuf            CopyBuf;
};

struct GpuSubresLayout {
    UINT64 Offset;
    UINT   RowPitch;
    UINT64 SlicePitch;
    UINT   Width;
    UINT   Height;
    UINT   Depth;
};

struct GpuTileMeta {
    UINT TileWidth;
    UINT TileHeight;
    UINT TileDepth;
    UINT NumStandardMips;
    UINT NumPackedMips;
    UINT NumTilesForPackedMips;
    UINT TilesPerSlice;
    UINT TotalTiles;
};

/* ---------- Core UMD Objects ---------- */

struct GpuUmdAdapter {
    D3D12DDI_HRTADAPTER            hRTAdapter;
    D3D12DDI_HRTTABLE              CommandListTable;
    D3D12DDI_HRTTABLE              VideoDecodeCmdListTable;
    D3D12DDI_HRTTABLE              VideoProcessCmdListTable;
    D3D12DDI_HRTTABLE              VideoEncodeCmdListTable;
    UINT                           EnabledVideoVersion;
    mutable bool                   IsDdi0101;
    D3DDDI_ADAPTERCALLBACKS        Callbacks;
    SUNXI_GPU_ESC_DEV_QUERY        DevInfo;
};

struct GpuUmdDevice;
struct GpuUmdResource;
struct GpuUmdDescriptorHeap;

struct GpuUmdVideoDecoder {
    GpuUmdDevice                  *Device;
    GUID                           Profile;
    UINT                           NodeMask;
    UINT                           DecodeCount;
    void                          *PvrDec;
    UINT                           Codec;
    UINT                           DecWidth;
    UINT                           DecHeight;
    CRITICAL_SECTION               Lock;
    bool                           LockInit;
};

struct GpuUmdVideoDecodePayload {
    GpuUmdVideoDecoder            *Decoder;
    GpuUmdResource                *BitstreamBuf;
    UINT64                         BitstreamOffset;
    UINT64                         BitstreamSize;
    GpuUmdResource                *OutTex;
    UINT                           OutSubres;
    UINT                           CodecWidth;
    UINT                           CodecHeight;
    BYTE                          *PicParams;
    UINT                           PicParamsBytes;
    BYTE                          *QMatrix;
    UINT                           QMatrixBytes;
    BYTE                          *SliceCtrl;
    UINT                           SliceCtrlBytes;
    UINT                           RefKeyCount;
    UINT64                         RefKeys[SUNXI_D12_VDEC_MAX_REFS];
};

struct GpuUmdVideoDecoderHeap {
    GUID                           Profile;
    UINT                           DecodeWidth;
    UINT                           DecodeHeight;
    DXGI_FORMAT                    Format;
};

struct GpuUmdVideoProcessor {
    UINT                           NodeMask;
    DXGI_FORMAT                    OutputFormat;
    DXGI_COLOR_SPACE_TYPE          OutputColorSpace;
    UINT                           ProcessCount;
};

struct GpuUmdVideoEncoder {
    GpuUmdDevice                  *Device;
    D3D12DDI_VIDEO_ENCODER_CODEC_0080 Codec;
    UINT                           ProfileEnum;
    DXGI_FORMAT                    InputFormat;
    UINT                           Cabac;
    UINT                           ProfileFlags;
    HANDLE                         VeHandle;
    BYTE                          *ScratchBuf;
    SIZE_T                         ScratchBytes;
    UINT                           LastCbrBps;
    UINT                           LastFpsNum;
    UINT                           LastFpsDen;
    bool                           GopOpen;
    UINT                           GopFrameIdx;
    UINT                           FramesEncoded;
};

struct GpuUmdVideoEncoderHeap {
    GpuUmdDevice                  *Device;
    D3D12DDI_VIDEO_ENCODER_CODEC_0080 Codec;
    UINT                           Width;
    UINT                           Height;
};

struct SunxiD12EncHwMeta {
    UINT32                         Magic;        /* 'SXEM' 0x4D455853 */
    UINT32                         ErrorFlags;
    UINT64                         WrittenBytes;
    UINT32                         HeaderBytes;
    UINT32                         Reserved;
};

struct GpuUmdDevice {
    D3DDDICB_CREATEPAGINGQUEUE     Paging;
    GpuUmdAdapter                 *Adapter;
    D3D12DDI_HRTDEVICE             hRTDevice;
    D3DDDI_DEVICECALLBACKS         KTCallbacks;
    D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 UMCallbacks;
    PvrD12Bridge                   PvrBridge;
    void                          *PvrCtx;
    SRWLOCK                        ResLock;
    GpuUmdResource                *ResHead;
    SRWLOCK                        HeapLock;
    GpuUmdDescriptorHeap          *HeapHead;
    CRITICAL_SECTION               ExecLock;
};

struct GpuUmdTileMapping {
    GpuUmdResource                *Heap;
    UINT                           HeapTileOffset;
};

struct GpuUmdResource {
    GpuUmdDevice                  *Device;
    void                          *CpuBase;
    UINT64                         AllocBytes;
    UINT64                         LogicalBytes;
    D3D12DDI_GPU_VIRTUAL_ADDRESS   GpuVa;
    D3DKMT_HANDLE                  KmtAlloc;
    D3D12DDI_RESOURCE_TYPE         Type;
    DXGI_FORMAT                    Format;
    UINT                           Width;
    UINT                           Height;
    UINT                           DepthOrArraySize;
    UINT                           MipLevels;
    UINT                           RowPitch;
    UINT                           SharePitch;
    UINT                           Bpp;
    UINT                           SampleCount;
    UINT64                         ShareToken;
    GpuUmdResource                *ListPrev;
    GpuUmdResource                *ListNext;
    bool                           InResList;
    bool                           IsPresentable;
    bool                           SeenPresent;
    bool                           IsOpened;
    bool                           OpenedLocked;
    bool                           OpenedShadowCpu;
    bool                           ShareImportPending;
    bool                           IsReserved;
    bool                           IsDefaultHeap;
    bool                           IsUploadHeap;
    bool                           IsReadbackHeap;
    UINT                           TileWidth;
    UINT                           TileHeight;
    UINT                           TileDepth;
    UINT                           TotalTiles;
    UINT                           NumStandardMips;
    UINT                           NumPackedMips;
    UINT                           NumTilesForPackedMips;
    GpuUmdTileMapping             *TileMap;
};

struct GpuUmdDescriptorHeap {
    GpuUmdDevice                  *Device;
    D3D12DDI_DESCRIPTOR_HEAP_TYPE  Type;
    UINT                           NumDescriptors;
    BYTE                          *Storage;
    GpuUmdDescriptorHeap          *ListPrev;
    GpuUmdDescriptorHeap          *ListNext;
    bool                           InList;
};

enum GpuUmdDescKind : UINT32 {
    DescNone = 0,
    DescCbv,
    DescSrv,
    DescUav,
    DescRtv,
    DescDsv,
    DescSampler,
};

struct GpuUmdDescriptor {
    GpuUmdDescKind                 Kind;
    DXGI_FORMAT                    Format;
    GpuUmdResource                *Res;
    union {
        struct {
            UINT64                 GpuVa;
            UINT64                 ByteOffset;
            UINT64                 ByteSize;
            UINT32                 Dim;
            UINT32                 Flags; /* bit 0: isTyped buffer */
            UINT16                 MostDetailedMip;
            UINT16                 MipLevels;       /* 0 or 0xFFFF = all remaining */
            UINT16                 FirstArraySlice;
            UINT16                 ArraySize;       /* 0 or 0xFFFF = all remaining */
            FLOAT                  MinLodClamp;
        };
        struct {
            UINT32                 Filter;
            UINT8                  AddrU;
            UINT8                  AddrV;
            UINT8                  AddrW;
            UINT8                  CmpFunc;
            UINT32                 MaxAniso;
            FLOAT                  MipLodBias;
            FLOAT                  MinLod;
            FLOAT                  MaxLod;
            FLOAT                  BorderColor[4];
        } Samp;
    };
};
static_assert(sizeof(GpuUmdDescriptor) <= kDescriptorSizeBytes, "GpuUmdDescriptor must fit in 64B slot");

struct GpuUmdShader {
    GpuUmdDevice                  *Device;
    UINT32                         Stage;
    void                          *PvrShader;
    UINT64                         CodeHash;
};

struct GpuUmdElemLayout {
    UINT32                         NumElems;
    SunxiPvrD12InputElem           Elems[SUNXI_D12_MAX_ELEMS];
};

struct GpuUmdBlendState {
    UINT32                         AlphaToCoverageEnable;
    UINT32                         IndependentBlendEnable;
    UINT32                         LogicOpEnable;
    UINT32                         LogicOp;
    UINT32                         BlendEnable;
    UINT32                         SrcBlend;
    UINT32                         DstBlend;
    UINT32                         BlendOp;
    UINT32                         SrcBlendAlpha;
    UINT32                         DstBlendAlpha;
    UINT32                         BlendOpAlpha;
    UINT32                         WriteMask;
    SunxiPvrD12RtBlendDesc         Rts[SUNXI_D12_MAX_RTVS];
};

struct GpuUmdDsState {
    UINT32                         DepthEnable;
    UINT32                         DepthWrite;
    UINT32                         DepthFunc;
    UINT32                         StencilEnable;
    UINT32                         FrontEnable;
    UINT32                         BackEnable;
    UINT32                         StencilReadMask;
    UINT32                         StencilWriteMask;
    SunxiPvrD12StencilOpDesc       FrontFace;
    SunxiPvrD12StencilOpDesc       BackFace;
};

struct GpuUmdRastState {
    UINT32                         FillMode;
    UINT32                         CullMode;
    UINT32                         FrontCcw;
    INT32                          DepthBias;
    FLOAT                          DepthBiasClamp;
    FLOAT                          SlopeScaledDepthBias;
    UINT32                         DepthClipDisable;
};

struct GpuUmdRootRange {
    D3D12DDI_DESCRIPTOR_RANGE_TYPE RangeType;
    UINT32                         NumDescriptors;
    UINT32                         BaseReg;
    UINT32                         RegSpace;
    UINT32                         TableOffset;
    UINT32                         RangeFlags;
};

struct GpuUmdRootParam {
    D3D12DDI_ROOT_PARAMETER_TYPE   Type;
    UINT32                         ShaderReg;
    UINT32                         RegSpace;
    UINT32                         Num32BitValues;
    UINT32                         DescFlags;
    UINT32                         NumRanges;
    GpuUmdRootRange                Ranges[kMaxRootRanges];
};

struct GpuUmdRootSig {
    UINT32                         Flags;
    UINT32                         NumParams;
    GpuUmdRootParam                Params[kMaxRootParams];
    UINT32                         NumStaticSamplers;
    SunxiPvrD12SamplerBinding      StaticSamplers[SUNXI_D12_MAX_TEX_SRVS];
};

struct GpuUmdPso {
    GpuUmdShader                  *Vs;
    GpuUmdShader                  *Ps;
    GpuUmdShader                  *Cs;
    GpuUmdShader                  *Gs;
    GpuUmdShader                  *Hs;
    GpuUmdShader                  *DsSh;
    GpuUmdRootSig                 *RootSig;
    GpuUmdElemLayout              *ElemLayout;
    GpuUmdBlendState              *Blend;
    GpuUmdDsState                 *Ds;
    GpuUmdRastState               *Rast;
    UINT32                         NumRtvs;
    DXGI_FORMAT                    RtvFormats[8];
    DXGI_FORMAT                    DsvFormat;
    UINT32                         SampleCount;
};

struct GpuUmdRootArgState {
    enum Kind : UINT32 {
        ArgNone = 0,
        ArgTable,
        ArgConstants,
        ArgGpuVa,
    } Kind;
    UINT64                         PtrOrVa;
    UINT32                         NumConsts;
    UINT32                         Consts[kMaxRootConstDwords];
};

struct GpuUmdFence {
    GpuUmdDevice                  *Device;
    volatile UINT64                Value;
};

struct GpuUmdQueryHeap {
    GpuUmdDevice                  *Device;
    D3D12DDI_QUERY_HEAP_TYPE       Type;
    UINT                           Count;
    UINT64                        *Values;
    D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS *PipeStats;
};

struct GpuUmdCommandSignature {
    GpuUmdDevice                  *Device;
    UINT                           ByteStride;
    UINT                           NumArgs;
    D3D12DDI_INDIRECT_ARGUMENT_DESC Args[kMaxCmdSigArgs];
};

struct GpuUmdRecordedOp {
    enum Kind : UINT {
        OpNone = 0,
        OpCopyBuffer,
        OpCopyTex2D,
        OpCopyTiles,
        OpResolveMsaa,
        OpClearRtv,
        OpClearDsv,
        OpClearUavUint,
        OpClearUavFloat,
        OpDiscardRes,
        OpWriteImm,
        OpDispatch,
        OpDraw,
        OpExecuteIndirect,
        OpEnhancedBarrier,
        OpBeginQuery,
        OpEndQuery,
        OpResolveQuery,
        OpSetPredication,
        OpVideoEncode,
        OpVideoResolveEncMeta,
        OpVideoDecode,
    } Kind;
    GpuUmdResource                *Dst;
    GpuUmdResource                *Src;
    UINT64                         DstOffset;
    UINT64                         SrcOffset;
    UINT64                         SizeBytes;
    UINT                           DstX, DstY, DstZ;
    UINT                           SrcX, SrcY, SrcZ;
    UINT                           Width, Height, Depth;
    UINT                           SrcPitch;
    UINT                           DstPitch;
    UINT                           SrcSlicePitch;
    UINT                           DstSlicePitch;
    UINT                           SrcSubres;
    UINT                           DstSubres;
    bool                           SrcIsBuf;
    bool                           DstIsBuf;
    FLOAT                          Color[4];
    UINT32                         ClearUint[4];
    DXGI_FORMAT                    ClearFmt;
    UINT32                         ClearDim;
    UINT32                         ClearMipSlice;
    UINT32                         ClearArraySlice;
    FLOAT                          ClearDepth;
    UINT8                          ClearStencil;
    UINT32                         ClearFlags;
    UINT32                         ImmVal;
    D3D12DDI_GPU_VIRTUAL_ADDRESS   ImmDstVa;

    /* Snapshot for OpExecuteIndirect / Queries / Predication */
    GpuUmdCommandSignature        *CmdSig;
    UINT                           MaxIndirectCount;
    GpuUmdResource                *CountBuf;
    UINT64                         CountOffset;
    GpuUmdQueryHeap               *QueryHeap;
    D3D12DDI_QUERY_TYPE            QueryType;
    UINT                           QueryStart;
    UINT                           QueryCount;
    D3D12DDI_PREDICATION_OP        PredOp;

    /* Snapshot for OpDispatch / OpDraw / OpExecuteIndirect */
    GpuUmdPso                     *Pso;
    GpuUmdRootSig                 *RootSig;
    GpuUmdRootArgState             RootArgs[kMaxRootParams];
    UINT32                         Gx, Gy, Gz;
    UINT32                         Topology;
    UINT32                         NumVbs;
    D3D12DDI_VERTEX_BUFFER_VIEW    Vbs[SUNXI_D12_MAX_VBS];
    D3D12DDI_INDEX_BUFFER_VIEW     Ib;
    bool                           HasIb;
    D3D12DDI_VIEWPORT              Viewport;
    bool                           HasViewport;
    D3D12DDI_RECT                  Scissor;
    bool                           HasScissor;
    UINT32                         NumRtvs;
    GpuUmdResource                *Rtvs[SUNXI_D12_MAX_RTVS];
    DXGI_FORMAT                    RtvFmts[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvMipSlices[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvArraySlices[SUNXI_D12_MAX_RTVS];
    GpuUmdResource                *Dsv;
    DXGI_FORMAT                    DsvFmt;
    UINT32                         DsvMipSlice;
    UINT32                         DsvArraySlice;
    FLOAT                          BlendFactor[4];
    UINT32                         StencilRef;
    bool                           HasDynDepthBias;
    FLOAT                          DynDepthBias;
    FLOAT                          DynDepthBiasClamp;
    FLOAT                          DynSlopeScaledDepthBias;
    bool                           Indexed;
    UINT32                         Count;
    UINT32                         InstanceCount;
    UINT32                         Start;
    INT32                          BaseVertex;
    UINT32                         StartInstance;

    /* Snapshot for OpCopyTiles */
    D3D12DDI_TILED_RESOURCE_COORDINATE TileCoord;
    D3D12DDI_TILE_REGION_SIZE          TileRegion;
    D3D12DDI_TILE_COPY_FLAGS           TileCopyFlags;

    /* Snapshot for OpVideoEncode / OpVideoResolveEncMeta (#75) */
    GpuUmdVideoEncoder            *VideoEnc;
    GpuUmdVideoEncoderHeap        *VideoEncHeap;
    UINT                           EncRateMode;
    UINT                           EncQp;
    UINT                           EncCbrBps;
    UINT                           EncFpsNum;
    UINT                           EncFpsDen;
    UINT                           EncFrameType; /* 0=I, 1=P, 2=B, 3=IDR */
    UINT                           EncGopLen;
    UINT                           EncPPeriod;
    bool                           EncSeqReconfig;

    /* Snapshot for OpVideoDecode (#79) */
    GpuUmdVideoDecodePayload      *VideoDecPayload;
};

struct GpuUmdCommandPool {
    GpuUmdDevice                  *Device;
    UINT                           NodeMask;
};

struct GpuUmdRenderPassResolveSub {
    UINT                           SrcSubresource;
    UINT                           DstSubresource;
    UINT                           DstX;
    UINT                           DstY;
    D3D12DDI_RECT                  SrcRect;
};

struct GpuUmdRenderPassRtvEnd {
    GpuUmdResource                *Res;
    D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053 EndType;
    GpuUmdResource                *ResolveSrc;
    GpuUmdResource                *ResolveDst;
    DXGI_FORMAT                    ResolveFmt;
    BOOL                           PreserveResolveSource;
    UINT                           ResolveSubCount;
    GpuUmdRenderPassResolveSub     ResolveSubs[8];
};

struct GpuUmdRenderPassState {
    bool                           Active;
    D3D12DDIARG_RENDER_PASS_FLAGS_0053 Flags;
    UINT                           NumRtvs;
    GpuUmdRenderPassRtvEnd         Rtvs[SUNXI_D12_MAX_RTVS];
    GpuUmdResource                *Dsv;
    D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053 DepthEndType;
    D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053 StencilEndType;
    GpuUmdResource                *DepthResolveSrc;
    GpuUmdResource                *DepthResolveDst;
    DXGI_FORMAT                    DepthResolveFmt;
    BOOL                           DepthPreserveResolveSource;
};

struct GpuUmdCommandList {
    GpuUmdDevice                  *Device;
    GpuUmdCommandPool             *Pool;
    UINT                           OpCount;
    UINT                           OpCap;
    GpuUmdRecordedOp              *Ops;

    /* Current recording pipeline state */
    GpuUmdPso                     *CurPso;
    GpuUmdRootSig                 *ComputeRootSig;
    GpuUmdRootSig                 *GraphicsRootSig;
    GpuUmdRootArgState             ComputeArgs[kMaxRootParams];
    GpuUmdRootArgState             GraphicsArgs[kMaxRootParams];
    UINT32                         Topology;
    UINT32                         NumVbs;
    D3D12DDI_VERTEX_BUFFER_VIEW    Vbs[SUNXI_D12_MAX_VBS];
    D3D12DDI_INDEX_BUFFER_VIEW     Ib;
    bool                           HasIb;
    D3D12DDI_VIEWPORT              Viewport;
    bool                           HasViewport;
    D3D12DDI_RECT                  Scissor;
    bool                           HasScissor;
    UINT32                         NumRtvs;
    GpuUmdResource                *Rtvs[SUNXI_D12_MAX_RTVS];
    DXGI_FORMAT                    RtvFmts[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvMipSlices[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvArraySlices[SUNXI_D12_MAX_RTVS];
    GpuUmdResource                *Dsv;
    DXGI_FORMAT                    DsvFmt;
    UINT32                         DsvMipSlice;
    UINT32                         DsvArraySlice;
    FLOAT                          BlendFactor[4];
    UINT32                         StencilRef;
    bool                           HasDynDepthBias;
    FLOAT                          DynDepthBias;
    FLOAT                          DynDepthBiasClamp;
    FLOAT                          DynSlopeScaledDepthBias;
    UINT32                         IbStripCut;
    GpuUmdRenderPassState          RenderPass;
};

struct GpuUmdCommandQueue {
    GpuUmdDevice                  *Device;
    D3D12DDI_COMMAND_QUEUE_FLAGS   Flags;
    UINT                           NodeMask;
    UINT                           NodeOrdinal;
    D3D12DDI_HRTCOMMANDQUEUE       RuntimeQueue;
    HANDLE                         KmtContext;
    GpuUmdResource                 CmdBuf;
    const volatile UINT64         *Progress;
    D3DKMT_HANDLE                  Fence;
    UINT64                         FenceValue;
    bool                           Failed;
};

struct GpuUmdDummyObj {
    UINT64                         Tag;
};

struct SunxiD3d12DmaMarker {
    uint32_t magic;       /* '21XS' */
    uint32_t op_count;
    uint64_t seq;
};

} // namespace sunxi_d3d12

#include "d3d12_ddi_decls.h"

#endif /* SUNXI_GPU_D3D12_INTERNAL_H */
