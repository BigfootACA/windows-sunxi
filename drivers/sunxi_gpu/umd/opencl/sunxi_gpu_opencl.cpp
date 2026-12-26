/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_gpu_opencl.cpp - Khronos OpenCL 3.0 / 1.2 ICD frontend for
 * Imagination PowerVR BXM-4-64 MC1 (Allwinner A733 / sunxi_gpu).
 *
 * Dynamically loads sunxi_gpu_umd.dll from the same DriverStore directory
 * and dispatches all OpenCL compute workloads to real PowerVR CDM hardware
 * through the SunxiPvrCl* bridge (OpenCL C -> NIR -> PCO -> Rogue USC, plus
 * SPIR-V IL -> NIR -> PCO -> Rogue USC).
 *
 * Core runtime: bridge loader, platform, device, context, command queues,
 * synchronization, events, extension lookup, and ICD dispatch table init.
 */
#include "opencl_internal.h"

/* ============================================================================
 * Dynamic loader for sunxi_gpu_umd.dll OpenCL bridge
 * ============================================================================ */

static HINSTANCE g_SelfHinst = nullptr;
static CRITICAL_SECTION g_InitLock;
static bool g_LockInit = false;

BridgeApi       g_Bridge;
cl_icd_dispatch g_Dispatch;
_cl_platform_id g_Platform = { &g_Dispatch };
_cl_device_id   g_Device   = { &g_Dispatch, {}, false };

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) {
      g_SelfHinst = hinst;
      DisableThreadLibraryCalls(hinst);
      InitializeCriticalSection(&g_InitLock);
      g_LockInit = true;
   } else if (reason == DLL_PROCESS_DETACH) {
      if (g_LockInit) {
         DeleteCriticalSection(&g_InitLock);
         g_LockInit = false;
      }
   }
   return TRUE;
}

bool EnsureBridge()
{
   if (g_Bridge.initialized) return g_Bridge.ok;
   if (g_LockInit) EnterCriticalSection(&g_InitLock);
   if (!g_Bridge.initialized) {
      wchar_t path[MAX_PATH] = {};
#if defined(_M_IX86) || defined(__i386__)
      static const wchar_t kUmdDllName[] = L"sunxi_gpu_umd_x86.dll";
#else
      static const wchar_t kUmdDllName[] = L"sunxi_gpu_umd.dll";
#endif
      if (g_SelfHinst && GetModuleFileNameW(g_SelfHinst, path, MAX_PATH)) {
         wchar_t *slash = wcsrchr(path, L'\\');
         if (slash) {
            wcscpy(slash + 1, kUmdDllName);
            g_Bridge.mod = LoadLibraryW(path);
         }
      }
      if (!g_Bridge.mod) {
         g_Bridge.mod = LoadLibraryW(kUmdDllName);
      }
      if (g_Bridge.mod) {
         #define LOAD_FN(n) g_Bridge.n = (PFN_SunxiPvrCl##n)GetProcAddress(g_Bridge.mod, "SunxiPvrCl" #n)
         LOAD_FN(CreateContext);
         LOAD_FN(DestroyContext);
         LOAD_FN(BufferCreate);
         LOAD_FN(BufferDestroy);
         LOAD_FN(BufferWrite);
         LOAD_FN(BufferRead);
         LOAD_FN(BufferCopy);
         LOAD_FN(BufferFill);
         LOAD_FN(ListSourceKernels);
         LOAD_FN(ListSpirvKernels);
         LOAD_FN(CompileOpenClC);
         LOAD_FN(CompileSpirv);
         LOAD_FN(DestroyKernel);
         LOAD_FN(Dispatch);
         LOAD_FN(DispatchEx);
         LOAD_FN(Finish);
         LOAD_FN(ImageCreate);
         LOAD_FN(ImageDestroy);
         LOAD_FN(ImageWrite);
         LOAD_FN(ImageRead);
         LOAD_FN(ImageCopy);
         LOAD_FN(ImageFill);
         #undef LOAD_FN
         g_Bridge.ok = g_Bridge.CreateContext && g_Bridge.DestroyContext &&
                       g_Bridge.BufferCreate && g_Bridge.BufferDestroy &&
                       g_Bridge.BufferWrite && g_Bridge.BufferRead &&
                       g_Bridge.BufferCopy && g_Bridge.BufferFill &&
                       g_Bridge.ListSourceKernels && g_Bridge.ListSpirvKernels &&
                       g_Bridge.CompileOpenClC && g_Bridge.CompileSpirv &&
                       g_Bridge.DestroyKernel && g_Bridge.Dispatch && g_Bridge.Finish;
      }
      g_Bridge.initialized = true;
   }
   if (g_LockInit) LeaveCriticalSection(&g_InitLock);
   return g_Bridge.ok;
}

