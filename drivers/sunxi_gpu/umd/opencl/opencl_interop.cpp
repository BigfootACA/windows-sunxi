/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * opencl_interop.cpp - OpenCL sharing interop extensions
 * (cl_khr_d3d11_sharing and cl_khr_gl_sharing) for Imagination PowerVR
 * BXM-4-64 MC1 (Allwinner A733 / sunxi_gpu).
 */
#include "opencl_internal.h"

/* ============================================================================
 * cl_khr_d3d11_sharing (D3D11 Buffer & 2D/3D Texture Interop)
 * ============================================================================ */

static bool DxgiToClImageFmt(DXGI_FORMAT dxgi, cl_image_format *outFmt)
{
   switch (dxgi) {
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      *outFmt = { CL_RGBA, CL_UNORM_INT8 }; return true;
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      *outFmt = { CL_BGRA, CL_UNORM_INT8 }; return true;
   case DXGI_FORMAT_R32G32B32A32_FLOAT:
      *outFmt = { CL_RGBA, CL_FLOAT }; return true;
   case DXGI_FORMAT_R32_FLOAT:
      *outFmt = { CL_R, CL_FLOAT }; return true;
   case DXGI_FORMAT_R8G8B8A8_UINT:
      *outFmt = { CL_RGBA, CL_UNSIGNED_INT8 }; return true;
   case DXGI_FORMAT_R32G32B32A32_UINT:
      *outFmt = { CL_RGBA, CL_UNSIGNED_INT32 }; return true;
   case DXGI_FORMAT_R8_UNORM:
      *outFmt = { CL_R, CL_UNORM_INT8 }; return true;
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
      *outFmt = { CL_RGBA, CL_HALF_FLOAT }; return true;
   default: return false;
   }
}

