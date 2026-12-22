/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_pvr_d12_bridge.h - Plain-C bridge exported by sunxi_gpu_umd.dll so
 * sunxi_gpu_d3d12.dll can compile DXBC SM 5.0/5.1 shaders to PowerVR Rogue
 * USC machine code and dispatch real CDM compute + TA/3D graphics work on
 * PowerVR BXM-4-64 MC1 without duplicating Mesa inside sunxi_gpu_d3d12.dll.
 */
#ifndef SUNXI_PVR_D12_BRIDGE_H
#define SUNXI_PVR_D12_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SUNXI_D12_STAGE_VS 0u
#define SUNXI_D12_STAGE_PS 1u
#define SUNXI_D12_STAGE_CS 2u
#define SUNXI_D12_STAGE_GS 3u
#define SUNXI_D12_STAGE_HS 4u
#define SUNXI_D12_STAGE_DS 5u

#define SUNXI_D12_MAX_CBVS 16u
#define SUNXI_D12_MAX_SRVS 16u
#define SUNXI_D12_MAX_UAVS 16u
#define SUNXI_D12_MAX_VBS  8u
#define SUNXI_D12_MAX_ELEMS 16u
#define SUNXI_D12_MAX_TEX_SRVS 16u
#define SUNXI_D12_MAX_TEX_UAVS 8u
#define SUNXI_D12_MAX_RTVS 4u

/* Texture SRV dimension constants */
#define SUNXI_D12_TEX_DIM_2D         0u
#define SUNXI_D12_TEX_DIM_2D_ARRAY   1u
#define SUNXI_D12_TEX_DIM_CUBE       2u
#define SUNXI_D12_TEX_DIM_CUBE_ARRAY 3u
#define SUNXI_D12_TEX_DIM_3D         4u
#define SUNXI_D12_TEX_DIM_1D         5u
#define SUNXI_D12_TEX_DIM_1D_ARRAY   6u

/* Draw execution optimization flags */
#define SUNXI_D12_DRAW_FLAG_CLEAR_RTV0     (1u << 0) /* GPU-clear RTV0 with clear_color (skip CPU upload) */
#define SUNXI_D12_DRAW_FLAG_CLEAR_DSV      (1u << 1) /* GPU-clear DSV with clear_depth/clear_stencil */
#define SUNXI_D12_DRAW_FLAG_DEFER_READBACK (1u << 2) /* Keep RT/DSV GPU-resident for next draw in batch */
#define SUNXI_D12_DRAW_FLAG_RT_RESIDENT    (1u << 3) /* RT already valid in GPU cache from earlier op */
#define SUNXI_D12_DRAW_FLAG_DSV_RESIDENT   (1u << 4) /* DSV already valid in GPU cache from earlier op */
#define SUNXI_D12_DRAW_FLAG_RESOLVE_MS     (1u << 5) /* Hardware MSAA resolve from rtvs[0] to resolve_dst_* */
#define SUNXI_D12_DRAW_FLAG_CLEAR_ONLY     (1u << 6) /* GPU-clear RTV0/DSV without drawing (count==0) */

/* Dispatch execution optimization flags */
#define SUNXI_D12_DISPATCH_FLAG_DEFER_READBACK (1u << 0) /* Keep written UAV buffers GPU-resident for next dispatch */
#define SUNXI_D12_DISPATCH_FLAG_FLUSH_DIRTY    (1u << 1) /* Flush all deferred GPU-dirty UAV buffers back to CPU */
#define SUNXI_D12_DISPATCH_FLAG_INDIRECT       (1u << 2) /* Read (gx,gy,gz) on GPU CDM from indirect_cpu_ptr BO */

typedef struct SunxiPvrD12SigEntry {
    uint32_t system_value;
    uint32_t reg;
    uint8_t  mask;
    uint8_t  is_patch_const; /* 0 = normal input/output, 1 = patch constant signature entry */
    uint8_t  pad[2];
} SunxiPvrD12SigEntry;

#define SUNXI_D12_BUF_FLAG_DEFAULT_HEAP (1u << 0)

typedef struct SunxiPvrD12BufBinding {
    uint32_t slot;
    uint32_t dxgi_format;
    uint32_t is_typed;      /* 0 = raw/structured SSBO, 1 = typed shader image */
    uint32_t flags;         /* SUNXI_D12_BUF_FLAG_* */
    void    *cpu_ptr;
    uint64_t size_bytes;
} SunxiPvrD12BufBinding;

