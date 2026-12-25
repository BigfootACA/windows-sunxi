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

constexpr UINT kDescriptorSizeBytes = 96u;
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

/* The functions of sunxi_gpu_umd.dll, by the names it exports. */
struct PvrD12Bridge {
    HMODULE                       Module;
    PFN_SunxiPvrD12CreateContext  CreateContext;
    PFN_SunxiPvrD12DestroyContext DestroyContext;
    PFN_SunxiD12CompileShader     CompileShader;
    PFN_SunxiPvrD12DestroyShader  DestroyShader;
    PFN_SunxiD12ShaderUsed        ShaderUsed;
    PFN_SunxiD12VertexStreamOut   VertexStreamOut;
    PFN_SunxiD12Dispatch          Dispatch;
    PFN_SunxiD12Draw              Draw;
    PFN_SunxiD12ClearRtv          ClearRtv;
    PFN_SunxiD12ClearDsv          ClearDsv;
    PFN_SunxiD12ClearUav          ClearUav;
    PFN_SunxiD12CopyBuffer        CopyBuffer;
    PFN_SunxiD12CopyTexture       CopyTexture;
    PFN_SunxiD12Resolve           Resolve;
    PFN_SunxiD12QueryCreate       QueryCreate;
    PFN_SunxiD12QueryDestroy      QueryDestroy;
    PFN_SunxiD12QueryBegin        QueryBegin;
    PFN_SunxiD12QueryEnd          QueryEnd;
    PFN_SunxiD12QueryResult       QueryResult;
    PFN_SunxiD12Barrier           Barrier;
    PFN_SunxiD12EndExecute        EndExecute;
    PFN_SunxiPvrD12SyncCpu        SyncCpu;
    PFN_SunxiD12Evict             Evict;
    PFN_SunxiPvrD12InvalidateTex  InvalidateTex;
    PFN_SunxiPvrD12ShareExport    ShareExport;
    PFN_SunxiPvrD12ShareImport    ShareImport;
    PFN_SunxiPvrD12Present        Present;
    PFN_SunxiPvrD12CacheControl   CacheControl;
    PFN_SunxiPvrD12CacheStats     CacheStats;
    PFN_SunxiPvrD12VideoDecodeCreate  VideoDecodeCreate;
    PFN_SunxiPvrD12VideoDecodeDestroy VideoDecodeDestroy;
    PFN_SunxiPvrD12VideoDecodeFrame   VideoDecodeFrame;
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

constexpr UINT SUNXI_D12_VPROC_MAX_STREAMS = 2u;

struct GpuUmdVideoProcessor {
    UINT                           NodeMask;
    DXGI_FORMAT                    OutputFormat;
    DXGI_COLOR_SPACE_TYPE          OutputColorSpace;
    UINT                           AlphaFill;       /* D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020 */
    UINT                           AlphaFillStream;
    FLOAT                          Background[4];
    DXGI_COLOR_SPACE_TYPE          InputColorSpace[SUNXI_D12_VPROC_MAX_STREAMS];
    D3D12DDI_VIDEO_FIELD_TYPE_0020 FieldType[SUNXI_D12_VPROC_MAX_STREAMS];
    UINT                           ProcessCount;
};

struct GpuUmdVideoProcessStream {
    GpuUmdResource                *Res;
    UINT                           Subres;
    RECT                           Src;
    RECT                           Dst;
    UINT                           Orientation;     /* D3D12DDI_VIDEO_PROCESS_ORIENTATION_0020 */
    bool                           AlphaEnable;
    FLOAT                          Alpha;
    DXGI_COLOR_SPACE_TYPE          ColourSpace;
    UINT                           Field;           /* 0: whole frame, 1: top, 2: bottom */
};

struct GpuUmdVideoProcessPayload {
    GpuUmdResource                *Out;
    UINT                           OutSubres;
    RECT                           Target;
    DXGI_COLOR_SPACE_TYPE          OutColourSpace;
    UINT                           AlphaFill;
    UINT                           AlphaFillStream;
    FLOAT                          Background[4];
    UINT                           NumStreams;
    GpuUmdVideoProcessStream       Streams[SUNXI_D12_VPROC_MAX_STREAMS];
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
    volatile LONG                  NumReserved;     /* reserved resources */
    SunxiD12Binding               *Bindings;       /* scratch of the thread that holds ExecLock */
};

struct GpuUmdTileMapping {
    GpuUmdResource                *Heap;
    UINT                           HeapTileOffset;
};

struct GpuUmdResource {
    GpuUmdDevice                  *Device;
    void                          *CpuBase;
    BYTE                          *HeapBase;       /* CpuBase of the allocation it lies in */
    UINT64                         HeapBytes;
    UINT32                         TexFlags;       /* SUNXI_D12_TEX_* */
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
    bool                           TilesWritten;    /* by the lists that run */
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
            UINT32                 Swizzle;         /* Shader4ComponentMapping */
            GpuUmdResource        *CounterRes;
            UINT64                 CounterOffset;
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
static_assert(sizeof(GpuUmdDescriptor) <= kDescriptorSizeBytes, "GpuUmdDescriptor must fit in its slot");

struct GpuUmdShader {
    GpuUmdDevice                  *Device;
    UINT32                         Stage;
    void                          *PvrShader;
    UINT64                         CodeHash;
    SunxiD12SoDesc                 So;            /* stream output without code: of the vertex shader */
    SunxiD12SoEntry               *SoEntries;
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
    FLOAT                          DepthBias;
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
    UINT32                         Visibility;      /* D3D12DDI_SHADER_VISIBILITY */
    UINT32                         DescFlags;
    UINT32                         NumRanges;
    GpuUmdRootRange                Ranges[kMaxRootRanges];
};

struct GpuUmdRootSig {
    UINT32                         Flags;
    UINT32                         NumParams;
    GpuUmdRootParam                Params[kMaxRootParams];
    UINT32                         NumStaticSamplers;
    SunxiPvrD12SamplerBinding      StaticSamplers[SUNXI_D12_MAX_STATIC_SAMPLERS];
    UINT32                         StaticVisibility[SUNXI_D12_MAX_STATIC_SAMPLERS];
    UINT32                         StaticSpace[SUNXI_D12_MAX_STATIC_SAMPLERS];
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
    UINT32                         SampleMask;
    UINT32                         StripCut;        /* 0, 0xffff or 0xffffffff */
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
    UINT64                         SetConsts;       /* bit n: dword n was set (a bundle inherits the rest) */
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
    void                         **Queries;         /* GPU queries of occlusion and stream output */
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
        OpBarrier,
        OpBeginQuery,
        OpEndQuery,
        OpResolveQuery,
        OpSetPredication,
        OpVideoEncode,
        OpVideoResolveEncMeta,
        OpVideoDecode,
        OpVideoProcess,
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
    UINT32                         ClearArraySize;
    SunxiD12Rect                  *Rects;           /* of a clear; owned */
    UINT32                         NumRects;
    GpuUmdDescriptor               ClearView;       /* of an unordered access view */
    FLOAT                          ClearDepth;
    UINT8                          ClearStencil;
    UINT32                         ClearFlags;
    UINT32                         ImmVal;
    D3D12DDI_GPU_VIRTUAL_ADDRESS   ImmDstVa;