static bool SyncD3D11Mem(cl_command_queue q, cl_mem m, bool acquire)
{
   if (!q || !m || !m->d3d11_res) return false;
   ID3D11Device *dev = nullptr;
   m->d3d11_res->GetDevice(&dev);
   if (!dev) return false;
   ID3D11DeviceContext *dc = nullptr;
   dev->GetImmediateContext(&dc);
   if (!dc) { dev->Release(); return false; }

   bool ok = false;
   if (m->interop == ClInteropKind::D3D11Buffer && m->pvr_buf) {
      D3D11_BUFFER_DESC bd = {};
      static_cast<ID3D11Buffer *>(m->d3d11_res)->GetDesc(&bd);
      D3D11_BUFFER_DESC stgDesc = {};
      stgDesc.ByteWidth = bd.ByteWidth;
      stgDesc.Usage = D3D11_USAGE_STAGING;
      stgDesc.CPUAccessFlags = acquire ? D3D11_CPU_ACCESS_READ : D3D11_CPU_ACCESS_WRITE;
      ID3D11Buffer *stg = nullptr;
      if (SUCCEEDED(dev->CreateBuffer(&stgDesc, nullptr, &stg)) && stg) {
         if (acquire) {
            dc->CopyResource(stg, m->d3d11_res);
            D3D11_MAPPED_SUBRESOURCE ms = {};
            if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
               ok = (g_Bridge.BufferWrite(q->ctx->pvr_ctx, m->pvr_buf, 0, bd.ByteWidth, ms.pData) == 0);
               dc->Unmap(stg, 0);
            }
         } else {
            g_Bridge.Finish(q->ctx->pvr_ctx);
            D3D11_MAPPED_SUBRESOURCE ms = {};
            if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_WRITE, 0, &ms))) {
               ok = (g_Bridge.BufferRead(q->ctx->pvr_ctx, m->pvr_buf, 0, bd.ByteWidth, ms.pData) == 0);
               dc->Unmap(stg, 0);
               if (ok) dc->CopyResource(m->d3d11_res, stg);
            }
         }
         stg->Release();
      }
   } else if (m->interop == ClInteropKind::D3D11Tex2D && m->pvr_img) {
      D3D11_TEXTURE2D_DESC td = {};
      static_cast<ID3D11Texture2D *>(m->d3d11_res)->GetDesc(&td);
      D3D11_TEXTURE2D_DESC stgDesc = {};
      stgDesc.Width = td.Width; stgDesc.Height = td.Height;
      stgDesc.MipLevels = 1; stgDesc.ArraySize = 1;
      stgDesc.Format = td.Format; stgDesc.SampleDesc.Count = 1;
      stgDesc.Usage = D3D11_USAGE_STAGING;
      stgDesc.CPUAccessFlags = acquire ? D3D11_CPU_ACCESS_READ : D3D11_CPU_ACCESS_WRITE;
      ID3D11Texture2D *stg = nullptr;
      if (SUCCEEDED(dev->CreateTexture2D(&stgDesc, nullptr, &stg)) && stg) {
         if (acquire) {
            dc->CopySubresourceRegion(stg, 0, 0, 0, 0, m->d3d11_res, m->d3d11_subres, nullptr);
            D3D11_MAPPED_SUBRESOURCE ms = {};
            if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
               ok = (g_Bridge.ImageWrite(q->ctx->pvr_ctx, m->pvr_img, 0, 0, 0,
                                         td.Width, td.Height, 1, ms.pData, ms.RowPitch, 0) == 0);
               dc->Unmap(stg, 0);
            }
         } else {
            g_Bridge.Finish(q->ctx->pvr_ctx);
            D3D11_MAPPED_SUBRESOURCE ms = {};
            if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_WRITE, 0, &ms))) {
               ok = (g_Bridge.ImageRead(q->ctx->pvr_ctx, m->pvr_img, 0, 0, 0,
                                        td.Width, td.Height, 1, ms.pData, ms.RowPitch, 0) == 0);
               dc->Unmap(stg, 0);
               if (ok) dc->CopySubresourceRegion(m->d3d11_res, m->d3d11_subres, 0, 0, 0, stg, 0, nullptr);
            }
         }
         stg->Release();
      }
   } else if (m->interop == ClInteropKind::D3D11Tex3D && m->pvr_img) {
      D3D11_TEXTURE3D_DESC td = {};
      static_cast<ID3D11Texture3D *>(m->d3d11_res)->GetDesc(&td);
      D3D11_TEXTURE3D_DESC stgDesc = {};
      stgDesc.Width = td.Width; stgDesc.Height = td.Height; stgDesc.Depth = td.Depth;
      stgDesc.MipLevels = 1; stgDesc.Format = td.Format;
      stgDesc.Usage = D3D11_USAGE_STAGING;
      stgDesc.CPUAccessFlags = acquire ? D3D11_CPU_ACCESS_READ : D3D11_CPU_ACCESS_WRITE;
      ID3D11Texture3D *stg = nullptr;
      if (SUCCEEDED(dev->CreateTexture3D(&stgDesc, nullptr, &stg)) && stg) {
         if (acquire) {
            dc->CopySubresourceRegion(stg, 0, 0, 0, 0, m->d3d11_res, m->d3d11_subres, nullptr);
            D3D11_MAPPED_SUBRESOURCE ms = {};
            if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
               ok = (g_Bridge.ImageWrite(q->ctx->pvr_ctx, m->pvr_img, 0, 0, 0,
                                         td.Width, td.Height, td.Depth, ms.pData, ms.RowPitch, ms.DepthPitch) == 0);
               dc->Unmap(stg, 0);
            }
         } else {
            g_Bridge.Finish(q->ctx->pvr_ctx);
            D3D11_MAPPED_SUBRESOURCE ms = {};
            if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_WRITE, 0, &ms))) {
               ok = (g_Bridge.ImageRead(q->ctx->pvr_ctx, m->pvr_img, 0, 0, 0,
                                        td.Width, td.Height, td.Depth, ms.pData, ms.RowPitch, ms.DepthPitch) == 0);
               dc->Unmap(stg, 0);
               if (ok) dc->CopySubresourceRegion(m->d3d11_res, m->d3d11_subres, 0, 0, 0, stg, 0, nullptr);
            }
         }
         stg->Release();
      }
   }
   dc->Release();
   dev->Release();
   return ok;
}