typedef struct SunxiPvrD12TexBinding {
    uint32_t slot;
    uint32_t dxgi_format;
    uint32_t width;
    uint32_t height;
    uint32_t row_pitch;
    uint32_t dim;               /* SUNXI_D12_TEX_DIM_* */
    void    *cpu_ptr;
    uint32_t depth_or_array;    /* Resource DepthOrArraySize (>=1) */
    uint32_t mip_levels;        /* Resource MipLevels (>=1) */
    uint32_t most_detailed_mip; /* SRV MostDetailedMip */
    uint32_t view_mip_levels;   /* SRV MipLevels (0 or 0xFFFFFFFF = all remaining) */
    uint32_t first_array_slice; /* SRV FirstArraySlice / First2DArrayFace */
    uint32_t view_array_size;   /* SRV ArraySize / NumCubes*6 (0 or 0xFFFFFFFF = all remaining) */
    uint32_t res_is_3d;         /* 1 if underlying resource is TEXTURE3D */
    float    min_lod_clamp;
    uint64_t alloc_bytes;       /* Total CPU backing size for multi-subresource hashing */
} SunxiPvrD12TexBinding;

typedef struct SunxiPvrD12RtBinding {
    void    *cpu_ptr;
    uint32_t width;              /* Subresource mip width */
    uint32_t height;             /* Subresource mip height */
    uint32_t row_pitch;          /* Subresource mip row pitch */
    uint32_t dxgi_format;
    uint32_t mip_slice;          /* RTV MipSlice */
    uint32_t first_array_slice;  /* RTV FirstArraySlice / FirstW */
    uint32_t res_width;          /* Base mip-0 width (0 -> width) */
    uint32_t res_height;         /* Base mip-0 height (0 -> height) */
    uint32_t res_depth_or_array; /* Base DepthOrArraySize (0 -> 1) */
    uint32_t res_mip_levels;     /* Base MipLevels (0 -> 1) */
    uint32_t res_is_3d;          /* 1 if underlying resource is TEXTURE3D */
    uint32_t res_is_1d;          /* 1 if underlying resource is TEXTURE1D */
    uint64_t subres_offset;      /* Byte offset of (mip_slice, first_array_slice) in cpu_ptr */
    uint64_t alloc_bytes;        /* Total CPU backing bytes */
} SunxiPvrD12RtBinding;

typedef struct SunxiPvrD12SamplerBinding {
    uint32_t slot;
    uint32_t filter;        /* D3D12_FILTER value (min/mag/mip/aniso/comparison) */
    uint32_t addr_u;        /* D3D12_TEXTURE_ADDRESS_MODE (1=WRAP,2=MIRROR,3=CLAMP,4=BORDER,5=MIRROR_ONCE) */
    uint32_t addr_v;
    uint32_t addr_w;
    uint32_t max_aniso;
    uint32_t compare_func;  /* D3D12_COMPARISON_FUNC 1..8 */
    uint32_t has_lod_range; /* 1 if min_lod/max_lod/mip_lod_bias explicitly populated */
    float    mip_lod_bias;
    float    min_lod;
    float    max_lod;
    float    border_color[4];
} SunxiPvrD12SamplerBinding;

typedef struct SunxiPvrD12StencilOpDesc {
    uint32_t fail_op;       /* D3D12_STENCIL_OP 1..8 */
    uint32_t depth_fail_op; /* D3D12_STENCIL_OP 1..8 */
    uint32_t pass_op;       /* D3D12_STENCIL_OP 1..8 */
    uint32_t func;          /* D3D12_COMPARISON_FUNC 1..8 */
} SunxiPvrD12StencilOpDesc;

typedef struct SunxiPvrD12RtBlendDesc {
    uint32_t blend_enable;
    uint32_t src_blend;
    uint32_t dst_blend;
    uint32_t blend_op;
    uint32_t src_blend_alpha;
    uint32_t dst_blend_alpha;
    uint32_t blend_op_alpha;
    uint32_t write_mask;    /* 0 -> default 0xF (RGBA) */
} SunxiPvrD12RtBlendDesc;

typedef struct SunxiPvrD12InputElem {
    uint32_t input_slot;
    uint32_t aligned_byte_offset;
    uint32_t dxgi_format;
    uint32_t input_register;
    uint32_t instance_step_rate;
    uint32_t reserved;
} SunxiPvrD12InputElem;

typedef struct SunxiPvrD12VbBinding {
    void    *cpu_ptr;
    uint32_t size_bytes;
    uint32_t stride_bytes;
} SunxiPvrD12VbBinding;

