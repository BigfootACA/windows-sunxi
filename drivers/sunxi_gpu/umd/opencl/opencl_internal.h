/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/*
 * opencl_internal.h - Shared internal declarations for the Sunxi PowerVR
 * Khronos OpenCL 3.0 / 1.2 ICD frontend (sunxi_gpu_opencl.dll).
 */
#define CL_TARGET_OPENCL_VERSION 300
#define CL_USE_DEPRECATED_OPENCL_1_2_APIS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <GL/gl.h>

#include <CL/cl.h>
#include <CL/cl_gl.h>
#include <CL/cl_d3d11.h>
#include <CL/cl_icd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "sunxi_pvr_opencl_bridge.h"

/* ============================================================================
 * Dynamic loader table for sunxi_gpu_umd.dll OpenCL bridge
 * ============================================================================ */

struct BridgeApi {
   HMODULE mod = nullptr;
   PFN_SunxiPvrClCreateContext      CreateContext = nullptr;
   PFN_SunxiPvrClDestroyContext     DestroyContext = nullptr;
   PFN_SunxiPvrClBufferCreate       BufferCreate = nullptr;
   PFN_SunxiPvrClBufferDestroy      BufferDestroy = nullptr;
   PFN_SunxiPvrClBufferWrite        BufferWrite = nullptr;
   PFN_SunxiPvrClBufferRead         BufferRead = nullptr;
   PFN_SunxiPvrClBufferCopy         BufferCopy = nullptr;
   PFN_SunxiPvrClBufferFill         BufferFill = nullptr;
   PFN_SunxiPvrClListSourceKernels  ListSourceKernels = nullptr;
   PFN_SunxiPvrClListSpirvKernels   ListSpirvKernels = nullptr;
   PFN_SunxiPvrClCompileOpenClC     CompileOpenClC = nullptr;
   PFN_SunxiPvrClCompileSpirv       CompileSpirv = nullptr;
   PFN_SunxiPvrClDestroyKernel      DestroyKernel = nullptr;
   PFN_SunxiPvrClDispatch           Dispatch = nullptr;
   PFN_SunxiPvrClDispatchEx         DispatchEx = nullptr;
   PFN_SunxiPvrClFinish             Finish = nullptr;
   PFN_SunxiPvrClImageCreate        ImageCreate = nullptr;
   PFN_SunxiPvrClImageDestroy       ImageDestroy = nullptr;
   PFN_SunxiPvrClImageWrite         ImageWrite = nullptr;
   PFN_SunxiPvrClImageRead          ImageRead = nullptr;
   PFN_SunxiPvrClImageCopy          ImageCopy = nullptr;
   PFN_SunxiPvrClImageFill          ImageFill = nullptr;
   bool initialized = false;
   bool ok = false;
};

/* ============================================================================
 * OpenCL ICD object definitions (EVERY handle begins with `dispatch`!)
 * ============================================================================ */

struct _cl_platform_id {
   const cl_icd_dispatch *dispatch;
};

struct _cl_device_id {
   const cl_icd_dispatch *dispatch;
   SunxiPvrClDeviceInfo info;
   bool info_valid;
};

struct _cl_context {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   void *pvr_ctx = nullptr;
   cl_device_id device = nullptr;
   std::vector<cl_context_properties> props;
};

struct _cl_command_queue {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   cl_context ctx = nullptr;
   cl_device_id device = nullptr;
   cl_command_queue_properties props = 0;
};

enum class ClInteropKind {
   None = 0,
   D3D11Buffer,
   D3D11Tex2D,
   D3D11Tex3D,
   GlBuffer,
   GlTex2D,
   GlTex3D,
};

struct _cl_mem {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   cl_context ctx = nullptr;
   void *pvr_buf = nullptr;
   void *pvr_img = nullptr;
   cl_mem_object_type mem_type = CL_MEM_OBJECT_BUFFER;
   cl_mem_flags flags = 0;
   size_t size = 0;
   void *host_ptr = nullptr;
   cl_mem parent = nullptr;
   size_t offset = 0;
   /* Image metadata */
   cl_image_format img_format = {};
   uint32_t bridge_fmt = 0;
   size_t img_width = 0, img_height = 0, img_depth = 1;
   size_t img_elem_size = 0, img_row_pitch = 0, img_slice_pitch = 0;
   /* Interop metadata (D3D11 / OpenGL sharing) */
   ClInteropKind interop = ClInteropKind::None;
   ID3D11Resource *d3d11_res = nullptr;
   UINT d3d11_subres = 0;
   DXGI_FORMAT d3d11_dxgi_fmt = DXGI_FORMAT_UNKNOWN;
   GLuint gl_name = 0;
   GLenum gl_target = 0;
   GLint gl_miplevel = 0;
};

struct _cl_sampler {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   cl_context ctx = nullptr;
   cl_bool normalized_coords = CL_FALSE;
   cl_addressing_mode addressing_mode = CL_ADDRESS_CLAMP_TO_EDGE;
   cl_filter_mode filter_mode = CL_FILTER_NEAREST;
};

struct _cl_program {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   cl_context ctx = nullptr;
   bool is_spirv = false;
   std::string source;
   std::vector<uint32_t> spirv;
   std::string build_options;
   std::string build_log;
   cl_build_status build_status = CL_BUILD_NONE;
   std::vector<std::string> kernel_names;
};

struct _cl_kernel {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   cl_program prog = nullptr;
   std::string name;
   void *pvr_kernel = nullptr;
   SunxiPvrClKernelInfo info = {};
   void *bound_bufs[SUNXI_CL_MAX_BUFFERS] = {};
   void *bound_imgs[SUNXI_CL_MAX_IMAGES] = {};
   uint8_t scalar_data[256] = {};
   uint32_t scalar_bytes = 0;
};

struct _cl_event {
   const cl_icd_dispatch *dispatch;
   std::atomic<cl_uint> refcount{1};
   cl_context ctx = nullptr;
   cl_command_queue queue = nullptr;
   cl_command_type type = CL_COMMAND_USER;
   cl_int status = CL_COMPLETE;
   cl_ulong t_queued = 0, t_submit = 0, t_start = 0, t_end = 0;
};

/* ============================================================================
 * Shared ICD globals & internal helpers
 * ============================================================================ */

extern BridgeApi       g_Bridge;
extern cl_icd_dispatch g_Dispatch;
extern _cl_platform_id g_Platform;
extern _cl_device_id   g_Device;

bool EnsureBridge();
void EnsureDeviceInfo();
cl_event MakeCompletedEvent(cl_context ctx, cl_command_queue q, cl_command_type type,
                            uint64_t t0, uint64_t t1);
uint64_t NowNs();

void *LookupInteropExtensionFunction(const char *func_name);
void InitInteropDispatch(cl_icd_dispatch *d);

static inline cl_int WriteInfo(const void *src, size_t src_len, size_t param_size, void *param_val, size_t *param_ret)
{
   if (param_ret) *param_ret = src_len;
   if (param_val) {
      if (param_size < src_len) return CL_INVALID_VALUE;
      memcpy(param_val, src, src_len);
   }
   return CL_SUCCESS;
}

static inline cl_int WriteStr(const char *s, size_t param_size, void *param_val, size_t *param_ret)
{
   return WriteInfo(s, strlen(s) + 1, param_size, param_val, param_ret);
}

template <typename T>
static inline cl_int WriteVal(const T &v, size_t param_size, void *param_val, size_t *param_ret)
{
   return WriteInfo(&v, sizeof(T), param_size, param_val, param_ret);
}