extern "C" {

CL_API_ENTRY cl_int CL_API_CALL
clGetDeviceIDsFromD3D11KHR(cl_platform_id platform, cl_d3d11_device_source_khr,
                           void *, cl_d3d11_device_set_khr,
                           cl_uint num_entries, cl_device_id *devices, cl_uint *num_devices)
{
   if (platform && platform != &g_Platform) return CL_INVALID_PLATFORM;
   EnsureDeviceInfo();
   if (num_devices) *num_devices = 1;
   if (devices && num_entries > 0) devices[0] = &g_Device;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromD3D11BufferKHR(cl_context ctx, cl_mem_flags flags, ID3D11Buffer *resource, cl_int *errcode_ret)
{
   if (!ctx || !resource) { if (errcode_ret) *errcode_ret = CL_INVALID_D3D11_RESOURCE_KHR; return nullptr; }
   D3D11_BUFFER_DESC bd = {};
   resource->GetDesc(&bd);
   cl_mem m = clCreateBuffer(ctx, flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY),
                             bd.ByteWidth, nullptr, errcode_ret);
   if (m) {
      m->interop = ClInteropKind::D3D11Buffer;
      m->d3d11_res = resource;
      resource->AddRef();
   }
   return m;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromD3D11Texture2DKHR(cl_context ctx, cl_mem_flags flags, ID3D11Texture2D *resource,
                              UINT subresource, cl_int *errcode_ret)
{
   if (!ctx || !resource) { if (errcode_ret) *errcode_ret = CL_INVALID_D3D11_RESOURCE_KHR; return nullptr; }
   D3D11_TEXTURE2D_DESC td = {};
   resource->GetDesc(&td);
   cl_image_format fmt = {};
   if (!DxgiToClImageFmt(td.Format, &fmt)) {
      if (errcode_ret) *errcode_ret = CL_IMAGE_FORMAT_NOT_SUPPORTED; return nullptr;
   }
   cl_mem m = clCreateImage2D(ctx, flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY),
                              &fmt, td.Width, td.Height, 0, nullptr, errcode_ret);
   if (m) {
      m->interop = ClInteropKind::D3D11Tex2D;
      m->d3d11_res = resource;
      m->d3d11_subres = subresource;
      m->d3d11_dxgi_fmt = td.Format;
      resource->AddRef();
   }
   return m;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromD3D11Texture3DKHR(cl_context ctx, cl_mem_flags flags, ID3D11Texture3D *resource,
                              UINT subresource, cl_int *errcode_ret)
{
   if (!ctx || !resource) { if (errcode_ret) *errcode_ret = CL_INVALID_D3D11_RESOURCE_KHR; return nullptr; }
   D3D11_TEXTURE3D_DESC td = {};
   resource->GetDesc(&td);
   cl_image_format fmt = {};
   if (!DxgiToClImageFmt(td.Format, &fmt)) {
      if (errcode_ret) *errcode_ret = CL_IMAGE_FORMAT_NOT_SUPPORTED; return nullptr;
   }
   cl_mem m = clCreateImage3D(ctx, flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY),
                              &fmt, td.Width, td.Height, td.Depth, 0, 0, nullptr, errcode_ret);
   if (m) {
      m->interop = ClInteropKind::D3D11Tex3D;
      m->d3d11_res = resource;
      m->d3d11_subres = subresource;
      m->d3d11_dxgi_fmt = td.Format;
      resource->AddRef();
   }
   return m;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueAcquireD3D11ObjectsKHR(cl_command_queue q, cl_uint num_objects, const cl_mem *mem_objects,
                                cl_uint, const cl_event *, cl_event *event)
{
   if (!q || (num_objects && !mem_objects)) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   for (cl_uint i = 0; i < num_objects; ++i) {
      if (!SyncD3D11Mem(q, mem_objects[i], true)) return CL_INVALID_D3D11_RESOURCE_KHR;
   }
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_ACQUIRE_D3D11_OBJECTS_KHR, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueReleaseD3D11ObjectsKHR(cl_command_queue q, cl_uint num_objects, const cl_mem *mem_objects,
                                cl_uint, const cl_event *, cl_event *event)
{
   if (!q || (num_objects && !mem_objects)) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   for (cl_uint i = 0; i < num_objects; ++i) {
      if (!SyncD3D11Mem(q, mem_objects[i], false)) return CL_INVALID_D3D11_RESOURCE_KHR;
   }
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_RELEASE_D3D11_OBJECTS_KHR, t0, t1);
   return CL_SUCCESS;
}

} /* extern "C" */

/* ============================================================================
 * cl_khr_gl_sharing (OpenGL Buffer & 2D/3D Texture Interop via dynamic opengl32)
 * ============================================================================ */

#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER   0x8892
#define GL_BUFFER_SIZE    0x8764
#endif
#ifndef GL_TEXTURE_3D
#define GL_TEXTURE_3D     0x806F
#define GL_TEXTURE_DEPTH  0x8071
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F        0x8814
#define GL_R32F           0x822E
#define GL_RED            0x1903
#endif
typedef void (APIENTRY *PFN_glFinish)(void);
typedef void (APIENTRY *PFN_glBindTexture)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glGetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint *);
typedef void (APIENTRY *PFN_glGetTexImage)(GLenum, GLint, GLenum, GLenum, void *);
typedef void (APIENTRY *PFN_glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
typedef void (APIENTRY *PFN_glTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *);
typedef void (APIENTRY *PFN_glBindBuffer)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glGetBufferParameteriv)(GLenum, GLenum, GLint *);
typedef void (APIENTRY *PFN_glGetBufferSubData)(GLenum, ptrdiff_t, ptrdiff_t, void *);
typedef void (APIENTRY *PFN_glBufferSubData)(GLenum, ptrdiff_t, ptrdiff_t, const void *);
typedef PROC (WINAPI *PFN_wglGetProcAddress)(LPCSTR);