typedef struct SunxiPvrD12DispatchDesc {
    void                 *cs;
    uint32_t              gx, gy, gz;
    uint32_t              num_cbvs;
    SunxiPvrD12BufBinding cbvs[SUNXI_D12_MAX_CBVS];
    uint32_t              num_srvs;
    SunxiPvrD12BufBinding srvs[SUNXI_D12_MAX_SRVS];
    uint32_t              num_uavs;
    SunxiPvrD12BufBinding uavs[SUNXI_D12_MAX_UAVS];
    uint32_t              num_tex_srvs;
    SunxiPvrD12TexBinding tex_srvs[SUNXI_D12_MAX_TEX_SRVS];
    uint32_t              num_samplers;
    SunxiPvrD12SamplerBinding samplers[SUNXI_D12_MAX_TEX_SRVS];
    uint32_t              num_tex_uavs;
    SunxiPvrD12TexBinding tex_uavs[SUNXI_D12_MAX_TEX_UAVS];
    uint32_t              flags;
    void                 *indirect_cpu_ptr;    /* GPU-resident indirect args buffer when SUNXI_D12_DISPATCH_FLAG_INDIRECT */
    uint64_t              indirect_size_bytes;
    uint32_t              indirect_offset;
    uint32_t              indirect_reserved;
} SunxiPvrD12DispatchDesc;

typedef struct SunxiPvrD12DrawDesc {
    void                 *vs;
    void                 *ps;
    uint32_t              num_elems;
    SunxiPvrD12InputElem  elems[SUNXI_D12_MAX_ELEMS];
    uint32_t              num_vbs;
    SunxiPvrD12VbBinding  vbs[SUNXI_D12_MAX_VBS];
    void                 *ib_cpu_ptr;
    uint32_t              ib_size_bytes;
    uint32_t              ib_dxgi_format; /* DXGI_FORMAT_R16_UINT or R32_UINT */

    uint32_t              num_cbvs;
    SunxiPvrD12BufBinding cbvs[SUNXI_D12_MAX_CBVS];
    uint32_t              num_tex_srvs;
    SunxiPvrD12TexBinding tex_srvs[SUNXI_D12_MAX_TEX_SRVS];
    uint32_t              num_samplers;
    SunxiPvrD12SamplerBinding samplers[SUNXI_D12_MAX_TEX_SRVS];

    /* Render targets (MRT up to 4) */
    uint32_t              num_rtvs;
    SunxiPvrD12RtBinding  rtvs[SUNXI_D12_MAX_RTVS];

    /* Depth/Stencil target & state */
    void                 *dsv_cpu_ptr;
    uint32_t              dsv_width;
    uint32_t              dsv_height;
    uint32_t              dsv_row_pitch;
    uint32_t              dsv_dxgi_format;
    uint32_t              depth_enable;
    uint32_t              depth_write;
    uint32_t              depth_func;     /* D3D12_COMPARISON_FUNC 1..8 */
    uint32_t              stencil_enable;
    uint32_t              stencil_ref;

    /* Blend state (RT0) */
    uint32_t              blend_enable;
    uint32_t              src_blend;
    uint32_t              dst_blend;
    uint32_t              blend_op;
    uint32_t              src_blend_alpha;
    uint32_t              dst_blend_alpha;
    uint32_t              blend_op_alpha;
    uint32_t              write_mask;     /* 0 -> default 0xF (RGBA) */
    float                 blend_factor[4];

    /* Rasterizer, viewport & scissor */
    float                 vp_x, vp_y, vp_w, vp_h, vp_min_z, vp_max_z;
    int32_t               sc_left, sc_top, sc_right, sc_bottom;
    uint32_t              has_scissor;
    uint32_t              topology;       /* D3D_PRIMITIVE_TOPOLOGY (4=TRILIST, 5=TRISTRIP, ...) */
    uint32_t              fill_mode;      /* 2=WIREFRAME, 3=SOLID */
    uint32_t              cull_mode;      /* 1=NONE, 2=FRONT, 3=BACK */
    uint32_t              front_ccw;
    uint32_t              indexed;
    uint32_t              count;
    uint32_t              instance_count;
    uint32_t              start;
    int32_t               base_vertex;
    uint32_t              start_instance;

    /* Clear fusion & batching flags */
    uint32_t              flags;
    float                 clear_color[4];
    float                 clear_depth;
    uint32_t              clear_stencil;

    /* Stage SRV/UAV bindings for VS/PS (Structured/ByteAddress buffers & RWTexture2D) */
    uint32_t              num_buf_srvs;
    SunxiPvrD12BufBinding buf_srvs[SUNXI_D12_MAX_SRVS];
    uint32_t              num_buf_uavs;
    SunxiPvrD12BufBinding buf_uavs[SUNXI_D12_MAX_UAVS];
    uint32_t              num_tex_uavs;
    SunxiPvrD12TexBinding tex_uavs[SUNXI_D12_MAX_TEX_UAVS];

    /* Optional Geometry / Tessellation stages */
    void                 *gs;
    void                 *hs;
    void                 *ds;

    /* Multisampling & ResolveSubresource(Region) */
    uint32_t              sample_count;           /* 0 or 1 = single-sample; 2 or 4 = MSAA */
    void                 *resolve_dst_cpu_ptr;
    uint32_t              resolve_dst_width;
    uint32_t              resolve_dst_height;
    uint32_t              resolve_dst_row_pitch;
    uint32_t              resolve_dst_dxgi_format;
    uint32_t              resolve_src_x;
    uint32_t              resolve_src_y;
    uint32_t              resolve_dst_x;
    uint32_t              resolve_dst_y;
    uint32_t              resolve_w;
    uint32_t              resolve_h;

    /* Stage 5: Full front/back stencil ops & masks */
    uint32_t                  stencil_front_enable;
    uint32_t                  stencil_back_enable;
    uint32_t                  stencil_read_mask;
    uint32_t                  stencil_write_mask;
    SunxiPvrD12StencilOpDesc  stencil_front;
    SunxiPvrD12StencilOpDesc  stencil_back;

    /* Stage 5: Rasterizer depth bias & depth clip */
    int32_t                   depth_bias;
    float                     depth_bias_clamp;
    float                     slope_scaled_depth_bias;
    uint32_t                  depth_clip_disable; /* 0 = clip enabled (default), 1 = disabled */

    /* Stage 5: Independent MRT blend states */
    uint32_t                  independent_blend_enable;
    SunxiPvrD12RtBlendDesc    rt_blends[SUNXI_D12_MAX_RTVS];

    /* Stage 5: DSV subresource metadata */
    uint32_t                  dsv_mip_slice;
    uint32_t                  dsv_first_array_slice;
    uint32_t                  dsv_res_depth_or_array;
    uint32_t                  dsv_res_mip_levels;

    /* Stage 6: AlphaToCoverage & OutputMerger LogicOp */
    uint32_t                  alpha_to_coverage_enable;
    uint32_t                  logic_op_enable;
    uint32_t                  logic_op; /* D3D12DDI_LOGIC_OP 0..15 */
} SunxiPvrD12DrawDesc;

