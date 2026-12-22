/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/*
 * Bridge between sunxi_gpu_opencl.dll (Khronos OpenCL 3.0/1.2 ICD frontend)
 * and sunxi_gpu_umd.dll (PowerVR BXM-4-64 MC1 Gallium + NIR + PCO + CDM).
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SUNXI_CL_MAX_BUFFERS 16u
#define SUNXI_CL_MAX_IMAGES  8u
#define SUNXI_CL_MAX_ARGS    32u
#define SUNXI_CL_MAX_KERNELS 32u

typedef enum {
    SUNXI_CL_ARG_BUFFER  = 0,
    SUNXI_CL_ARG_SCALAR  = 1,
    SUNXI_CL_ARG_LOCAL   = 2,
    SUNXI_CL_ARG_IMAGE2D = 3,
    SUNXI_CL_ARG_IMAGE3D = 4,
    SUNXI_CL_ARG_SAMPLER = 5,
} SunxiPvrClArgKind;

typedef enum {
    SUNXI_CL_IMG_FMT_RGBA8_UNORM  = 0,
    SUNXI_CL_IMG_FMT_BGRA8_UNORM  = 1,
    SUNXI_CL_IMG_FMT_RGBA32_FLOAT = 2,
    SUNXI_CL_IMG_FMT_R32_FLOAT    = 3,
    SUNXI_CL_IMG_FMT_RGBA8_UINT   = 4,
    SUNXI_CL_IMG_FMT_RGBA32_UINT  = 5,
    SUNXI_CL_IMG_FMT_R8_UNORM     = 6,
    SUNXI_CL_IMG_FMT_RGBA16_FLOAT = 7,
} SunxiPvrClImageFormat;

typedef struct {
    char     name[64];
    uint32_t kind;        /* SunxiPvrClArgKind */
    uint32_t size_bytes;  /* 4 or 8 for scalars; element size for buffers */
    uint32_t is_float;
    uint32_t is_unsigned;
    uint32_t ssbo_index;  /* for SUNXI_CL_ARG_BUFFER */
    uint32_t ubo_offset;  /* byte offset inside UBO0 for SUNXI_CL_ARG_SCALAR */
} SunxiPvrClArgInfo;

typedef struct {
    char     device_name[128];
    char     driver_version[64];
    uint32_t max_compute_units;
    uint32_t max_work_group_size;
    uint32_t max_work_item_sizes[3];
    uint32_t max_clock_mhz;
    uint64_t global_mem_bytes;
    uint64_t max_alloc_bytes;
    uint32_t local_mem_bytes;
    uint32_t address_bits;
} SunxiPvrClDeviceInfo;

typedef struct {
    char              name[64];
    uint32_t          num_args;
    uint32_t          num_buffers;
    uint32_t          ubo_bytes;
    uint32_t          local_size[3]; /* compile-time workgroup size (0 = dynamic/default) */
    uint32_t          shared_bytes;
    SunxiPvrClArgInfo args[SUNXI_CL_MAX_ARGS];
    uint32_t          num_images;
} SunxiPvrClKernelInfo;

typedef int  (__stdcall *PFN_SunxiPvrClCreateContext)(void **outCtx, SunxiPvrClDeviceInfo *outInfo);
typedef void (__stdcall *PFN_SunxiPvrClDestroyContext)(void *ctx);

typedef int  (__stdcall *PFN_SunxiPvrClBufferCreate)(void *ctx, uint64_t sizeBytes, const void *initData, void **outBuf);
typedef void (__stdcall *PFN_SunxiPvrClBufferDestroy)(void *ctx, void *buf);
typedef int  (__stdcall *PFN_SunxiPvrClBufferWrite)(void *ctx, void *buf, uint64_t offset, uint64_t sizeBytes, const void *src);
typedef int  (__stdcall *PFN_SunxiPvrClBufferRead)(void *ctx, void *buf, uint64_t offset, uint64_t sizeBytes, void *dst);
typedef int  (__stdcall *PFN_SunxiPvrClBufferCopy)(void *ctx, void *srcBuf, uint64_t srcOff, void *dstBuf, uint64_t dstOff, uint64_t sizeBytes);
typedef int  (__stdcall *PFN_SunxiPvrClBufferFill)(void *ctx, void *buf, uint64_t offset, uint64_t sizeBytes, const void *pattern, uint32_t patternSize);