struct DynGlApi {
   PFN_glFinish Finish = nullptr;
   PFN_glBindTexture BindTexture = nullptr;
   PFN_glGetTexLevelParameteriv GetTexLevelParameteriv = nullptr;
   PFN_glGetTexImage GetTexImage = nullptr;
   PFN_glTexSubImage2D TexSubImage2D = nullptr;
   PFN_glTexSubImage3D TexSubImage3D = nullptr;
   PFN_glBindBuffer BindBuffer = nullptr;
   PFN_glGetBufferParameteriv GetBufferParameteriv = nullptr;
   PFN_glGetBufferSubData GetBufferSubData = nullptr;
   PFN_glBufferSubData BufferSubData = nullptr;
};

static bool LoadDynGl(DynGlApi &gl)
{
   HMODULE mod = GetModuleHandleW(L"opengl32.dll");
   if (!mod) mod = LoadLibraryW(L"opengl32.dll");
   if (!mod) return false;
   auto pWgl = (PFN_wglGetProcAddress)GetProcAddress(mod, "wglGetProcAddress");
   auto getFn = [&](const char *name) -> void * {
      void *p = pWgl ? (void *)pWgl(name) : nullptr;
      if (!p) p = (void *)GetProcAddress(mod, name);
      return p;
   };
   gl.Finish = (PFN_glFinish)getFn("glFinish");
   gl.BindTexture = (PFN_glBindTexture)getFn("glBindTexture");
   gl.GetTexLevelParameteriv = (PFN_glGetTexLevelParameteriv)getFn("glGetTexLevelParameteriv");
   gl.GetTexImage = (PFN_glGetTexImage)getFn("glGetTexImage");
   gl.TexSubImage2D = (PFN_glTexSubImage2D)getFn("glTexSubImage2D");
   gl.TexSubImage3D = (PFN_glTexSubImage3D)getFn("glTexSubImage3D");
   gl.BindBuffer = (PFN_glBindBuffer)getFn("glBindBuffer");
   gl.GetBufferParameteriv = (PFN_glGetBufferParameteriv)getFn("glGetBufferParameteriv");
   gl.GetBufferSubData = (PFN_glGetBufferSubData)getFn("glGetBufferSubData");
   gl.BufferSubData = (PFN_glBufferSubData)getFn("glBufferSubData");
   return gl.Finish != nullptr;
}

