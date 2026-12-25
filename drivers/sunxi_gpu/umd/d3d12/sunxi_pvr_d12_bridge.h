/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_pvr_d12_bridge.h - The plain-C interface of sunxi_gpu_umd.dll that
 * sunxi_gpu_d3d12.dll runs its command lists on: shader translation and
 * drawing, dispatch, copies, clears and queries on the GPU, through the
 * Gallium driver.
 *
 * Memory. sunxi_gpu_d3d12.dll names memory by its CPU address, but only the
 * memory of upload and readback heaps is what the application sees there:
 *  - DEFAULT heaps: one GPU buffer per allocation, used at offsets by every
 *    view, and one GPU image per texture, whatever views it has. The CPU
 *    memory is a shadow for the few operations that need the CPU (tiles, video,
 *    block compressed textures): SyncCpu() brings it up to date, or tells
 *    that it has the newer contents.
 *  - UPLOAD heaps: read when the command list executes. What a draw uses is
 *    copied once per ExecuteCommandLists.
 *  - READBACK heaps: written by the CPU from the GPU's results.
 */
#ifndef SUNXI_PVR_D12_BRIDGE_H
#define SUNXI_PVR_D12_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shader stages, also the index of SunxiD12DrawDesc::stages. */
#define SUNXI_D12_STAGE_VS 0u
#define SUNXI_D12_STAGE_PS 1u
#define SUNXI_D12_STAGE_CS 2u
#define SUNXI_D12_STAGE_GS 3u
#define SUNXI_D12_STAGE_HS 4u
#define SUNXI_D12_STAGE_DS 5u
#define SUNXI_D12_STAGES   6u

#define SUNXI_D12_MAX_VBS       16u
#define SUNXI_D12_MAX_ELEMS     32u
#define SUNXI_D12_MAX_RTVS      8u
#define SUNXI_D12_MAX_VIEWPORTS 16u
#define SUNXI_D12_MAX_SO        4u
#define SUNXI_D12_MAX_STATIC_SAMPLERS 32u

/* Dimensions of texture views. */
#define SUNXI_D12_TEX_DIM_2D         0u
#define SUNXI_D12_TEX_DIM_2D_ARRAY   1u
#define SUNXI_D12_TEX_DIM_CUBE       2u
#define SUNXI_D12_TEX_DIM_CUBE_ARRAY 3u
#define SUNXI_D12_TEX_DIM_3D         4u
#define SUNXI_D12_TEX_DIM_1D         5u
#define SUNXI_D12_TEX_DIM_1D_ARRAY   6u

typedef struct SunxiPvrD12SigEntry {
    uint32_t system_value;
    uint32_t reg;
    uint8_t  mask;
    uint8_t  is_patch_const; /* 0 = normal input/output, 1 = patch constant signature entry */
    uint8_t  pad[2];
} SunxiPvrD12SigEntry;

#define SUNXI_D12_MEM_DEFAULT  0u
#define SUNXI_D12_MEM_UPLOAD   1u /* the CPU may write it */
#define SUNXI_D12_MEM_READBACK 2u
#define SUNXI_D12_MEM_INLINE   3u /* only good during the call: root constants */

/* A range of a buffer. */
typedef struct SunxiD12BufView {
    uint8_t *base;       /* start of the allocation (not of a placed resource) */
    uint64_t base_bytes;
    uint64_t offset;     /* of the range, from base */
    uint64_t bytes;      /* 0: no buffer */
    uint32_t kind;       /* SUNXI_D12_MEM_* */
    uint32_t dxgi_format; /* typed views */
    uint32_t is_typed;
    uint32_t pad;
} SunxiD12BufView;

#define SUNXI_D12_TEX_RENDER_TARGET 1u
#define SUNXI_D12_TEX_DEPTH_STENCIL 2u
#define SUNXI_D12_TEX_UNORDERED     4u
#define SUNXI_D12_TEX_SHARED        8u