typedef struct SunxiPvrD12CopyTexDesc {
    void    *src_cpu_ptr;
    uint32_t src_width, src_height, src_depth_or_array, src_mip_levels;
    uint32_t src_row_pitch, src_dxgi_format, src_mip, src_slice;
    uint32_t src_x, src_y, src_z;
    void    *dst_cpu_ptr;
    uint32_t dst_width, dst_height, dst_depth_or_array, dst_mip_levels;
    uint32_t dst_row_pitch, dst_dxgi_format, dst_mip, dst_slice;
    uint32_t dst_x, dst_y, dst_z;
    uint32_t width, height, depth;
} SunxiPvrD12CopyTexDesc;

typedef int  (__stdcall *PFN_SunxiPvrD12CreateContext)(void **outCtx);
typedef void (__stdcall *PFN_SunxiPvrD12DestroyContext)(void *ctx);
typedef int  (__stdcall *PFN_SunxiPvrD12CompileShader)(
    void *ctx, uint32_t stage, const uint32_t *code, uint32_t codeBytes,
    const SunxiPvrD12SigEntry *inSigs, uint32_t numIn,
    const SunxiPvrD12SigEntry *outSigs, uint32_t numOut,
    void **outShader, char *errBuf, uint32_t errCap);
typedef void (__stdcall *PFN_SunxiPvrD12DestroyShader)(void *ctx, void *shader);
typedef int  (__stdcall *PFN_SunxiPvrD12Dispatch)(void *ctx, const SunxiPvrD12DispatchDesc *desc);
typedef int  (__stdcall *PFN_SunxiPvrD12Draw)(void *ctx, const SunxiPvrD12DrawDesc *desc);
typedef int  (__stdcall *PFN_SunxiPvrD12SyncCpu)(void *ctx, void *cpu_ptr, uint32_t invalidate_after);
typedef void (__stdcall *PFN_SunxiPvrD12EvictPtr)(void *ctx, void *cpu_ptr);
typedef void (__stdcall *PFN_SunxiPvrD12InvalidateTex)(void *ctx, void *cpu_ptr);
typedef int  (__stdcall *PFN_SunxiPvrD12CopyTex)(void *ctx, const SunxiPvrD12CopyTexDesc *desc);
typedef int  (__stdcall *PFN_SunxiPvrD12ShareExport)(
    void *ctx, void *cpu_ptr, uint64_t share_token,
    uint32_t width, uint32_t height, uint32_t row_pitch, uint32_t dxgi_format,
    uint32_t is_presentable);