/* CL_DRIVER_VERSION: the version of the installed driver package, which Windows
 * keeps in the display class key of our device. False: OUT is left alone. */
static bool ReadDriverVersion(char *out, size_t size)
{
   static const char kClass[] = "SYSTEM\\CurrentControlSet\\Control\\Class\\"
                                "{4d36e968-e325-11ce-bfc1-08002be10318}";
   static const char kDevice[] = "ACPI\\RADXA80";
   HKEY cls;
   if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, kClass, 0, KEY_READ, &cls) != ERROR_SUCCESS)
      return false;
   bool found = false;
   for (DWORD i = 0; !found; i++) {
      char sub[256], id[128], version[64];
      DWORD n = sizeof(sub);
      if (RegEnumKeyExA(cls, i, sub, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
         break;
      n = sizeof(id);
      if (RegGetValueA(cls, sub, "MatchingDeviceId", RRF_RT_REG_SZ, nullptr, id, &n) != ERROR_SUCCESS ||
          _strnicmp(id, kDevice, sizeof(kDevice) - 1))
         continue;
      n = sizeof(version);
      if (RegGetValueA(cls, sub, "DriverVersion", RRF_RT_REG_SZ, nullptr, version, &n) != ERROR_SUCCESS)
         continue;
      snprintf(out, size, "%s", version);
      found = true;
   }
   RegCloseKey(cls);
   return found;
}

void EnsureDeviceInfo()
{
   if (g_Device.info_valid) return;
   memset(&g_Device.info, 0, sizeof(g_Device.info));
   snprintf(g_Device.info.device_name, sizeof(g_Device.info.device_name),
            "PowerVR BXM-4-64 MC1");
   snprintf(g_Device.info.driver_version, sizeof(g_Device.info.driver_version), "1.0");
   g_Device.info.max_compute_units = 4;
   g_Device.info.max_work_group_size = 512;
   g_Device.info.max_work_item_sizes[0] = 512;
   g_Device.info.max_work_item_sizes[1] = 512;
   g_Device.info.max_work_item_sizes[2] = 64;
   g_Device.info.max_clock_mhz = 800;
   g_Device.info.global_mem_bytes = 1024ULL * 1024ULL * 1024ULL;
   g_Device.info.max_alloc_bytes = 256ULL * 1024ULL * 1024ULL;
   g_Device.info.local_mem_bytes = 32768;
   g_Device.info.address_bits = 64;

   if (EnsureBridge()) {
      void *tmp = nullptr;
      SunxiPvrClDeviceInfo di = {};
      if (g_Bridge.CreateContext(&tmp, &di) == 0) {
         g_Device.info = di;
         g_Bridge.DestroyContext(tmp);
      }
   }
   ReadDriverVersion(g_Device.info.driver_version, sizeof(g_Device.info.driver_version));
   g_Device.info_valid = true;
}

cl_event MakeCompletedEvent(cl_context ctx, cl_command_queue q, cl_command_type type,
                            uint64_t t0, uint64_t t1)
{
   auto *ev = new _cl_event();
   ev->dispatch = &g_Dispatch;
   ev->ctx = ctx;
   ev->queue = q;
   ev->type = type;
   ev->status = CL_COMPLETE;
   ev->t_queued = t0;
   ev->t_submit = t0;
   ev->t_start = t0;
   ev->t_end = t1;
   return ev;
}

uint64_t NowNs()
{
   static LARGE_INTEGER freq = {};
   if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
   LARGE_INTEGER now;
   QueryPerformanceCounter(&now);
   uint64_t q = (uint64_t)now.QuadPart;
   uint64_t f = (uint64_t)freq.QuadPart;
   return (q / f) * 1000000000ULL + ((q % f) * 1000000000ULL) / f;
}

/* ============================================================================
 * OpenCL Core API implementations
 * ============================================================================ */

extern "C" {

CL_API_ENTRY cl_int CL_API_CALL
clIcdGetPlatformIDsKHR(cl_uint num_entries, cl_platform_id *platforms, cl_uint *num_platforms)
{
   if ((num_entries == 0 && platforms != nullptr) || (platforms == nullptr && num_platforms == nullptr))
      return CL_INVALID_VALUE;
   if (!EnsureBridge()) {
      if (num_platforms) *num_platforms = 0;
      return CL_PLATFORM_NOT_FOUND_KHR;
   }
   if (num_platforms) *num_platforms = 1;
   if (platforms && num_entries > 0) platforms[0] = &g_Platform;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetPlatformIDs(cl_uint num_entries, cl_platform_id *platforms, cl_uint *num_platforms)
{
   return clIcdGetPlatformIDsKHR(num_entries, platforms, num_platforms);
}

CL_API_ENTRY cl_int CL_API_CALL
clGetPlatformInfo(cl_platform_id platform, cl_platform_info param_name,
                  size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (platform && platform != &g_Platform) return CL_INVALID_PLATFORM;
   switch (param_name) {
   case CL_PLATFORM_PROFILE:    return WriteStr("FULL_PROFILE", param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_VERSION:    return WriteStr("OpenCL 3.0 Sunxi PowerVR", param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_NUMERIC_VERSION: return WriteVal<cl_version>(CL_MAKE_VERSION(3, 0, 0), param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_NAME:       return WriteStr("Sunxi PowerVR OpenCL", param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_VENDOR:     return WriteStr("Allwinner / Imagination Technologies", param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_EXTENSIONS: return WriteStr("cl_khr_icd cl_khr_il_program cl_khr_global_int32_base_atomics cl_khr_global_int32_extended_atomics cl_khr_3d_image_writes cl_khr_d3d11_sharing cl_khr_gl_sharing", param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_ICD_SUFFIX_KHR: return WriteStr("SUNXI", param_value_size, param_value, param_value_size_ret);
   case CL_PLATFORM_HOST_TIMER_RESOLUTION: return WriteVal<cl_ulong>(100, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clGetDeviceIDs(cl_platform_id platform, cl_device_type device_type,
               cl_uint num_entries, cl_device_id *devices, cl_uint *num_devices)
{
   if (platform && platform != &g_Platform) return CL_INVALID_PLATFORM;
   if ((num_entries == 0 && devices != nullptr) || (devices == nullptr && num_devices == nullptr))
      return CL_INVALID_VALUE;
   if (!(device_type & (CL_DEVICE_TYPE_GPU | CL_DEVICE_TYPE_DEFAULT | CL_DEVICE_TYPE_ALL))) {
      if (num_devices) *num_devices = 0;
      return CL_DEVICE_NOT_FOUND;
   }
   EnsureDeviceInfo();
   if (num_devices) *num_devices = 1;
   if (devices && num_entries > 0) devices[0] = &g_Device;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetDeviceInfo(cl_device_id device, cl_device_info param_name,
                size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (device != &g_Device) return CL_INVALID_DEVICE;
   EnsureDeviceInfo();
   const auto &di = g_Device.info;
   size_t wis[3] = { di.max_work_item_sizes[0], di.max_work_item_sizes[1], di.max_work_item_sizes[2] };

   switch (param_name) {
   case CL_DEVICE_TYPE:                 return WriteVal<cl_device_type>(CL_DEVICE_TYPE_GPU, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_VENDOR_ID:            return WriteVal<cl_uint>(0x1010, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_COMPUTE_UNITS:    return WriteVal<cl_uint>(di.max_compute_units, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_WORK_ITEM_DIMENSIONS: return WriteVal<cl_uint>(3, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_WORK_GROUP_SIZE:  return WriteVal<size_t>(di.max_work_group_size, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_WORK_ITEM_SIZES:  return WriteInfo(wis, sizeof(wis), param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PREFERRED_VECTOR_WIDTH_CHAR:   return WriteVal<cl_uint>(4, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PREFERRED_VECTOR_WIDTH_SHORT:  return WriteVal<cl_uint>(2, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PREFERRED_VECTOR_WIDTH_INT:    return WriteVal<cl_uint>(1, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PREFERRED_VECTOR_WIDTH_LONG:   return WriteVal<cl_uint>(1, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PREFERRED_VECTOR_WIDTH_FLOAT:  return WriteVal<cl_uint>(1, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PREFERRED_VECTOR_WIDTH_DOUBLE: return WriteVal<cl_uint>(0, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_CLOCK_FREQUENCY:  return WriteVal<cl_uint>(di.max_clock_mhz, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_ADDRESS_BITS:         return WriteVal<cl_uint>(di.address_bits, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_MEM_ALLOC_SIZE:   return WriteVal<cl_ulong>(di.max_alloc_bytes, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE_SUPPORT:        return WriteVal<cl_bool>(CL_TRUE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_READ_IMAGE_ARGS:  return WriteVal<cl_uint>(SUNXI_CL_MAX_IMAGES, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_WRITE_IMAGE_ARGS: return WriteVal<cl_uint>(SUNXI_CL_MAX_IMAGES, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_READ_WRITE_IMAGE_ARGS: return WriteVal<cl_uint>(SUNXI_CL_MAX_IMAGES, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE2D_MAX_WIDTH:    return WriteVal<size_t>(8192, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE2D_MAX_HEIGHT:   return WriteVal<size_t>(8192, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE3D_MAX_WIDTH:    return WriteVal<size_t>(2048, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE3D_MAX_HEIGHT:   return WriteVal<size_t>(2048, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE3D_MAX_DEPTH:    return WriteVal<size_t>(2048, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE_MAX_BUFFER_SIZE: return WriteVal<size_t>(65536, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IMAGE_MAX_ARRAY_SIZE: return WriteVal<size_t>(256, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_SAMPLERS:         return WriteVal<cl_uint>(16, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_PARAMETER_SIZE:   return WriteVal<size_t>(1024, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MEM_BASE_ADDR_ALIGN:  return WriteVal<cl_uint>(1024, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MIN_DATA_TYPE_ALIGN_SIZE: return WriteVal<cl_uint>(128, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_SINGLE_FP_CONFIG:     return WriteVal<cl_device_fp_config>(CL_FP_ROUND_TO_NEAREST | CL_FP_INF_NAN | CL_FP_FMA, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_DOUBLE_FP_CONFIG:     return WriteVal<cl_device_fp_config>(0, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_GLOBAL_MEM_CACHE_TYPE: return WriteVal<cl_device_mem_cache_type>(CL_READ_WRITE_CACHE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_GLOBAL_MEM_CACHELINE_SIZE: return WriteVal<cl_uint>(64, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_GLOBAL_MEM_CACHE_SIZE: return WriteVal<cl_ulong>(65536, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_GLOBAL_MEM_SIZE:      return WriteVal<cl_ulong>(di.global_mem_bytes, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_CONSTANT_BUFFER_SIZE: return WriteVal<cl_ulong>(65536, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_MAX_CONSTANT_ARGS:    return WriteVal<cl_uint>(8, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_LOCAL_MEM_TYPE:       return WriteVal<cl_device_local_mem_type>(CL_LOCAL, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_LOCAL_MEM_SIZE:       return WriteVal<cl_ulong>(di.local_mem_bytes, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_ERROR_CORRECTION_SUPPORT: return WriteVal<cl_bool>(CL_FALSE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_HOST_UNIFIED_MEMORY:  return WriteVal<cl_bool>(CL_TRUE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PROFILING_TIMER_RESOLUTION: return WriteVal<size_t>(100, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_ENDIAN_LITTLE:        return WriteVal<cl_bool>(CL_TRUE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_AVAILABLE:            return WriteVal<cl_bool>(CL_TRUE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_COMPILER_AVAILABLE:   return WriteVal<cl_bool>(CL_TRUE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_LINKER_AVAILABLE:     return WriteVal<cl_bool>(CL_TRUE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_EXECUTION_CAPABILITIES: return WriteVal<cl_device_exec_capabilities>(CL_EXEC_KERNEL, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_QUEUE_ON_HOST_PROPERTIES: return WriteVal<cl_command_queue_properties>(CL_QUEUE_PROFILING_ENABLE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PLATFORM:             return WriteVal<cl_platform_id>(&g_Platform, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_NAME:                 return WriteStr(di.device_name, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_VENDOR:               return WriteStr("Imagination Technologies", param_value_size, param_value, param_value_size_ret);
   case CL_DRIVER_VERSION:              return WriteStr(di.driver_version, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PROFILE:              return WriteStr("FULL_PROFILE", param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_VERSION:              return WriteStr("OpenCL 3.0 PowerVR BXM-4-64 MC1", param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_NUMERIC_VERSION:      return WriteVal<cl_version>(CL_MAKE_VERSION(3, 0, 0), param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_OPENCL_C_VERSION:     return WriteStr("OpenCL C 1.2", param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_IL_VERSION:           return WriteStr("SPIR-V_1.5", param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_EXTENSIONS:           return WriteStr("cl_khr_il_program cl_khr_global_int32_base_atomics cl_khr_global_int32_extended_atomics cl_khr_3d_image_writes cl_khr_d3d11_sharing cl_khr_gl_sharing", param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_BUILT_IN_KERNELS:     return WriteStr("", param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_REFERENCE_COUNT:      return WriteVal<cl_uint>(1, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PARENT_DEVICE:        return WriteVal<cl_device_id>(nullptr, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PARTITION_MAX_SUB_DEVICES: return WriteVal<cl_uint>(0, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_ATOMIC_MEMORY_CAPABILITIES: return WriteVal<cl_device_atomic_capabilities>(CL_DEVICE_ATOMIC_ORDER_RELAXED | CL_DEVICE_ATOMIC_SCOPE_WORK_GROUP, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_ATOMIC_FENCE_CAPABILITIES:  return WriteVal<cl_device_atomic_capabilities>(CL_DEVICE_ATOMIC_ORDER_RELAXED | CL_DEVICE_ATOMIC_ORDER_ACQ_REL | CL_DEVICE_ATOMIC_SCOPE_WORK_GROUP, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_GENERIC_ADDRESS_SPACE_SUPPORT: return WriteVal<cl_bool>(CL_FALSE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_WORK_GROUP_COLLECTIVE_FUNCTIONS_SUPPORT: return WriteVal<cl_bool>(CL_FALSE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_PIPE_SUPPORT:         return WriteVal<cl_bool>(CL_FALSE, param_value_size, param_value, param_value_size_ret);
   case CL_DEVICE_SVM_CAPABILITIES:     return WriteVal<cl_device_svm_capabilities>(0, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_context CL_API_CALL
clCreateContext(const cl_context_properties *properties, cl_uint num_devices,
                const cl_device_id *devices,
                void (CL_CALLBACK *)(const char *, const void *, size_t, void *),
                void *, cl_int *errcode_ret)
{
   if (!num_devices || !devices || devices[0] != &g_Device) {
      if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE;
      return nullptr;
   }
   if (!EnsureBridge()) {
      if (errcode_ret) *errcode_ret = CL_DEVICE_NOT_AVAILABLE;
      return nullptr;
   }
   void *pvr = nullptr;
   SunxiPvrClDeviceInfo di = {};
   if (g_Bridge.CreateContext(&pvr, &di) != 0) {
      if (errcode_ret) *errcode_ret = CL_OUT_OF_RESOURCES;
      return nullptr;
   }
   g_Device.info = di;
   g_Device.info_valid = true;

   auto *ctx = new _cl_context();
   ctx->dispatch = &g_Dispatch;
   ctx->pvr_ctx = pvr;
   ctx->device = &g_Device;
   if (properties) {
      for (size_t i = 0; properties[i] != 0; i += 2) {
         ctx->props.push_back(properties[i]);
         ctx->props.push_back(properties[i + 1]);
      }
      ctx->props.push_back(0);
   }
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return ctx;
}

CL_API_ENTRY cl_context CL_API_CALL
clCreateContextFromType(const cl_context_properties *properties, cl_device_type device_type,
                        void (CL_CALLBACK *pfn_notify)(const char *, const void *, size_t, void *),
                        void *user_data, cl_int *errcode_ret)
{
   if (!(device_type & (CL_DEVICE_TYPE_GPU | CL_DEVICE_TYPE_DEFAULT | CL_DEVICE_TYPE_ALL))) {
      if (errcode_ret) *errcode_ret = CL_DEVICE_NOT_FOUND;
      return nullptr;
   }
   cl_device_id dev = &g_Device;
   return clCreateContext(properties, 1, &dev, pfn_notify, user_data, errcode_ret);
}

CL_API_ENTRY cl_int CL_API_CALL clRetainContext(cl_context ctx)
{
   if (!ctx) return CL_INVALID_CONTEXT;
   ctx->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseContext(cl_context ctx)
{
   if (!ctx) return CL_INVALID_CONTEXT;
   if (ctx->refcount.fetch_sub(1) == 1) {
      if (ctx->pvr_ctx && g_Bridge.DestroyContext) g_Bridge.DestroyContext(ctx->pvr_ctx);
      delete ctx;
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetContextInfo(cl_context ctx, cl_context_info param_name,
                 size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!ctx) return CL_INVALID_CONTEXT;
   switch (param_name) {
   case CL_CONTEXT_REFERENCE_COUNT: return WriteVal<cl_uint>(ctx->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_CONTEXT_NUM_DEVICES:     return WriteVal<cl_uint>(1, param_value_size, param_value, param_value_size_ret);
   case CL_CONTEXT_DEVICES:         return WriteVal<cl_device_id>(ctx->device, param_value_size, param_value, param_value_size_ret);
   case CL_CONTEXT_PROPERTIES:
      return WriteInfo(ctx->props.data(), ctx->props.size() * sizeof(cl_context_properties),
                       param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_command_queue CL_API_CALL
clCreateCommandQueue(cl_context ctx, cl_device_id device, cl_command_queue_properties props, cl_int *errcode_ret)
{
   if (!ctx) { if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT; return nullptr; }
   if (device != &g_Device) { if (errcode_ret) *errcode_ret = CL_INVALID_DEVICE; return nullptr; }
   auto *q = new _cl_command_queue();
   q->dispatch = &g_Dispatch;
   q->ctx = ctx;
   q->device = device;
   q->props = props;
   clRetainContext(ctx);
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return q;
}

CL_API_ENTRY cl_command_queue CL_API_CALL
clCreateCommandQueueWithProperties(cl_context ctx, cl_device_id device,
                                   const cl_queue_properties *properties, cl_int *errcode_ret)
{
   cl_command_queue_properties qp = 0;
   if (properties) {
      for (size_t i = 0; properties[i] != 0; i += 2) {
         if (properties[i] == CL_QUEUE_PROPERTIES) qp = (cl_command_queue_properties)properties[i + 1];
      }
   }
   return clCreateCommandQueue(ctx, device, qp, errcode_ret);
}

CL_API_ENTRY cl_int CL_API_CALL clRetainCommandQueue(cl_command_queue q)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   q->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseCommandQueue(cl_command_queue q)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   if (q->refcount.fetch_sub(1) == 1) {
      clReleaseContext(q->ctx);
      delete q;
   }
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clGetCommandQueueInfo(cl_command_queue q, cl_command_queue_info param_name,
                      size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   switch (param_name) {
   case CL_QUEUE_CONTEXT:         return WriteVal<cl_context>(q->ctx, param_value_size, param_value, param_value_size_ret);
   case CL_QUEUE_DEVICE:          return WriteVal<cl_device_id>(q->device, param_value_size, param_value, param_value_size_ret);
   case CL_QUEUE_REFERENCE_COUNT: return WriteVal<cl_uint>(q->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_QUEUE_PROPERTIES:      return WriteVal<cl_command_queue_properties>(q->props, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

/* ============================================================================
 * Queue Synchronization & Events
 * ============================================================================ */

CL_API_ENTRY cl_int CL_API_CALL clEnqueueBarrier(cl_command_queue q)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueBarrierWithWaitList(cl_command_queue q, cl_uint, const cl_event *, cl_event *event)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   uint64_t t = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_BARRIER, t, t);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clEnqueueMarker(cl_command_queue q, cl_event *event)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   uint64_t t = NowNs();
   if (event) *event = MakeCompletedEvent(q->ctx, q, CL_COMMAND_MARKER, t, t);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL
clEnqueueMarkerWithWaitList(cl_command_queue q, cl_uint, const cl_event *, cl_event *event)
{
   return clEnqueueMarker(q, event);
}

CL_API_ENTRY cl_int CL_API_CALL clFlush(cl_command_queue q)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clFinish(cl_command_queue q)
{
   if (!q) return CL_INVALID_COMMAND_QUEUE;
   g_Bridge.Finish(q->ctx->pvr_ctx);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clWaitForEvents(cl_uint, const cl_event *) { return CL_SUCCESS; }

CL_API_ENTRY cl_int CL_API_CALL
clGetEventInfo(cl_event ev, cl_event_info param_name,
               size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!ev) return CL_INVALID_EVENT;
   switch (param_name) {
   case CL_EVENT_COMMAND_QUEUE:            return WriteVal<cl_command_queue>(ev->queue, param_value_size, param_value, param_value_size_ret);
   case CL_EVENT_COMMAND_TYPE:             return WriteVal<cl_command_type>(ev->type, param_value_size, param_value, param_value_size_ret);
   case CL_EVENT_REFERENCE_COUNT:          return WriteVal<cl_uint>(ev->refcount.load(), param_value_size, param_value, param_value_size_ret);
   case CL_EVENT_COMMAND_EXECUTION_STATUS: return WriteVal<cl_int>(ev->status, param_value_size, param_value, param_value_size_ret);
   case CL_EVENT_CONTEXT:                  return WriteVal<cl_context>(ev->ctx, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL
clGetEventProfilingInfo(cl_event ev, cl_profiling_info param_name,
                        size_t param_value_size, void *param_value, size_t *param_value_size_ret)
{
   if (!ev) return CL_INVALID_EVENT;
   switch (param_name) {
   case CL_PROFILING_COMMAND_QUEUED:   return WriteVal<cl_ulong>(ev->t_queued, param_value_size, param_value, param_value_size_ret);
   case CL_PROFILING_COMMAND_SUBMIT:   return WriteVal<cl_ulong>(ev->t_submit, param_value_size, param_value, param_value_size_ret);
   case CL_PROFILING_COMMAND_START:    return WriteVal<cl_ulong>(ev->t_start, param_value_size, param_value, param_value_size_ret);
   case CL_PROFILING_COMMAND_END:      return WriteVal<cl_ulong>(ev->t_end, param_value_size, param_value, param_value_size_ret);
   case CL_PROFILING_COMMAND_COMPLETE: return WriteVal<cl_ulong>(ev->t_end, param_value_size, param_value, param_value_size_ret);
   default: return CL_INVALID_VALUE;
   }
}

CL_API_ENTRY cl_int CL_API_CALL clRetainEvent(cl_event ev)
{
   if (!ev) return CL_INVALID_EVENT;
   ev->refcount.fetch_add(1);
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clReleaseEvent(cl_event ev)
{
   if (!ev) return CL_INVALID_EVENT;
   if (ev->refcount.fetch_sub(1) == 1) delete ev;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_event CL_API_CALL clCreateUserEvent(cl_context ctx, cl_int *errcode_ret)
{
   if (!ctx) { if (errcode_ret) *errcode_ret = CL_INVALID_CONTEXT; return nullptr; }
   uint64_t t = NowNs();
   cl_event ev = MakeCompletedEvent(ctx, nullptr, CL_COMMAND_USER, t, t);
   ev->status = CL_SUBMITTED;
   if (errcode_ret) *errcode_ret = CL_SUCCESS;
   return ev;
}

CL_API_ENTRY cl_int CL_API_CALL clSetUserEventStatus(cl_event ev, cl_int status)
{
   if (!ev) return CL_INVALID_EVENT;
   ev->status = status;
   return CL_SUCCESS;
}

CL_API_ENTRY cl_int CL_API_CALL clUnloadCompiler(void) { return CL_SUCCESS; }
CL_API_ENTRY cl_int CL_API_CALL clUnloadPlatformCompiler(cl_platform_id) { return CL_SUCCESS; }

CL_API_ENTRY void * CL_API_CALL clGetExtensionFunctionAddress(const char *func_name)
{
   if (!func_name) return nullptr;
   if (strcmp(func_name, "clIcdGetPlatformIDsKHR") == 0) return (void *)&clIcdGetPlatformIDsKHR;
   if (strcmp(func_name, "clCreateProgramWithILKHR") == 0) return (void *)&clCreateProgramWithIL;
   return LookupInteropExtensionFunction(func_name);
}

CL_API_ENTRY void * CL_API_CALL
clGetExtensionFunctionAddressForPlatform(cl_platform_id, const char *func_name)
{
   return clGetExtensionFunctionAddress(func_name);
}

} /* extern "C" */

/* Populate Khronos cl_icd_dispatch table at DLL load */
struct DispatchInit {
   DispatchInit()
   {
      memset(&g_Dispatch, 0, sizeof(g_Dispatch));
      g_Dispatch.clGetPlatformIDs = &clGetPlatformIDs;
      g_Dispatch.clGetPlatformInfo = &clGetPlatformInfo;
      g_Dispatch.clGetDeviceIDs = &clGetDeviceIDs;
      g_Dispatch.clGetDeviceInfo = &clGetDeviceInfo;
      g_Dispatch.clCreateContext = &clCreateContext;
      g_Dispatch.clCreateContextFromType = &clCreateContextFromType;
      g_Dispatch.clRetainContext = &clRetainContext;
      g_Dispatch.clReleaseContext = &clReleaseContext;
      g_Dispatch.clGetContextInfo = &clGetContextInfo;
      g_Dispatch.clCreateCommandQueue = &clCreateCommandQueue;
      g_Dispatch.clCreateCommandQueueWithProperties = &clCreateCommandQueueWithProperties;
      g_Dispatch.clRetainCommandQueue = &clRetainCommandQueue;
      g_Dispatch.clReleaseCommandQueue = &clReleaseCommandQueue;
      g_Dispatch.clGetCommandQueueInfo = &clGetCommandQueueInfo;
      g_Dispatch.clCreateBuffer = &clCreateBuffer;
      g_Dispatch.clCreateSubBuffer = &clCreateSubBuffer;
      g_Dispatch.clCreateImage = &clCreateImage;
      g_Dispatch.clCreateImage2D = &clCreateImage2D;
      g_Dispatch.clCreateImage3D = &clCreateImage3D;
      g_Dispatch.clGetSupportedImageFormats = &clGetSupportedImageFormats;
      g_Dispatch.clGetImageInfo = &clGetImageInfo;
      g_Dispatch.clRetainMemObject = &clRetainMemObject;
      g_Dispatch.clReleaseMemObject = &clReleaseMemObject;
      g_Dispatch.clGetMemObjectInfo = &clGetMemObjectInfo;
      g_Dispatch.clEnqueueReadBuffer = &clEnqueueReadBuffer;
      g_Dispatch.clEnqueueWriteBuffer = &clEnqueueWriteBuffer;
      g_Dispatch.clEnqueueCopyBuffer = &clEnqueueCopyBuffer;
      g_Dispatch.clEnqueueFillBuffer = &clEnqueueFillBuffer;
      g_Dispatch.clEnqueueMapBuffer = &clEnqueueMapBuffer;
      g_Dispatch.clEnqueueReadImage = &clEnqueueReadImage;
      g_Dispatch.clEnqueueWriteImage = &clEnqueueWriteImage;
      g_Dispatch.clEnqueueCopyImage = &clEnqueueCopyImage;
      g_Dispatch.clEnqueueFillImage = &clEnqueueFillImage;
      g_Dispatch.clEnqueueCopyImageToBuffer = &clEnqueueCopyImageToBuffer;
      g_Dispatch.clEnqueueCopyBufferToImage = &clEnqueueCopyBufferToImage;
      g_Dispatch.clEnqueueUnmapMemObject = &clEnqueueUnmapMemObject;
      g_Dispatch.clCreateSampler = &clCreateSampler;
      g_Dispatch.clCreateSamplerWithProperties = &clCreateSamplerWithProperties;
      g_Dispatch.clRetainSampler = &clRetainSampler;
      g_Dispatch.clReleaseSampler = &clReleaseSampler;
      g_Dispatch.clGetSamplerInfo = &clGetSamplerInfo;
      g_Dispatch.clCreateProgramWithSource = &clCreateProgramWithSource;
      g_Dispatch.clCreateProgramWithIL = &clCreateProgramWithIL;
      g_Dispatch.clCreateProgramWithBinary = &clCreateProgramWithBinary;
      g_Dispatch.clRetainProgram = &clRetainProgram;
      g_Dispatch.clReleaseProgram = &clReleaseProgram;
      g_Dispatch.clBuildProgram = &clBuildProgram;
      g_Dispatch.clCompileProgram = &clCompileProgram;
      g_Dispatch.clLinkProgram = &clLinkProgram;
      g_Dispatch.clGetProgramInfo = &clGetProgramInfo;
      g_Dispatch.clGetProgramBuildInfo = &clGetProgramBuildInfo;
      g_Dispatch.clCreateKernel = &clCreateKernel;
      g_Dispatch.clCreateKernelsInProgram = &clCreateKernelsInProgram;
      g_Dispatch.clRetainKernel = &clRetainKernel;
      g_Dispatch.clReleaseKernel = &clReleaseKernel;
      g_Dispatch.clSetKernelArg = &clSetKernelArg;
      g_Dispatch.clGetKernelInfo = &clGetKernelInfo;
      g_Dispatch.clGetKernelWorkGroupInfo = &clGetKernelWorkGroupInfo;
      g_Dispatch.clEnqueueNDRangeKernel = &clEnqueueNDRangeKernel;
      g_Dispatch.clEnqueueTask = &clEnqueueTask;
      g_Dispatch.clEnqueueBarrier = &clEnqueueBarrier;
      g_Dispatch.clEnqueueBarrierWithWaitList = &clEnqueueBarrierWithWaitList;
      g_Dispatch.clEnqueueMarker = &clEnqueueMarker;
      g_Dispatch.clEnqueueMarkerWithWaitList = &clEnqueueMarkerWithWaitList;
      g_Dispatch.clFlush = &clFlush;
      g_Dispatch.clFinish = &clFinish;
      g_Dispatch.clWaitForEvents = &clWaitForEvents;
      g_Dispatch.clGetEventInfo = &clGetEventInfo;
      g_Dispatch.clGetEventProfilingInfo = &clGetEventProfilingInfo;
      g_Dispatch.clRetainEvent = &clRetainEvent;
      g_Dispatch.clReleaseEvent = &clReleaseEvent;
      g_Dispatch.clCreateUserEvent = &clCreateUserEvent;
      g_Dispatch.clSetUserEventStatus = &clSetUserEventStatus;
      g_Dispatch.clGetExtensionFunctionAddress = &clGetExtensionFunctionAddress;
      g_Dispatch.clGetExtensionFunctionAddressForPlatform = &clGetExtensionFunctionAddressForPlatform;
      g_Dispatch.clUnloadCompiler = &clUnloadCompiler;
      g_Dispatch.clUnloadPlatformCompiler = &clUnloadPlatformCompiler;
      InitInteropDispatch(&g_Dispatch);
   }
};
static DispatchInit g_DispatchInit;
