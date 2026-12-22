/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * opencl_program.cpp - OpenCL 3.0 / 1.2 program compilation, kernel creation,
 * argument binding, and PowerVR CDM NDRange dispatch.
 */
#include "opencl_internal.h"

extern "C" {

/* ============================================================================
 * Programs, Kernels & NDRange Dispatch
 * ============================================================================ */

CL_API_ENTRY cl_program CL_API_CALL
clCreateProgramWithSource(cl_context ctx, cl_uint count, const char **strings,
                          const size_t *lengths, cl_int *errcode_ret)
{
   if (!ctx || !count || !strings) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   auto *p = new _cl_program();
   p->dispatch = &g_Dispatch;
   p->ctx = ctx;
   p->is_spirv = false;
   for (cl_uint i = 0; i < count; ++i) {
      if (!strings[i]) continue;
      if (lengths && lengths[i] > 0) p->source.append(strings[i], lengths[i]);
      else p->source.append(strings[i]);
   }
   clRetainContext(ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return p;
}

CL_API_ENTRY cl_program CL_API_CALL
clCreateProgramWithIL(cl_context ctx, const void *il, size_t length, cl_int *errcode_ret)
{
   if (!ctx || !il || length < 20 || (length % 4) != 0) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   const uint32_t *words = (const uint32_t *)il;
   if (words[0] != 0x07230203u) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   auto *p = new _cl_program();
   p->dispatch = &g_Dispatch;
   p->ctx = ctx;
   p->is_spirv = true;
   p->spirv.assign(words, words + (length / 4));
   clRetainContext(ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return p;
}

CL_API_ENTRY cl_program CL_API_CALL
clCreateProgramWithBinary(cl_context ctx, cl_uint num_devices, const cl_device_id *device_list,
                          const size_t *lengths, const unsigned char **binaries,
                          cl_int *binary_status, cl_int *errcode_ret)
{
   if (!ctx || !num_devices || !device_list || !lengths || !binaries || !binaries[0]) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   cl_program p = clCreateProgramWithIL(ctx, binaries[0], lengths[0], errcode_ret);
   if (binary_status) binary_status[0] = p ? CL_SUCCESS : CL_INVALID_BINARY;
   return p;
}

CL_API_ENTRY cl_int CL_API_CALL clRetainProgram(cl_program p)
{
   if (!p) return CL_INVALID_PROGRAM;
   p->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseProgram(cl_program p)
{
   if (!p) return CL_INVALID_PROGRAM;
   if (p->refcount.fetch_sub(1) == 1) {
      clReleaseContext(p->ctx);
      delete p;
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clBuildProgram(cl_program p, cl_uint, const cl_device_id *, const char *options,
               void (CL_CALLBACK *pfn_notify)(cl_program, void *), void *user_data)
{
   if (!p) return CL_INVALID_PROGRAM;
   p->build_options = options ? options : "";
   p->build_log.clear();
   p->kernel_names.clear();

   char names[SUNXI_CL_MAX_KERNELS][64] = {};
   uint32_t count = 0;
   if (p->is_spirv) {
      g_Bridge.ListSpirvKernels(p->spirv.data(), (uint32_t)p->spirv.size(), names, &count);
   } else {
      g_Bridge.ListSourceKernels(p->source.c_str(), (uint32_t)p->source.size(), names, &count);
   }
   if (count == 0) {
      p->build_log = "error: no OpenCL kernel entry points found";
      p->build_status = CL_BUILD_ERROR;
      if (pfn_notify) pfn_notify(p, user_data);
      return CL_BUILD_PROGRAM_FAILURE;
   }

   /* Validate every kernel compiles cleanly to PowerVR Rogue USC now */
   for (uint32_t i = 0; i < count; ++i) {
      void *testK = nullptr;
      SunxiPvrClKernelInfo info = {};
      char err[256] = {};
      int rc = p->is_spirv
                  ? g_Bridge.CompileSpirv(p->ctx->pvr_ctx, p->spirv.data(), (uint32_t)p->spirv.size(),
                                          names[i], 64, 1, 1, &testK, &info, err, sizeof err)
                  : g_Bridge.CompileOpenClC(p->ctx->pvr_ctx, p->source.c_str(), (uint32_t)p->source.size(),
                                            names[i], 64, 1, 1, &testK, &info, err, sizeof err);
      if (rc != 0 || !testK) {
         p->build_log = std::string("kernel '") + names[i] + "': " + err;
         p->build_status = CL_BUILD_ERROR;
         if (pfn_notify) pfn_notify(p, user_data);
         return CL_BUILD_PROGRAM_FAILURE;
      }
      g_Bridge.DestroyKernel(p->ctx->pvr_ctx, testK);
      p->kernel_names.emplace_back(names[i]);
   }

   p->build_status = CL_BUILD_SUCCESS;
   if (pfn_notify) pfn_notify(p, user_data);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clCompileProgram(cl_program p, cl_uint n, const cl_device_id *d, const char *opt,
                 cl_uint, const cl_program *, const char **,
                 void (CL_CALLBACK *cb)(cl_program, void *), void *ud)
{
   return clBuildProgram(p, n, d, opt, cb, ud);
}

CL_API_ENTRY cl_program CL_API_CALL
clLinkProgram(cl_context, cl_uint, const cl_device_id *, const char *,
              cl_uint num_input, const cl_program *inputs,
              void (CL_CALLBACK *)(cl_program, void *), void *, cl_int *errcode_ret)
{
   if (!num_input || !inputs || !inputs[0]) {
      if (errcode_ret) *errcode_ret = CL_INVALID_VALUE;
      return nullptr;
   }
   clRetainProgram(inputs[0]);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return inputs[0];
}

CL_API_ENTRY cl_int CL_API_CALL
clGetProgramInfo(cl_program p, cl_program_info param_name,
                 size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!p) return CL_INVALID_PROGRAM;
   switch (param_name) {
   case CL_PROGRAM_REFERENCE_COUNT: return WriteVal<cl_uint>(p->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_CONTEXT:         return WriteVal<cl_context>(p->ctx, param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_NUM_DEVICES:     return WriteVal<cl_uint>(1, param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_DEVICES:         return WriteVal<cl_device_id>(&g_Device, param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_SOURCE:          return WriteStr(p->source.c_str(), param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_NUM_KERNELS:     return WriteVal<size_t>(p->kernel_names.size(), param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_KERNEL_NAMES: {
      std::string joined;
      for (size_t i = 0; i < p->kernel_names.size(); ++i) {
         if (i) joined.push_back(';');
         joined += p->kernel_names[i];
      }
      return WriteStr(joined.c_str(), param_value_size, param_value, param_value_size_ret);
   }
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clGetProgramBuildInfo(cl_program p, cl_device_id, cl_program_build_info param_name,
                      size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!p) return CL_INVALID_PROGRAM;
   switch (param_name) {
   case CL_PROGRAM_BUILD_STATUS:  return WriteVal<cl_build_status>(p->build_status, param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_BUILD_OPTIONS: return WriteStr(p->build_options.c_str(), param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_BUILD_LOG:     return WriteStr(p->build_log.c_str(), param_value_size, param_value, param_value_size_ret);
   case CL_PROGRAM_BINARY_TYPE:   return WriteVal<cl_program_binary_type>(p->build_status == CL_BUILD_SUCCESS ? CL_PROGRAM_BINARY_TYPE_EXECUTABLE : CL_PROGRAM_BINARY_TYPE_NONE, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_kernel CL_API_CALL
clCreateKernel(cl_program p, const char *kernel_name, cl_int *errcode_ret)
{
   if (!p || !kernel_name) { if (errcode_ret) *errcode_ret = CL_INVALID_VALUE; return nullptr; }
   if (p->build_status != CL_BUILD_SUCCESS) {
      if (errcode_ret) *errcode_ret = CL_INVALID_PROGRAM_EXECUTABLE;
      return nullptr;
   }
   void *pvr_k = nullptr;
   SunxiPvrClKernelInfo info = {};
   char err[256] = {};
   int rc = p->is_spirv
               ? g_Bridge.CompileSpirv(p->ctx->pvr_ctx, p->spirv.data(), (uint32_t)p->spirv.size(),
                                       kernel_name, 64, 1, 1, &pvr_k, &info, err, sizeof err)
               : g_Bridge.CompileOpenClC(p->ctx->pvr_ctx, p->source.c_str(), (uint32_t)p->source.size(),
                                         kernel_name, 64, 1, 1, &pvr_k, &info, err, sizeof err);
   if (rc != 0 || !pvr_k) {
      if (errcode_ret) *errcode_ret = CL_INVALID_KERNEL_NAME;
      return nullptr;
   }
   auto *k = new _cl_kernel();
   k->dispatch = &g_Dispatch;
   k->prog = p;
   k->name = kernel_name;
   k->pvr_kernel = pvr_k;
   k->info = info;
   k->scalar_bytes = (info.ubo_bytes > 32u) ? (info.ubo_bytes - 32u) : info.ubo_bytes;
   clRetainProgram(p);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return k;
}

CL_API_ENTRY cl_int CL_API_CALL
clCreateKernelsInProgram(cl_program p, cl_uint num_kernels, cl_kernel *kernels, cl_uint *num_kernels_ret)
{
   if (!p) return CL_INVALID_PROGRAM;
   if (num_kernels_ret) *num_kernels_ret = (cl_uint)p->kernel_names.size();
   if (kernels) {
      if (num_kernels < p->kernel_names.size()) return CL_INVALID_VALUE;
      for (size_t i = 0; i < p->kernel_names.size(); ++i) {
         cl_int err = CL_SUCCESS;
         kernels[i] = clCreateKernel(p, p->kernel_names[i].c_str(), &err);
         if (!kernels[i]) return err;
      }
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clRetainKernel(cl_kernel k)
{
   if (!k) return CL_INVALID_KERNEL;
   k->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseKernel(cl_kernel k)
{
   if (!k) return CL_INVALID_KERNEL;
   if (k->refcount.fetch_sub(1) == 1) {
      if (k->pvr_kernel && k->prog && k->prog->ctx && g_Bridge.DestroyKernel) {
         g_Bridge.DestroyKernel(k->prog->ctx->pvr_ctx, k->pvr_kernel);
      }
      clReleaseProgram(k->prog);
      delete k;
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clSetKernelArg(cl_kernel k, cl_uint arg_index, size_t arg_size, const void *arg_value)
{
   if (!k) return CL_INVALID_KERNEL;
   if (arg_index >= k->info.num_args) return CL_INVALID_ARG_INDEX;
   const auto &ai = k->info.args[arg_index];
   if (ai.kind == SUNXI_CL_ARG_BUFFER) {
      if (arg_size != sizeof(cl_mem)) return CL_INVALID_ARG_SIZE;
      cl_mem m = arg_value ? *(const cl_mem *)arg_value : nullptr;
      if (ai.ssbo_index < SUNXI_CL_MAX_BUFFERS) {
         k->bound_bufs[ai.ssbo_index] = m ? m->pvr_buf : nullptr;
      }
      return CL_SUCCESS;
   }
   if (ai.kind == SUNXI_CL_ARG_SCALAR) {
      if (!arg_value || arg_size == 0 || arg_size > 64) return CL_INVALID_ARG_SIZE;
      uint32_t off = (ai.ubo_offset >= 32u) ? (ai.ubo_offset - 32u) : ai.ubo_offset;
      if (off + arg_size <= sizeof(k->scalar_data)) {
         memcpy(k->scalar_data + off, arg_value, arg_size);
         if (off + (uint32_t)arg_size > k->scalar_bytes)
            k->scalar_bytes = off + (uint32_t)arg_size;
      }
      return CL_SUCCESS;
   }
   if (ai.kind == SUNXI_CL_ARG_IMAGE2D || ai.kind == SUNXI_CL_ARG_IMAGE3D) {
      if (arg_size != sizeof(cl_mem)) return CL_INVALID_ARG_SIZE;
      cl_mem m = arg_value ? *(const cl_mem *)arg_value : nullptr;
      if (ai.ssbo_index < SUNXI_CL_MAX_IMAGES) {
         k->bound_imgs[ai.ssbo_index] = m ? m->pvr_img : nullptr;
      }
      return CL_SUCCESS;
   }
   if (ai.kind == SUNXI_CL_ARG_SAMPLER) {
      if (arg_size != sizeof(cl_sampler)) return CL_INVALID_ARG_SIZE;
      return CL_SUCCESS;
   }
   if (ai.kind == SUNXI_CL_ARG_LOCAL) {
      /* Local memory already backed by NIR shared memory */
      return CL_SUCCESS;
   }
   return CL_INVALID_ARG_VALUE;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetKernelInfo(cl_kernel k, cl_kernel_info param_name,
                size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!k) return CL_INVALID_KERNEL;
   switch (param_name) {
   case CL_KERNEL_FUNCTION_NAME:   return WriteStr(k->name.c_str(), param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_NUM_ARGS:        return WriteVal<cl_uint>(k->info.num_args, param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_REFERENCE_COUNT: return WriteVal<cl_uint>(k->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_CONTEXT:         return WriteVal<cl_context>(k->prog->ctx, param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_PROGRAM:         return WriteVal<cl_program>(k->prog, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clGetKernelWorkGroupInfo(cl_kernel k, cl_device_id, cl_kernel_work_group_info param_name,
                         size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!k) return CL_INVALID_KERNEL;
   EnsureDeviceInfo();
   size_t cwg[3] = { k->info.local_size[0], k->info.local_size[1], k->info.local_size[2] };
   switch (param_name) {
   case CL_KERNEL_WORK_GROUP_SIZE: return WriteVal<size_t>(g_Device.info.max_work_group_size, param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_COMPILE_WORK_GROUP_SIZE: return WriteInfo(cwg, sizeof(cwg), param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_LOCAL_MEM_SIZE:  return WriteVal<cl_ulong>(k->info.shared_bytes, param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_PREFERRED_WORK_GROUP_SIZE_MULTIPLE: return WriteVal<size_t>(32, param_value_size, param_value, param_value_size_ret);
   case CL_KERNEL_PRIVATE_MEM_SIZE: return WriteVal<cl_ulong>(0, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueNDRangeKernel(cl_command_queue q, cl_kernel k, cl_uint work_dim,
                       const size_t *global_work_offset, const size_t *global_work_size,
                       const size_t *local_work_size, cl_uint, const cl_event *, cl_event *event)
{
   if (!q || !k || !global_work_size || work_dim < 1 || work_dim > 3) return CL_INVALID_VALUE;
   uint32_t gs[3] = {1, 1, 1};
   uint32_t ls[3] = {0, 0, 0};
   uint32_t go[3] = {0, 0, 0};
   for (cl_uint d = 0; d < work_dim; ++d) {
      gs[d] = (uint32_t)global_work_size[d];
      if (local_work_size) ls[d] = (uint32_t)local_work_size[d];
      if (global_work_offset) go[d] = (uint32_t)global_work_offset[d];
   }

   /* Recompile if caller explicitly requests a different workgroup size on OpenCL C kernel */
   if (!k->prog->is_spirv && local_work_size &&
       (ls[0] != k->info.local_size[0] ||
        (work_dim >= 2 && ls[1] != k->info.local_size[1]) ||
        (work_dim >= 3 && ls[2] != k->info.local_size[2]))) {
      uint32_t lx = ls[0] ? ls[0] : 1u;
      uint32_t ly = (work_dim >= 2 && ls[1]) ? ls[1] : 1u;
      uint32_t lz = (work_dim >= 3 && ls[2]) ? ls[2] : 1u;
      void *newK = nullptr;
      SunxiPvrClKernelInfo newInfo = {};
      char err[128] = {};
      if (g_Bridge.CompileOpenClC(q->ctx->pvr_ctx, k->prog->source.c_str(), (uint32_t)k->prog->source.size(),
                                  k->name.c_str(), lx, ly, lz, &newK, &newInfo, err, sizeof err) == 0 && newK) {
         g_Bridge.DestroyKernel(q->ctx->pvr_ctx, k->pvr_kernel);
         k->pvr_kernel = newK;
         k->info = newInfo;
      }
   }

   uint64_t t0 = 0, t1 = 0;
   int rc = g_Bridge.DispatchEx
      ? g_Bridge.DispatchEx(q->ctx->pvr_ctx, k->pvr_kernel, work_dim, gs, ls, go,
                            k->bound_bufs, k->info.num_buffers,
                            k->bound_imgs, k->info.num_images,
                            k->scalar_bytes ? k->scalar_data : nullptr, k->scalar_bytes,
                            &t0, &t1)
      : g_Bridge.Dispatch(q->ctx->pvr_ctx, k->pvr_kernel, work_dim, gs, ls, go,
                          k->bound_bufs, k->info.num_buffers,
                          k->scalar_bytes ? k->scalar_data : nullptr, k->scalar_bytes,
                          &t0, &t1);
   if (rc != 0) return CL_OUT_OF_RESOURCES;
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_NDRANGE_KERNEL, t0, t1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueTask(cl_command_queue q, cl_kernel k, cl_uint n, const cl_event *w, cl_event *e)
{
   size_t one = 1;
   return clEnqueueNDRangeKernel(q, k, 1, nullptr, &one, &one, n, w, e);
}

} /* extern "C" */