static bool SyncGlMem(cl_command_queue q, cl_mem m, bool acquire)
{
   if (!q || !m || !m->gl_name) return false;
   DynGlApi gl;
   if (!LoadDynGl(gl)) return false;

   if (m->interop == ClInteropKind::GlBuffer && m->pvr_buf) {
      if (!gl.BindBuffer || !gl.GetBufferSubData || !gl.BufferSubData) return false;
      std::vector<uint8_t> tmp(m->size);
      gl.BindBuffer(GL_ARRAY_BUFFER, m->gl_name);
      bool ok = false;
      if (acquire) {
         gl.Finish();
         gl.GetBufferSubData(GL_ARRAY_BUFFER, 0, (ptrdiff_t)m->size, tmp.data());
         ok = (g_Bridge.BufferWrite(q->ctx->pvr_ctx, m->pvr_buf, 0, m->size, tmp.data()) == 0);
      } else {
         g_Bridge.Finish(q->ctx->pvr_ctx);
         ok = (g_Bridge.BufferRead(q->ctx->pvr_ctx, m->pvr_buf, 0, m->size, tmp.data()) == 0);
         if (ok) gl.BufferSubData(GL_ARRAY_BUFFER, 0, (ptrdiff_t)m->size, tmp.data());
      }
      gl.BindBuffer(GL_ARRAY_BUFFER, 0);
      return ok;
   }
   if ((m->interop == ClInteropKind::GlTex2D || m->interop == ClInteropKind::GlTex3D) && m->pvr_img) {
      if (!gl.BindTexture || !gl.GetTexImage) return false;
      GLenum glFmt = (m->bridge_fmt == SUNXI_CL_IMG_FMT_R32_FLOAT) ? GL_RED : GL_RGBA;
      GLenum glType = (m->bridge_fmt == SUNXI_CL_IMG_FMT_RGBA32_FLOAT || m->bridge_fmt == SUNXI_CL_IMG_FMT_R32_FLOAT)
                      ? GL_FLOAT : GL_UNSIGNED_BYTE;
      std::vector<uint8_t> tmp(m->size);
      gl.BindTexture(m->gl_target, m->gl_name);
      bool ok = false;
      if (acquire) {
         gl.Finish();
         gl.GetTexImage(m->gl_target, m->gl_miplevel, glFmt, glType, tmp.data());
         ok = (g_Bridge.ImageWrite(q->ctx->pvr_ctx, m->pvr_img, 0, 0, 0,
                                   (uint32_t)m->img_width, (uint32_t)m->img_height, (uint32_t)m->img_depth,
                                   tmp.data(), (uint32_t)m->img_row_pitch, (uint32_t)m->img_slice_pitch) == 0);
      } else {
         g_Bridge.Finish(q->ctx->pvr_ctx);
         ok = (g_Bridge.ImageRead(q->ctx->pvr_ctx, m->pvr_img, 0, 0, 0,
                                  (uint32_t)m->img_width, (uint32_t)m->img_height, (uint32_t)m->img_depth,
                                  tmp.data(), (uint32_t)m->img_row_pitch, (uint32_t)m->img_slice_pitch) == 0);
         if (ok) {
            if (m->interop == ClInteropKind::GlTex3D && gl.TexSubImage3D) {
               gl.TexSubImage3D(m->gl_target, m->gl_miplevel, 0, 0, 0,
                                (GLsizei)m->img_width, (GLsizei)m->img_height, (GLsizei)m->img_depth,
                                glFmt, glType, tmp.data());
            } else if (gl.TexSubImage2D) {
               gl.TexSubImage2D(m->gl_target, m->gl_miplevel, 0, 0,
                                (GLsizei)m->img_width, (GLsizei)m->img_height,
                                glFmt, glType, tmp.data());
            }
         }
      }
      gl.BindTexture(m->gl_target, 0);
      return ok;
   }
   return false;
}