typedef int  (__stdcall *PFN_SunxiPvrD12ShareImport)(
    void *ctx, void *cpu_ptr, uint64_t share_token,
    uint32_t width, uint32_t height, uint32_t share_pitch, uint32_t row_pitch,
    uint32_t dxgi_format);
typedef int  (__stdcall *PFN_SunxiPvrD12Present)(
    void *ctx, void *cpu_ptr, uint64_t share_token,
    uint32_t width, uint32_t height, uint32_t row_pitch, uint32_t dxgi_format,
    uint32_t force_wait, uint64_t *out_seq);

#define SUNXI_D12_CACHE_CTRL_DISABLE (1u << 0)
#define SUNXI_D12_CACHE_CTRL_ENABLE  (1u << 1)
#define SUNXI_D12_CACHE_CTRL_CLEAR   (1u << 2)

typedef struct SunxiPvrD12CacheStatsData {
    uint64_t usc_hits;
    uint64_t usc_misses;
    uint64_t usc_disk_hits;
    uint64_t nir_hits;
    uint64_t nir_misses;
    uint64_t nir_disk_hits;
} SunxiPvrD12CacheStatsData;

typedef void (__stdcall *PFN_SunxiPvrD12CacheControl)(uint32_t flags);
typedef void (__stdcall *PFN_SunxiPvrD12CacheStats)(SunxiPvrD12CacheStatsData *out_stats);

#define SUNXI_D12_VDEC_CODEC_H264       0u
#define SUNXI_D12_VDEC_CODEC_HEVC_MAIN  1u
#define SUNXI_D12_VDEC_CODEC_HEVC_MAIN10 2u
#define SUNXI_D12_VDEC_MAX_REFS         18u

typedef struct SunxiPvrD12VideoDecodeDesc {
    const void *pic_params;
    uint32_t    pic_params_bytes;
    const void *qmatrix;
    uint32_t    qmatrix_bytes;
    const void *slice_control;
    uint32_t    slice_control_bytes;
    const void *bitstream;
    uint32_t    bitstream_bytes;
    void       *dst_cpu_ptr;
    uint32_t    dst_width;
    uint32_t    dst_height;
    uint32_t    dst_row_pitch;
    uint32_t    dst_is_p010;
    uint64_t    dst_y_offset;
    uint64_t    dst_uv_offset;
    uint64_t    dst_key;          /* unique (resource, subresource) key for DPB tracking */
    uint32_t    ref_key_count;
    uint32_t    reserved;
    uint64_t    ref_keys[SUNXI_D12_VDEC_MAX_REFS]; /* indexed by app DXVA surface index */
} SunxiPvrD12VideoDecodeDesc;

typedef int  (__stdcall *PFN_SunxiPvrD12VideoDecodeCreate)(
    void *ctx, uint32_t codec, uint32_t width, uint32_t height, void **outDec);
typedef void (__stdcall *PFN_SunxiPvrD12VideoDecodeDestroy)(void *ctx, void *dec);
typedef int  (__stdcall *PFN_SunxiPvrD12VideoDecodeFrame)(
    void *ctx, void *dec, const SunxiPvrD12VideoDecodeDesc *desc);

#define SUNXI_D12_COPYBUF_SRC_DEFAULT   (1u << 0)
#define SUNXI_D12_COPYBUF_DST_DEFAULT   (1u << 1)
#define SUNXI_D12_COPYBUF_SRC_UPLOAD    (1u << 2)
#define SUNXI_D12_COPYBUF_DST_READBACK  (1u << 3)

typedef struct SunxiPvrD12CopyBufDesc {
    void    *dst_cpu_ptr;
    uint64_t dst_offset;
    uint64_t dst_total_bytes;
    void    *src_cpu_ptr;
    uint64_t src_offset;
    uint64_t src_total_bytes;
    uint64_t copy_bytes;
    uint32_t flags;
    uint32_t reserved;
} SunxiPvrD12CopyBufDesc;

typedef int  (__stdcall *PFN_SunxiPvrD12CopyBuf)(void *ctx, const SunxiPvrD12CopyBufDesc *desc);

#ifdef __cplusplus
}
#endif

#endif /* SUNXI_PVR_D12_BRIDGE_H */