/* A texture. The CPU shadow has the subresources in order, rows at 256 bytes. */
typedef struct SunxiD12Tex {
    void    *key;            /* its CPU address; NULL: no texture */
    uint32_t type;           /* dimensions: 1, 2 or 3 */
    uint32_t width, height;
    uint32_t depth_or_array;
    uint32_t mips;
    uint32_t samples;
    uint32_t dxgi_format;
    uint32_t flags;          /* SUNXI_D12_TEX_* */
    uint32_t row_pitch;      /* of level 0 in the CPU shadow */
    uint32_t pad;
    uint64_t alloc_bytes;
} SunxiD12Tex;

typedef struct SunxiD12TexView {
    SunxiD12Tex tex;
    uint32_t dxgi_format;
    uint32_t dim;            /* SUNXI_D12_TEX_DIM_* */
    uint32_t first_mip;
    uint32_t num_mips;       /* 0: all */
    uint32_t first_layer;    /* or slice of a volume */
    uint32_t num_layers;     /* 0: all */
    uint32_t swizzle;        /* D3D12_SHADER_4_COMPONENT_MAPPING; 0: identity */
    float    min_lod;
} SunxiD12TexView;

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

#define SUNXI_D12_BIND_CBV     0u
#define SUNXI_D12_BIND_SRV     1u
#define SUNXI_D12_BIND_UAV     2u
#define SUNXI_D12_BIND_SAMPLER 3u

/* What one register of a shader sees. Neither a buffer nor a texture: a null descriptor. */
typedef struct SunxiD12Binding {
    uint32_t cls;            /* SUNXI_D12_BIND_* */
    uint32_t reg;
    uint32_t is_buffer;
    uint32_t pad;
    SunxiD12BufView buf;
    SunxiD12TexView tex;
    SunxiD12BufView counter; /* of an append / consume buffer */
    SunxiPvrD12SamplerBinding sampler;
} SunxiD12Binding;

/* The registers that a shader uses. */
typedef struct SunxiD12Used {
    uint32_t cbvs;
    uint32_t samplers;
    uint32_t srvs[4];
    uint32_t uavs[2];
    uint32_t cbv_bytes[16];  /* declared sizes */
    uint32_t is_vertex;      /* a vertex shader, also if made for the geometry stage */
    uint32_t threads;        /* of a group of a compute shader */
    /* Registers that have another number here than in the shader. */
    uint32_t num_moved;
    struct SunxiD12Moved {
        uint32_t cls;        /* SUNXI_D12_BIND_* */
        uint32_t slot;       /* the number in the masks above and in the bindings */
        uint32_t count;
        uint32_t space, reg; /* in the shader and the root signature */
    } moved[32];
} SunxiD12Used;

typedef struct SunxiD12Stage {
    void                  *shader;   /* NULL: stage not used */
    const SunxiD12Binding *bindings;
    uint32_t               num_bindings;
    uint32_t               pad;
} SunxiD12Stage;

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
    uint32_t write_mask;
} SunxiPvrD12RtBlendDesc;

typedef struct SunxiPvrD12InputElem {
    uint32_t input_slot;
    uint32_t aligned_byte_offset;
    uint32_t dxgi_format;
    uint32_t input_register;
    uint32_t instance_step_rate;
    uint32_t per_instance;
} SunxiPvrD12InputElem;

typedef struct SunxiD12Rect { int32_t left, top, right, bottom; } SunxiD12Rect;
typedef struct SunxiD12Viewport { float x, y, width, height, min_depth, max_depth; } SunxiD12Viewport;

typedef struct SunxiD12StreamOut {
    SunxiD12BufView buf;
    SunxiD12BufView filled;  /* the counter: bytes written so far, 4 bytes */
} SunxiD12StreamOut;

typedef struct SunxiD12DispatchDesc {
    SunxiD12Stage   cs;
    uint32_t        gx, gy, gz;
    uint32_t        pad;
    SunxiD12BufView indirect;   /* bytes 0: the counts above */
} SunxiD12DispatchDesc;