typedef int  (__stdcall *PFN_SunxiPvrClListSourceKernels)(
    const char *source, uint32_t sourceLen,
    char outNames[SUNXI_CL_MAX_KERNELS][64], uint32_t *outCount);
typedef int  (__stdcall *PFN_SunxiPvrClListSpirvKernels)(
    const uint32_t *words, uint32_t wordCount,
    char outNames[SUNXI_CL_MAX_KERNELS][64], uint32_t *outCount);

typedef int  (__stdcall *PFN_SunxiPvrClCompileOpenClC)(
    void *ctx, const char *source, uint32_t sourceLen, const char *entryName,
    uint32_t localX, uint32_t localY, uint32_t localZ,
    void **outKernel, SunxiPvrClKernelInfo *outInfo, char *errBuf, uint32_t errCap);
typedef int  (__stdcall *PFN_SunxiPvrClCompileSpirv)(
    void *ctx, const uint32_t *words, uint32_t wordCount, const char *entryName,
    uint32_t localX, uint32_t localY, uint32_t localZ,
    void **outKernel, SunxiPvrClKernelInfo *outInfo, char *errBuf, uint32_t errCap);
typedef void (__stdcall *PFN_SunxiPvrClDestroyKernel)(void *ctx, void *kernel);

typedef int  (__stdcall *PFN_SunxiPvrClDispatch)(
    void *ctx, void *kernel, uint32_t workDim,
    const uint32_t globalSize[3], const uint32_t localSize[3], const uint32_t globalOffset[3],
    void *const *buffers, uint32_t numBuffers,
    const void *uniformData, uint32_t uniformBytes,
    uint64_t *outStartNs, uint64_t *outEndNs);
typedef int  (__stdcall *PFN_SunxiPvrClFinish)(void *ctx);

typedef int  (__stdcall *PFN_SunxiPvrClImageCreate)(
    void *ctx, uint32_t is3d, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t format, const void *initData, uint32_t rowPitch, uint32_t slicePitch, void **outImg);
typedef void (__stdcall *PFN_SunxiPvrClImageDestroy)(void *ctx, void *img);
typedef int  (__stdcall *PFN_SunxiPvrClImageWrite)(
    void *ctx, void *img, uint32_t ox, uint32_t oy, uint32_t oz,
    uint32_t w, uint32_t h, uint32_t d, const void *src, uint32_t rowPitch, uint32_t slicePitch);
typedef int  (__stdcall *PFN_SunxiPvrClImageRead)(
    void *ctx, void *img, uint32_t ox, uint32_t oy, uint32_t oz,
    uint32_t w, uint32_t h, uint32_t d, void *dst, uint32_t rowPitch, uint32_t slicePitch);
typedef int  (__stdcall *PFN_SunxiPvrClImageCopy)(
    void *ctx, void *srcImg, uint32_t sx, uint32_t sy, uint32_t sz,
    void *dstImg, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t d);
typedef int  (__stdcall *PFN_SunxiPvrClImageFill)(
    void *ctx, void *img, uint32_t ox, uint32_t oy, uint32_t oz,
    uint32_t w, uint32_t h, uint32_t d, const void *pixelData, uint32_t pixelBytes);
typedef int  (__stdcall *PFN_SunxiPvrClDispatchEx)(
    void *ctx, void *kernel, uint32_t workDim,
    const uint32_t globalSize[3], const uint32_t localSize[3], const uint32_t globalOffset[3],
    void *const *buffers, uint32_t numBuffers,
    void *const *images, uint32_t numImages,
    const void *uniformData, uint32_t uniformBytes,
    uint64_t *outStartNs, uint64_t *outEndNs);

#ifdef __cplusplus
}
#endif
