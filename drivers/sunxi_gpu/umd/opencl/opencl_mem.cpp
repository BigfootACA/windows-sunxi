/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * opencl_mem.cpp - OpenCL memory object, buffer, 2D/3D image, and sampler APIs
 * for Imagination PowerVR BXM-4-64 MC1 (Allwinner A733 / sunxi_gpu).
 */
#include "opencl_internal.h"

/* ============================================================================
 * OpenCL Buffers & Memory Object Lifecycle
 * ============================================================================ */

extern "C" {

CL_API_ENTRY cl_mem CL_API_CALL
clCreateBuffer(cl_context ctx, cl_mem_flags flags, size_t size, void *host_ptr, cl_int *errcode_ret)
{
   if (!ctx) { if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT; return nullptr; }
   if (!size) { if (errcode_ret) *errcode_ret = CL_INVALID_BUFFER_SIZE; return nullptr; }
   const void *init_data = ((flags & (CL_MEM_COPY_HOST_PTR | CL_MEM_USE_HOST_PTR)) && host_ptr) ? host_ptr : nullptr;
   void *pvr_buf = nullptr;
   if (g_Bridge.BufferCreate(ctx->pvr_ctx, size, init_data, &pvr_buf) != 0) {
      if (errcode_ret) *errcode_ret = CL_MEM_OBJECT_ALLOCATION_FAILURE;
      return nullptr;
   }
   auto *m = new _cl_mem();
   m->dispatch = &g_Dispatch;
   m->ctx = ctx;
   m->pvr_buf = pvr_buf;
   m->flags = flags;
   m->size = size;
   m->host_ptr = (flags & CL_MEM_USE_HOST_PTR) ? host_ptr : nullptr;
   clRetainContext(ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return m;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateSubBuffer(cl_mem buffer, cl_mem_flags flags, cl_buffer_create_type type,
                  const void *info, cl_int *errcode_ret)
{
   if (!buffer || type != CL_BUFFER_CREATE_TYPE_REGION || !info) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   const auto *reg = (const cl_buffer_region *)info;
   if (!reg->size || reg->origin + reg->size > buffer->size) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   auto *m = new _cl_mem();
   m->dispatch = &g_Dispatch;
   m->ctx = buffer->ctx;
   m->pvr_buf = buffer->pvr_buf;
   m->flags = flags ? flags : buffer->flags;
   m->size = reg->size;
   m->parent = buffer;
   m->offset = buffer->offset + reg->origin;
   clRetainMemObject(buffer);
   clRetainContext(buffer->ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return m;
}

CL_API_ENTRY cl_int CL_API_CALL clRetainMemObject(cl_mem m)
{
   if (!m) return CL_INVALID_MEM_OBJECT;
   m->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseMemObject(cl_mem m)
{
   if (!m) return CL_INVALID_MEM_OBJECT;
   if (m->refcount.fetch_sub(1) == 1) {
      if (m->d3d11_res) {
         m->d3d11_res->Release();
         m->d3d11_res = nullptr;
      }
      if (m->parent) {
         clReleaseMemObject(m->parent);
      } else {
         if (m->pvr_buf && m->ctx && g_Bridge.BufferDestroy)
            g_Bridge.BufferDestroy(m->ctx->pvr_ctx, m->pvr_buf);
         if (m->pvr_img && m->ctx && g_Bridge.ImageDestroy)
            g_Bridge.ImageDestroy(m->ctx->pvr_ctx, m->pvr_img);
      }
      clReleaseContext(m->ctx);
      delete m;
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetMemObjectInfo(cl_mem m, cl_mem_info param_name,
                   size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!m) return CL_INVALID_MEM_OBJECT;
   switch (param_name) {
   case CL_MEM_TYPE:            return WriteVal<cl_mem_object_type>(m->mem_type, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_FLAGS:           return WriteVal<cl_mem_flags>(m->flags, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_SIZE:            return WriteVal<size_t>(m->size, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_HOST_PTR:        return WriteVal<void *>(m->host_ptr, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_MAP_COUNT:       return WriteVal<cl_uint>(0, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_REFERENCE_COUNT: return WriteVal<cl_uint>(m->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_MEM_CONTEXT:         return WriteVal<cl_context>(m->ctx, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_ASSOCIATED_MEMOBJECT: return WriteVal<cl_mem>(m->parent, param_value_size, param_value, param_value_size_ret);
   case CL_MEM_OFFSET:          return WriteVal<size_t>(m->offset, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueReadBuffer(cl_command_queue q, cl_mem buffer, cl_bool, size_t offset, size_t size,
                    void *ptr, cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !buffer || !ptr) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.BufferRead(q->ctx->pvr_ctx, buffer->pvr_buf, buffer->offset + offset, size, ptr) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_READ_BUFFER, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueWriteBuffer(cl_command_queue q, cl_mem buffer, cl_bool, size_t offset, size_t size,
                     const void *ptr, cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !buffer || !ptr) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.BufferWrite(q->ctx->pvr_ctx, buffer->pvr_buf, buffer->offset + offset, size, ptr) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_WRITE_BUFFER, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueCopyBuffer(cl_command_queue q, cl_mem src, cl_mem dst, size_t src_off, size_t dst_off,
                    size_t size, cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !src || !dst) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.BufferCopy(q->ctx->pvr_ctx, src->pvr_buf, src->offset + src_off,
                           dst->pvr_buf, dst->offset + dst_off, size) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_COPY_BUFFER, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueFillBuffer(cl_command_queue q, cl_mem buffer, const void *pattern, size_t pattern_size,
                    size_t offset, size_t size, cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !buffer || !pattern || !pattern_size) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.BufferFill(q->ctx->pvr_ctx, buffer->pvr_buf, buffer->offset + offset, size,
                           pattern, (uint32_t)pattern_size) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_FILL_BUFFER, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY void * CL_API_CALL
clEnqueueMapBuffer(cl_command_queue q, cl_mem buffer, cl_bool, cl_map_flags map_flags,
                   size_t offset, size_t size, cl_uint, const cl_event *,
                   cl_event *event, cl_int *errcode_ret)
{
   if (!q || !buffer || offset + size > buffer->size) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   uint64_t t0 = NowNs();
   void *ptr = malloc(size);
   if (!ptr) { if (errcode_ret) *errcode_ret = CL_OUT_OF_HOST_MEMORY; return nullptr; }
   if (map_flags & CL_MAP_READ) {
      g_Bridge.BufferRead(q->ctx->pvr_ctx, buffer->pvr_buf, buffer->offset + offset, size, ptr);
   }
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_MAP_BUFFER, t0, t1);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return ptr;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueUnmapMemObject(cl_command_queue q, cl_mem buffer, void *mapped_ptr,
                        cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !buffer || !mapped_ptr) return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   g_Bridge.BufferWrite(q->ctx->pvr_ctx, buffer->pvr_buf, buffer->offset, buffer->size, mapped_ptr);
   free(mapped_ptr);
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_UNMAP_MEM_OBJECT, t0, t1);
   return CL_SUCCESS;
}

/* ============================================================================
 * OpenCL 2D/3D Images & Samplers
 * ============================================================================ */

static bool TranslateClImageFmt(const cl_image_format *fmt, uint32_t *outBridgeFmt, size_t *outBpp)
{
   if (!fmt) return false;
   if (fmt->image_channel_order == CL_RGBA && fmt->image_channel_data_type == CL_UNORM_INT8) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_RGBA8_UNORM; *outBpp = 4; return true;
   }
   if (fmt->image_channel_order == CL_BGRA && fmt->image_channel_data_type == CL_UNORM_INT8) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_BGRA8_UNORM; *outBpp = 4; return true;
   }
   if (fmt->image_channel_order == CL_RGBA && fmt->image_channel_data_type == CL_FLOAT) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_RGBA32_FLOAT; *outBpp = 16; return true;
   }
   if ((fmt->image_channel_order == CL_R || fmt->image_channel_order == CL_INTENSITY || fmt->image_channel_order == CL_LUMINANCE) &&
       fmt->image_channel_data_type == CL_FLOAT) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_R32_FLOAT; *outBpp = 4; return true;
   }
   if (fmt->image_channel_order == CL_RGBA && fmt->image_channel_data_type == CL_UNSIGNED_INT8) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_RGBA8_UINT; *outBpp = 4; return true;
   }
   if (fmt->image_channel_order == CL_RGBA && fmt->image_channel_data_type == CL_UNSIGNED_INT32) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_RGBA32_UINT; *outBpp = 16; return true;
   }
   if (fmt->image_channel_order == CL_R && fmt->image_channel_data_type == CL_UNORM_INT8) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_R8_UNORM; *outBpp = 1; return true;
   }
   if (fmt->image_channel_order == CL_RGBA && fmt->image_channel_data_type == CL_HALF_FLOAT) {
      *outBridgeFmt = SUNXI_CL_IMG_FMT_RGBA16_FLOAT; *outBpp = 8; return true;
   }
   return false;
}

static const cl_image_format g_SupportedImageFormats[] = {
   { CL_RGBA, CL_UNORM_INT8 },
   { CL_BGRA, CL_UNORM_INT8 },
   { CL_RGBA, CL_FLOAT },
   { CL_R,    CL_FLOAT },
   { CL_RGBA, CL_UNSIGNED_INT8 },
   { CL_RGBA, CL_UNSIGNED_INT32 },
   { CL_R,    CL_UNORM_INT8 },
   { CL_RGBA, CL_HALF_FLOAT },
};

CL_API_ENTRY cl_int CL_API_CALL
clGetSupportedImageFormats(cl_context ctx, cl_mem_flags, cl_mem_object_type img_type,
                           cl_uint num_entries, cl_image_format *image_formats, cl_uint *num_image_formats)
{
   if (!ctx) return CL_INVALID_CONTEXT;
   if (img_type != CL_MEM_OBJECT_IMAGE2D && img_type != CL_MEM_OBJECT_IMAGE3D) {
      if (num_image_formats) *num_image_formats = 0;
      return CL_SUCCESS;
   }
   const cl_uint cnt = (cl_uint)(sizeof(g_SupportedImageFormats) / sizeof(g_SupportedImageFormats[0]));
   if (num_image_formats) *num_image_formats = cnt;
   if (image_formats && num_entries > 0) {
      cl_uint n = (num_entries < cnt) ? num_entries : cnt;
      memcpy(image_formats, g_SupportedImageFormats, n * sizeof(cl_image_format));
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateImage(cl_context ctx, cl_mem_flags flags, const cl_image_format *image_format,
              const cl_image_desc *image_desc, void *host_ptr, cl_int *errcode_ret)
{
   if (!ctx) { if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT; return nullptr; }
   if (!image_format || !image_desc || !g_Bridge.ImageCreate) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE; return nullptr;
   }
   const bool is3d = (image_desc->image_type == CL_MEM_OBJECT_IMAGE3D);
   if (!is3d && image_desc->image_type != CL_MEM_OBJECT_IMAGE2D) {
      if (errcode_ret) *errcode_ret = CL_IMAGE_FORMAT_NOT_SUPPORTED; return nullptr;
   }
   uint32_t bfmt = 0;
   size_t bpp = 0;
   if (!TranslateClImageFmt(image_format, &bfmt, &bpp)) {
      if (errcode_ret) *errcode_ret = CL_IMAGE_FORMAT_NOT_SUPPORTED; return nullptr;
   }
   size_t w = image_desc->image_width;
   size_t h = image_desc->image_height;
   size_t d = is3d ? (image_desc->image_depth ? image_desc->image_depth : 1) : 1;
   if (!w || !h || !d) {
      if (errcode_ret) *errcode_ret = CL_INVALID_IMAGE_DESCRIPTOR; return nullptr;
   }
   const void *initData = ((flags & (CL_MEM_COPY_HOST_PTR | CL_MEM_USE_HOST_PTR)) && host_ptr) ? host_ptr : nullptr;
   uint32_t rp = image_desc->image_row_pitch ? (uint32_t)image_desc->image_row_pitch : (uint32_t)(w * bpp);
   uint32_t sp = image_desc->image_slice_pitch ? (uint32_t)image_desc->image_slice_pitch : (uint32_t)(rp * h);
   void *pvr_img = nullptr;
   if (g_Bridge.ImageCreate(ctx->pvr_ctx, is3d ? 1u : 0u, (uint32_t)w, (uint32_t)h, (uint32_t)d,
                            bfmt, initData, rp, sp, &pvr_img) != 0) {
      if (errcode_ret) *errcode_ret = CL_MEM_OBJECT_ALLOCATION_FAILURE; return nullptr;
   }
   auto *m = new _cl_mem();
   m->dispatch = &g_Dispatch;
   m->ctx = ctx;
   m->pvr_img = pvr_img;
   m->mem_type = is3d ? CL_MEM_OBJECT_IMAGE3D : CL_MEM_OBJECT_IMAGE2D;
   m->flags = flags;
   m->img_format = *image_format;
   m->bridge_fmt = bfmt;
   m->img_width = w;
   m->img_height = h;
   m->img_depth = d;
   m->img_elem_size = bpp;
   m->img_row_pitch = w * bpp;
   m->img_slice_pitch = w * h * bpp;
   m->size = m->img_slice_pitch * d;
   m->host_ptr = (flags & CL_MEM_USE_HOST_PTR) ? host_ptr : nullptr;
   clRetainContext(ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return m;
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateImage2D(cl_context ctx, cl_mem_flags flags, const cl_image_format *fmt,
                size_t width, size_t height, size_t row_pitch, void *host_ptr, cl_int *err)
{
   cl_image_desc d = {};
   d.image_type = CL_MEM_OBJECT_IMAGE2D;
   d.image_width = width;
   d.image_height = height;
   d.image_depth = 1;
   d.image_row_pitch = row_pitch;
   return clCreateImage(ctx, flags, fmt, &d, host_ptr, err);
}

CL_API_ENTRY cl_mem CL_API_CALL
clCreateImage3D(cl_context ctx, cl_mem_flags flags, const cl_image_format *fmt,
                size_t width, size_t height, size_t depth,
                size_t row_pitch, size_t slice_pitch, void *host_ptr, cl_int *err)
{
   cl_image_desc d = {};
   d.image_type = CL_MEM_OBJECT_IMAGE3D;
   d.image_width = width;
   d.image_height = height;
   d.image_depth = depth;
   d.image_row_pitch = row_pitch;
   d.image_slice_pitch = slice_pitch;
   return clCreateImage(ctx, flags, fmt, &d, host_ptr, err);
}

CL_API_ENTRY cl_int CL_API_CALL
clGetImageInfo(cl_mem m, cl_image_info param_name,
               size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!m || !m->pvr_img) return CL_INVALID_MEM_OBJECT;
   switch (param_name) {
   case CL_IMAGE_FORMAT:       return WriteVal<cl_image_format>(m->img_format, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_ELEMENT_SIZE: return WriteVal<size_t>(m->img_elem_size, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_ROW_PITCH:    return WriteVal<size_t>(m->img_row_pitch, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_SLICE_PITCH:  return WriteVal<size_t>(m->img_slice_pitch, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_WIDTH:        return WriteVal<size_t>(m->img_width, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_HEIGHT:       return WriteVal<size_t>(m->img_height, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_DEPTH:        return WriteVal<size_t>(m->img_depth, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_ARRAY_SIZE:   return WriteVal<size_t>(0, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_NUM_MIP_LEVELS: return WriteVal<cl_uint>(0, param_value_size, param_value, param_value_size_ret);
   case CL_IMAGE_NUM_SAMPLES:  return WriteVal<cl_uint>(0, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueReadImage(cl_command_queue q, cl_mem image, cl_bool,
                   const size_t *origin, const size_t *region,
                   size_t row_pitch, size_t slice_pitch, void *ptr,
                   cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !image || !image->pvr_img || !origin || !region || !ptr || !g_Bridge.ImageRead)
      return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.ImageRead(q->ctx->pvr_ctx, image->pvr_img,
                          (uint32_t)origin[0], (uint32_t)origin[1], (uint32_t)origin[2],
                          (uint32_t)region[0], (uint32_t)region[1], (uint32_t)region[2],
                          ptr, (uint32_t)row_pitch, (uint32_t)slice_pitch) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_READ_IMAGE, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueWriteImage(cl_command_queue q, cl_mem image, cl_bool,
                    const size_t *origin, const size_t *region,
                    size_t row_pitch, size_t slice_pitch, const void *ptr,
                    cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !image || !image->pvr_img || !origin || !region || !ptr || !g_Bridge.ImageWrite)
      return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.ImageWrite(q->ctx->pvr_ctx, image->pvr_img,
                           (uint32_t)origin[0], (uint32_t)origin[1], (uint32_t)origin[2],
                           (uint32_t)region[0], (uint32_t)region[1], (uint32_t)region[2],
                           ptr, (uint32_t)row_pitch, (uint32_t)slice_pitch) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_WRITE_IMAGE, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueCopyImage(cl_command_queue q, cl_mem src_image, cl_mem dst_image,
                   const size_t *src_origin, const size_t *dst_origin, const size_t *region,
                   cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !src_image || !src_image->pvr_img || !dst_image || !dst_image->pvr_img ||
       !src_origin || !dst_origin || !region || !g_Bridge.ImageCopy)
      return CL_INVALID_VALUE;
   uint64_t t0 = NowNs();
   if (g_Bridge.ImageCopy(q->ctx->pvr_ctx, src_image->pvr_img,
                          (uint32_t)src_origin[0], (uint32_t)src_origin[1], (uint32_t)src_origin[2],
                          dst_image->pvr_img,
                          (uint32_t)dst_origin[0], (uint32_t)dst_origin[1], (uint32_t)dst_origin[2],
                          (uint32_t)region[0], (uint32_t)region[1], (uint32_t)region[2]) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_COPY_IMAGE, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueFillImage(cl_command_queue q, cl_mem image, const void *fill_color,
                   const size_t *origin, const size_t *region,
                   cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !image || !image->pvr_img || !fill_color || !origin || !region || !g_Bridge.ImageFill)
      return CL_INVALID_VALUE;
   uint8_t px[16] = {};
   const float *fc = (const float *)fill_color;
   const uint32_t *uc = (const uint32_t *)fill_color;
   auto toU8 = [](float f) -> uint8_t {
      if (f <= 0.0f) return 0;
      if (f >= 1.0f) return 255;
      return (uint8_t)(f * 255.0f + 0.5f);
   };
   switch (image->bridge_fmt) {
   case SUNXI_CL_IMG_FMT_RGBA8_UNORM:
      px[0] = toU8(fc[0]); px[1] = toU8(fc[1]); px[2] = toU8(fc[2]); px[3] = toU8(fc[3]);
      break;
   case SUNXI_CL_IMG_FMT_BGRA8_UNORM:
      px[0] = toU8(fc[2]); px[1] = toU8(fc[1]); px[2] = toU8(fc[0]); px[3] = toU8(fc[3]);
      break;
   case SUNXI_CL_IMG_FMT_RGBA32_FLOAT:
      memcpy(px, fc, 16);
      break;
   case SUNXI_CL_IMG_FMT_R32_FLOAT:
      memcpy(px, fc, 4);
      break;
   case SUNXI_CL_IMG_FMT_RGBA8_UINT:
      px[0] = (uint8_t)uc[0]; px[1] = (uint8_t)uc[1]; px[2] = (uint8_t)uc[2]; px[3] = (uint8_t)uc[3];
      break;
   case SUNXI_CL_IMG_FMT_RGBA32_UINT:
      memcpy(px, uc, 16);
      break;
   case SUNXI_CL_IMG_FMT_R8_UNORM:
      px[0] = toU8(fc[0]);
      break;
   default:
      memcpy(px, fill_color, image->img_elem_size <= 16 ? image->img_elem_size : 16);
      break;
   }
   uint64_t t0 = NowNs();
   if (g_Bridge.ImageFill(q->ctx->pvr_ctx, image->pvr_img,
                          (uint32_t)origin[0], (uint32_t)origin[1], (uint32_t)origin[2],
                          (uint32_t)region[0], (uint32_t)region[1], (uint32_t)region[2],
                          px, (uint32_t)image->img_elem_size) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_FILL_IMAGE, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueCopyImageToBuffer(cl_command_queue q, cl_mem src_image, cl_mem dst_buffer,
                           const size_t *src_origin, const size_t *region, size_t dst_offset,
                           cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !src_image || !src_image->pvr_img || !dst_buffer || !dst_buffer->pvr_buf || !src_origin || !region)
      return CL_INVALID_VALUE;
   const size_t bytes = region[0] * region[1] * region[2] * src_image->img_elem_size;
   std::vector<uint8_t> tmp(bytes);
   uint64_t t0 = NowNs();
   if (g_Bridge.ImageRead(q->ctx->pvr_ctx, src_image->pvr_img,
                          (uint32_t)src_origin[0], (uint32_t)src_origin[1], (uint32_t)src_origin[2],
                          (uint32_t)region[0], (uint32_t)region[1], (uint32_t)region[2],
                          tmp.data(), 0, 0) != 0)
      return CL_OUT_OF_RESOURCES;
   if (g_Bridge.BufferWrite(q->ctx->pvr_ctx, dst_buffer->pvr_buf, dst_buffer->offset + dst_offset, bytes, tmp.data()) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_COPY_IMAGE_TO_BUFFER, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueCopyBufferToImage(cl_command_queue q, cl_mem src_buffer, cl_mem dst_image,
                           size_t src_offset, const size_t *dst_origin, const size_t *region,
                           cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !src_buffer || !src_buffer->pvr_buf || !dst_image || !dst_image->pvr_img || !dst_origin || !region)
      return CL_INVALID_VALUE;
   const size_t bytes = region[0] * region[1] * region[2] * dst_image->img_elem_size;
   std::vector<uint8_t> tmp(bytes);
   uint64_t t0 = NowNs();
   if (g_Bridge.BufferRead(q->ctx->pvr_ctx, src_buffer->pvr_buf, src_buffer->offset + src_offset, bytes, tmp.data()) != 0)
      return CL_OUT_OF_RESOURCES;
   if (g_Bridge.ImageWrite(q->ctx->pvr_ctx, dst_image->pvr_img,
                           (uint32_t)dst_origin[0], (uint32_t)dst_origin[1], (uint32_t)dst_origin[2],
                           (uint32_t)region[0], (uint32_t)region[1], (uint32_t)region[2],
                           tmp.data(), 0, 0) != 0)
      return CL_OUT_OF_RESOURCES;
   uint64_t t1 = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_COPY_BUFFER_TO_IMAGE, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_sampler CL_API_CALL
clCreateSampler(cl_context ctx, cl_bool normalized_coords,
                cl_addressing_mode addressing_mode, cl_filter_mode filter_mode, cl_int *errcode_ret)
{
   if (!ctx) { if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT; return nullptr; }
   auto *s = new _cl_sampler();
   s->dispatch = &g_Dispatch;
   s->ctx = ctx;
   s->normalized_coords = normalized_coords;
   s->addressing_mode = addressing_mode;
   s->filter_mode = filter_mode;
   clRetainContext(ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return s;
}

CL_API_ENTRY cl_sampler CL_API_CALL
clCreateSamplerWithProperties(cl_context ctx, const cl_sampler_properties *props, cl_int *errcode_ret)
{
   cl_bool norm = CL_TRUE;
   cl_addressing_mode addr = CL_ADDRESS_CLAMP;
   cl_filter_mode filt = CL_FILTER_NEAREST;
   if (props) {
      for (size_t i = 0; props[i] != 0; i += 2) {
         if (props[i] == CL_SAMPLER_NORMALIZED_COORDS) norm = (cl_bool)props[i + 1];
         else if (props[i] == CL_SAMPLER_ADDRESSING_MODE) addr = (cl_addressing_mode)props[i + 1];
         else if (props[i] == CL_SAMPLER_FILTER_MODE) filt = (cl_filter_mode)props[i + 1];
      }
   }
   return clCreateSampler(ctx, norm, addr, filt, errcode_ret);
}

CL_API_ENTRY cl_int CL_API_CALL clRetainSampler(cl_sampler s)
{
   if (!s) return CL_INVALID_SAMPLER;
   s->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseSampler(cl_sampler s)
{
   if (!s) return CL_INVALID_SAMPLER;
   if (s->refcount.fetch_sub(1) == 1) {
      clReleaseContext(s->ctx);
      delete s;
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetSamplerInfo(cl_sampler s, cl_sampler_info param_name,
                 size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!s) return CL_INVALID_SAMPLER;
   switch (param_name) {
   case CL_SAMPLER_REFERENCE_COUNT:   return WriteVal<cl_uint>(s->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_SAMPLER_CONTEXT:           return WriteVal<cl_context>(s->ctx, param_value_size, param_value, param_value_size_ret);
   case CL_SAMPLER_NORMALIZED_COORDS: return WriteVal<cl_bool>(s->normalized_coords, param_value_size, param_value, param_value_size_ret);
   case CL_SAMPLER_ADDRESSING_MODE:   return WriteVal<cl_addressing_mode>(s->addressing_mode, param_value_size, param_value, param_value_size_ret);
   case CL_SAMPLER_FILTER_MODE:       return WriteVal<cl_filter_mode>(s->filter_mode, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

} /* extern "C" */