typedef struct SunxiD12DrawDesc {
    SunxiD12Stage         stages[SUNXI_D12_STAGES];

    uint32_t              num_elems;
    uint32_t              num_vbs;
    SunxiPvrD12InputElem  elems[SUNXI_D12_MAX_ELEMS];
    SunxiD12BufView       vbs[SUNXI_D12_MAX_VBS];
    uint32_t              vb_strides[SUNXI_D12_MAX_VBS];
    SunxiD12BufView       ib;
    uint32_t              ib_is_32;
    uint32_t              strip_cut;      /* 0, 0xffff or 0xffffffff */

    uint32_t              num_rtvs;
    uint32_t              sample_count;   /* of the pipeline */
    SunxiD12TexView       rtvs[SUNXI_D12_MAX_RTVS]; /* tex.key NULL: none in this slot */
    SunxiD12TexView       dsv;

    uint32_t              num_viewports, num_scissors;
    SunxiD12Viewport      viewports[SUNXI_D12_MAX_VIEWPORTS];
    SunxiD12Rect          scissors[SUNXI_D12_MAX_VIEWPORTS];

    uint32_t              depth_enable, depth_write, depth_func;
    uint32_t              stencil_enable, stencil_read_mask, stencil_write_mask;
    uint32_t              stencil_ref_front, stencil_ref_back;
    SunxiPvrD12StencilOpDesc stencil_front, stencil_back;

    uint32_t              alpha_to_coverage, independent_blend, logic_op_enable, logic_op, sample_mask;
    SunxiPvrD12RtBlendDesc rt_blends[SUNXI_D12_MAX_RTVS];
    float                 blend_factor[4];

    uint32_t              topology;       /* D3D_PRIMITIVE_TOPOLOGY */
    uint32_t              wireframe;
    uint32_t              cull_mode;      /* 1=NONE, 2=FRONT, 3=BACK */
    uint32_t              front_ccw;
    uint32_t              depth_clip_disable;
    float                 depth_bias, depth_bias_clamp, slope_scaled_depth_bias;

    uint32_t              indexed, count, instance_count, start;
    int32_t               base_vertex;
    uint32_t              start_instance;

    uint32_t              num_so;
    uint32_t              so_append;      /* go on where the last draw with these targets stopped */
    SunxiD12StreamOut     so[SUNXI_D12_MAX_SO];
} SunxiD12DrawDesc;

#define SUNXI_D12_CLEAR_DEPTH   1u
#define SUNXI_D12_CLEAR_STENCIL 2u

/* One side of a texture copy: a subresource, or rows in a buffer. */
typedef struct SunxiD12CopySide {
    SunxiD12Tex     tex;         /* key NULL: the buffer */
    uint32_t        subresource;
    uint32_t        x, y, z;
    SunxiD12BufView buf;         /* from the first row on */
    uint32_t        row_pitch, slice_pitch;
} SunxiD12CopySide;

typedef struct SunxiD12CopyDesc {
    SunxiD12CopySide dst, src;
    uint32_t         width, height, depth; /* texels */
    uint32_t         pad;
} SunxiD12CopyDesc;

typedef struct SunxiD12ResolveDesc {
    SunxiD12Tex dst, src;
    uint32_t    dst_subresource, src_subresource;
    uint32_t    dst_x, dst_y, src_x, src_y, width, height;
    uint32_t    dxgi_format;
    uint32_t    pad;
} SunxiD12ResolveDesc;

/* Stream output of a vertex or geometry shader. */
typedef struct SunxiD12SoEntry {
    uint32_t stream, slot, reg, mask; /* reg ~0: a gap */
} SunxiD12SoEntry;
typedef struct SunxiD12SoDesc {
    uint32_t               num_entries, num_strides;
    const SunxiD12SoEntry *entries;
    uint32_t               strides[SUNXI_D12_MAX_SO];
    uint32_t               rasterized_stream; /* ~0: none */
    uint32_t               pad;
} SunxiD12SoDesc;

#define SUNXI_D12_QUERY_OCCLUSION        0u
#define SUNXI_D12_QUERY_BINARY_OCCLUSION 1u
#define SUNXI_D12_QUERY_STREAM_OUT       2u /* results[0] written, results[1] needed */