extern "C" {

CL_API_ENTRY cl_int CL_API_CALL
clGetGLContextInfoKHR(const cl_context_properties *, cl_gl_context_info param_name,
                      size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   EnsureDeviceInfo();
   if (param_name == CL_CURRENT_DEVICE_FOR_GL_CONTEXT_KHR || param_name == CL_DEVICES_FOR_GL_CONTEXT_KHR) {
      return WriteVal<cl_device_id>(&g_Device, param_value_size, param_value, param_value_size_ret);
   }
   return CL_INVALID_VALUE;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromGLBuffer(cl_context ctx, cl_mem_flags flags, cl_GLuint bufobj, cl_int *errcode_ret)
{
   if (!ctx || !bufobj) { if (errcode_ret) *errcode_ret = CL_INVALID_GL_OBJECT; return nullptr; }
   DynGlApi gl;
   if (!LoadDynGl(gl) || !gl.BindBuffer || !gl.GetBufferParameteriv) {
      if (errcode_ret) *errcode_ret = CL_INVALID_GL_OBJECT; return nullptr;
   }
   GLint sz = 0;
   gl.BindBuffer(GL_ARRAY_BUFFER, bufobj);
   gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &sz);
   gl.BindBuffer(GL_ARRAY_BUFFER, 0);
   if (sz <= 0) { if (errcode_ret) *errcode_ret = CL_INVALID_GL_OBJECT; return nullptr; }
   cl_mem m = clCreateBuffer(ctx, flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY),
                             (size_t)sz, nullptr, errcode_ret);
   if (m) {
      m->interop = ClInteropKind::GlBuffer;
      m->gl_name = bufobj;
   }
   return m;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromGLTexture(cl_context ctx, cl_mem_flags flags, cl_GLenum target,
                      cl_GLint miplevel, cl_GLuint texture, cl_int *errcode_ret)
{
   if (!ctx || !texture) { if (errcode_ret) *errcode_ret = CL_INVALID_GL_OBJECT; return nullptr; }
   DynGlApi gl;
   if (!LoadDynGl(gl) || !gl.BindTexture || !gl.GetTexLevelParameteriv) {
      if (errcode_ret) *errcode_ret = CL_INVALID_GL_OBJECT; return nullptr;
   }
   const bool is3d = (target == GL_TEXTURE_3D);
   GLint w = 0, h = 0, d = 1, ifmt = 0;
   gl.BindTexture(target, texture);
   gl.GetTexLevelParameteriv(target, miplevel, GL_TEXTURE_WIDTH, &w);
   gl.GetTexLevelParameteriv(target, miplevel, GL_TEXTURE_HEIGHT, &h);
   if (is3d) gl.GetTexLevelParameteriv(target, miplevel, GL_TEXTURE_DEPTH, &d);
   gl.GetTexLevelParameteriv(target, miplevel, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
   gl.BindTexture(target, 0);
   if (w <= 0 || h <= 0 || d <= 0) {
      if (errcode_ret) *errcode_ret = CL_INVALID_GL_OBJECT; return nullptr;
   }
   cl_image_format fmt = { CL_RGBA, CL_UNORM_INT8 };
   if (ifmt == GL_RGBA32F) fmt = { CL_RGBA, CL_FLOAT };
   else if (ifmt == GL_R32F) fmt = { CL_R, CL_FLOAT };

   cl_mem m = is3d
      ? clCreateImage3D(ctx, flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY),
                        &fmt, (size_t)w, (size_t)h, (size_t)d, 0, 0, nullptr, errcode_ret)
      : clCreateImage2D(ctx, flags & (CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY),
                        &fmt, (size_t)w, (size_t)h, 0, nullptr, errcode_ret);
   if (m) {
      m->interop = is3d ? ClInteropKind::GlTex3D : ClInteropKind::GlTex2D;
      m->gl_name = texture;
      m->gl_target = target;
      m->gl_miplevel = miplevel;
   }
   return m;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromGLTexture2D(cl_context ctx, cl_mem_flags flags, cl_GLenum target,
                        cl_GLint miplevel, cl_GLuint texture, cl_int *err)
{
   return clCreateFromGLTexture(ctx, flags, target, miplevel, texture, err);
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateFromGLTexture3D(cl_context ctx, cl_mem_flags flags, cl_GLenum target,
                        cl_GLint miplevel, cl_GLuint texture, cl_int *err)
{
   return clCreateFromGLTexture(ctx, flags, target, miplevel, texture, err);
}

CL_API_ENTRY cl_int CL_API_CALL
clGetGLObjectInfo(cl_mem m, cl_gl_object_type *gl_object_type, cl_GLuint *gl_object_name)
{
   if (!m || m->gl_name == 0) return CL_INVALID_GL_OBJECT;
   if (gl_object_type) {
      if (m->interop == ClInteropKind::GlBuffer) *gl_object_type = CL_GL_OBJECT_BUFFER;
      else if (m->interop == ClInteropKind::GlTex3D) *gl_object_type = CL_GL_OBJECT_TEXTURE3D;
      else *gl_object_type = CL_GL_OBJECT_TEXTURE2D;
   }
   if (gl_object_name) *gl_object_name = m->gl_name;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetGLTextureInfo(cl_mem m, cl_gl_texture_info param_name,
                   size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!m || (m->interop != ClInteropKind::GlTex2D && m->interop != ClInteropKind::GlTex3D))
      return CL_INVALID_GL_OBJECT;
   if (param_name == CL_GL_TEXTURE_TARGET)
      return WriteVal<cl_GLenum>(m->gl_target, param_value_size, param_value, param_value_size_ret);
   if (param_name == CL_GL_MIPMAP_LEVEL)
      return WriteVal<cl_GLint>(m->gl_miplevel, param_value_size, param_value, param_value_size_ret);
   return CL_INVALID_VALUE;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueAcquireGLObjects(cl_command_queue q, cl_uint num_objects, const cl_mem *mem_objects,
                          cl_uint, const cl_event *, cl_event *event)
{
   if (!q || (num_objects && !mem_objects)) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   for (cl_uint i = 0; i < num_objects; ++i) {
      if (!SyncGlMem(q, mem_objects[i], true)) return CL_INVALID_GL_OBJECT;
   }
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_ACQUIRE_GL_OBJECTS, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueReleaseGLObjects(cl_command_queue q, cl_uint num_objects, const cl_mem *mem_objects,
                          cl_uint, const cl_event *, cl_event *event)
{
   if (!q || (num_objects && !mem_objects)) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   for (cl_uint i = 0; i < num_objects; ++i) {
      if (!SyncGlMem(q, mem_objects[i], false)) return CL_INVALID_GL_OBJECT;
   }
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_RELEASE_GL_OBJECTS, t0, t1);
   return CL_SUCCESS;
}

} /* extern "C" */

/* ============================================================================
 * Interop extension lookup & ICD dispatch wiring
 * ============================================================================ */

void *LookupInteropExtensionFunction(const char *func_name)
{
   if (strcmp(func_name, "clGetDeviceIDsFromD3D11KHR") == 0) return (void *)&clGetDeviceIDsFromD3D11KHR;
   if (strcmp(func_name, "clCreateFromD3D11BufferKHR") == 0) return (void *)&clCreateFromD3D11BufferKHR;
   if (strcmp(func_name, "clCreateFromD3D11Texture2DKHR") == 0) return (void *)&clCreateFromD3D11Texture2DKHR;
   if (strcmp(func_name, "clCreateFromD3D11Texture3DKHR") == 0) return (void *)&clCreateFromD3D11Texture3DKHR;
   if (strcmp(func_name, "clEnqueueAcquireD3D11ObjectsKHR") == 0) return (void *)&clEnqueueAcquireD3D11ObjectsKHR;
   if (strcmp(func_name, "clEnqueueReleaseD3D11ObjectsKHR") == 0) return (void *)&clEnqueueReleaseD3D11ObjectsKHR;
   if (strcmp(func_name, "clGetGLContextInfoKHR") == 0) return (void *)&clGetGLContextInfoKHR;
   if (strcmp(func_name, "clCreateFromGLBuffer") == 0) return (void *)&clCreateFromGLBuffer;
   if (strcmp(func_name, "clCreateFromGLTexture") == 0) return (void *)&clCreateFromGLTexture;
   if (strcmp(func_name, "clCreateFromGLTexture2D") == 0) return (void *)&clCreateFromGLTexture2D;
   if (strcmp(func_name, "clCreateFromGLTexture3D") == 0) return (void *)&clCreateFromGLTexture3D;
   if (strcmp(func_name, "clGetGLObjectInfo") == 0) return (void *)&clGetGLObjectInfo;
   if (strcmp(func_name, "clGetGLTextureInfo") == 0) return (void *)&clGetGLTextureInfo;
   if (strcmp(func_name, "clEnqueueAcquireGLObjects") == 0) return (void *)&clEnqueueAcquireGLObjects;
   if (strcmp(func_name, "clEnqueueReleaseGLObjects") == 0) return (void *)&clEnqueueReleaseGLObjects;
   return nullptr;
}

void InitInteropDispatch(cl_icd_dispatch *d)
{
   d->clGetDeviceIDsFromD3D11KHR = &clGetDeviceIDsFromD3D11KHR;
   d->clCreateFromD3D11BufferKHR = &clCreateFromD3D11BufferKHR;
   d->clCreateFromD3D11Texture2DKHR = &clCreateFromD3D11Texture2DKHR;
   d->clCreateFromD3D11Texture3DKHR = &clCreateFromD3D11Texture3DKHR;
   d->clEnqueueAcquireD3D11ObjectsKHR = &clEnqueueAcquireD3D11ObjectsKHR;
   d->clEnqueueReleaseD3D11ObjectsKHR = &clEnqueueReleaseD3D11ObjectsKHR;
   d->clGetGLContextInfoKHR = &clGetGLContextInfoKHR;
   d->clCreateFromGLBuffer = &clCreateFromGLBuffer;
   d->clCreateFromGLTexture = &clCreateFromGLTexture;
   d->clCreateFromGLTexture2D = &clCreateFromGLTexture2D;
   d->clCreateFromGLTexture3D = &clCreateFromGLTexture3D;
   d->clGetGLObjectInfo = &clGetGLObjectInfo;
   d->clGetGLTextureInfo = &clGetGLTextureInfo;
   d->clEnqueueAcquireGLObjects = &clEnqueueAcquireGLObjects;
   d->clEnqueueReleaseGLObjects = &clEnqueueReleaseGLObjects;
}