    /* Snapshot for OpExecuteIndirect / Queries / Predication */
    GpuUmdCommandSignature        *CmdSig;
    bool                           IndirectDispatch;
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
    UINT32                         StripCut;
    UINT32                         NumVbs;
    D3D12DDI_VERTEX_BUFFER_VIEW    Vbs[SUNXI_D12_MAX_VBS];
    D3D12DDI_INDEX_BUFFER_VIEW     Ib;
    bool                           HasIb;
    UINT32                         NumViewports;
    SunxiD12Viewport               Viewports[SUNXI_D12_MAX_VIEWPORTS];
    UINT32                         NumScissors;
    SunxiD12Rect                   Scissors[SUNXI_D12_MAX_VIEWPORTS];
    UINT32                         NumSo;
    D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW So[SUNXI_D12_MAX_SO];
    UINT32                         NumRtvs;
    GpuUmdResource                *Rtvs[SUNXI_D12_MAX_RTVS];
    DXGI_FORMAT                    RtvFmts[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvMipSlices[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvArraySlices[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvArraySizes[SUNXI_D12_MAX_RTVS];
    GpuUmdResource                *Dsv;
    DXGI_FORMAT                    DsvFmt;
    UINT32                         DsvMipSlice;
    UINT32                         DsvArraySlice;
    UINT32                         DsvArraySize;
    FLOAT                          BlendFactor[4];
    UINT32                         StencilRef;
    UINT32                         StencilRefBack;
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
    GpuUmdVideoProcessPayload     *VideoProcPayload;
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
    volatile LONG                 *Shares;          /* users of Ops, null: only this list */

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
    UINT32                         NumViewports;
    SunxiD12Viewport               Viewports[SUNXI_D12_MAX_VIEWPORTS];
    UINT32                         NumScissors;
    SunxiD12Rect                   Scissors[SUNXI_D12_MAX_VIEWPORTS];
    UINT32                         NumSo;
    D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW So[SUNXI_D12_MAX_SO];
    UINT32                         NumRtvs;
    GpuUmdResource                *Rtvs[SUNXI_D12_MAX_RTVS];
    DXGI_FORMAT                    RtvFmts[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvMipSlices[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvArraySlices[SUNXI_D12_MAX_RTVS];
    UINT32                         RtvArraySizes[SUNXI_D12_MAX_RTVS];
    GpuUmdResource                *Dsv;
    DXGI_FORMAT                    DsvFmt;
    UINT32                         DsvMipSlice;
    UINT32                         DsvArraySlice;
    UINT32                         DsvArraySize;
    FLOAT                          BlendFactor[4];
    UINT32                         StencilRef;
    UINT32                         StencilRefBack;
    bool                           HasDynDepthBias;
    FLOAT                          DynDepthBias;
    FLOAT                          DynDepthBiasClamp;
    FLOAT                          DynSlopeScaledDepthBias;
    UINT32                         IbStripCut;
    bool                           HasDynStripCut;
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
    struct GpuUmdQueueWorker      *Worker;          /* null until the first list */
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