typedef int  (__stdcall *PFN_SunxiPvrD12CreateContext)(void **outCtx);
typedef void (__stdcall *PFN_SunxiPvrD12DestroyContext)(void *ctx);
typedef int  (__stdcall *PFN_SunxiD12CompileShader)(
    void *ctx, uint32_t stage, const uint32_t *code, uint32_t codeBytes,
    const SunxiPvrD12SigEntry *inSigs, uint32_t numIn,
    const SunxiPvrD12SigEntry *outSigs, uint32_t numOut,
    const SunxiD12SoDesc *so, void **outShader, char *errBuf, uint32_t errCap);
typedef void (__stdcall *PFN_SunxiPvrD12DestroyShader)(void *ctx, void *shader);
typedef void (__stdcall *PFN_SunxiD12ShaderUsed)(const void *shader, SunxiD12Used *out);
typedef int  (__stdcall *PFN_SunxiD12VertexStreamOut)(void *ctx, const void *vertex, const SunxiD12SoDesc *so, void **out);

/* All of these: 0 = done. */
typedef int  (__stdcall *PFN_SunxiD12Dispatch)(void *ctx, const SunxiD12DispatchDesc *desc);
typedef int  (__stdcall *PFN_SunxiD12Draw)(void *ctx, const SunxiD12DrawDesc *desc);
typedef int  (__stdcall *PFN_SunxiD12ClearRtv)(void *ctx, const SunxiD12TexView *view, const float color[4],
                                               uint32_t num_rects, const SunxiD12Rect *rects);
typedef int  (__stdcall *PFN_SunxiD12ClearDsv)(void *ctx, const SunxiD12TexView *view, uint32_t flags, float depth,
                                               uint32_t stencil, uint32_t num_rects, const SunxiD12Rect *rects);
/* values: floats if is_float, else integers, for a buffer or a texture view */
typedef int  (__stdcall *PFN_SunxiD12ClearUav)(void *ctx, const SunxiD12Binding *view, uint32_t is_float,
                                               const uint32_t values[4], uint32_t num_rects, const SunxiD12Rect *rects);
typedef int  (__stdcall *PFN_SunxiD12CopyBuffer)(void *ctx, const SunxiD12BufView *dst, const SunxiD12BufView *src);
/* Not 0: the caller copies with the CPU (block compressed and planar formats). */
typedef int  (__stdcall *PFN_SunxiD12CopyTexture)(void *ctx, const SunxiD12CopyDesc *desc);
typedef int  (__stdcall *PFN_SunxiD12Resolve)(void *ctx, const SunxiD12ResolveDesc *desc);

typedef void *(__stdcall *PFN_SunxiD12QueryCreate)(void *ctx, uint32_t type);
typedef void (__stdcall *PFN_SunxiD12QueryDestroy)(void *ctx, void *query);
typedef void (__stdcall *PFN_SunxiD12QueryBegin)(void *ctx, void *query);
typedef void (__stdcall *PFN_SunxiD12QueryEnd)(void *ctx, void *query);
typedef int  (__stdcall *PFN_SunxiD12QueryResult)(void *ctx, void *query, uint64_t results[2]); /* waits */

/* What shaders wrote so far is seen by what follows. */
typedef void (__stdcall *PFN_SunxiD12Barrier)(void *ctx);
/* The end of ExecuteCommandLists: the application may write its upload heaps again
 * and read its readback heaps once a fence signals. */
typedef void (__stdcall *PFN_SunxiD12EndExecute)(void *ctx);

/* The CPU shadow of the memory at cpu_ptr gets the current contents;
 * invalidate_after: it is about to be written and then has the newer ones. */
typedef int  (__stdcall *PFN_SunxiPvrD12SyncCpu)(void *ctx, void *cpu_ptr, uint32_t invalidate_after);
/* The memory goes: everything in bytes from cpu_ptr on, or only the texture tex. */
typedef void (__stdcall *PFN_SunxiD12Evict)(void *ctx, void *cpu_ptr, uint64_t bytes, const SunxiD12Tex *tex);
typedef void (__stdcall *PFN_SunxiPvrD12InvalidateTex)(void *ctx, void *cpu_ptr);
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

#ifdef __cplusplus
}
#endif

#endif /* SUNXI_PVR_D12_BRIDGE_H */
