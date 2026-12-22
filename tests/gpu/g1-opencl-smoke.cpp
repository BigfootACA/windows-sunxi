/* SPDX-License-Identifier: MIT */
/*
 * g1-opencl-smoke.cpp - End-to-end OpenCL 3.0 / 1.2 ICD hardware verification
 * for sunxi_gpu_opencl.dll on Radxa CM-A7 (PowerVR BXM-4-64 MC1 CDM).
 */
#define CL_TARGET_OPENCL_VERSION 300
#define CL_USE_DEPRECATED_OPENCL_1_2_APIS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <CL/cl.h>
#include <CL/cl_icd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

struct ClHandleHead {
   const cl_icd_dispatch *dispatch;
};

static std::string FindOpenClIcdPath()
{
   /* 1. DCH Display Adapter registry key (HKR,,OpenCLDriverName) */
   for (int i = 0; i < 8; ++i) {
      char sub[160];
      snprintf(sub, sizeof sub,
               "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\%04d", i);
      HKEY hKey = nullptr;
      if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, sub, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
         char val[512] = {};
         DWORD len = sizeof(val), type = 0;
         if (RegQueryValueExA(hKey, "OpenCLDriverName", nullptr, &type, (LPBYTE)val, &len) == ERROR_SUCCESS &&
             val[0] != '\0') {
            RegCloseKey(hKey);
            return std::string(val);
         }
         RegCloseKey(hKey);
      }
   }
   /* 2. Legacy Khronos OpenCL Vendors key */
   HKEY hKey = nullptr;
   if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\OpenCL\\Vendors", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
      char valName[512];
      DWORD nameLen = sizeof(valName);
      DWORD idx = 0;
      while (RegEnumValueA(hKey, idx++, valName, &nameLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
         if (strstr(valName, "sunxi_gpu_opencl.dll")) {
            RegCloseKey(hKey);
            return std::string(valName);
         }
         nameLen = sizeof(valName);
      }
      RegCloseKey(hKey);
   }
   return "sunxi_gpu_opencl.dll";
}

#define CHECK_CL(expr, name) do { \
   cl_int _rc = (expr); \
   if (_rc != CL_SUCCESS) { \
      fprintf(stderr, "FAIL: %s returned %d\n", name, (int)_rc); \
      return 1; \
   } \
} while (0)

int main(int argc, char **argv)
{
   std::string icdPath = (argc > 1) ? argv[1] : FindOpenClIcdPath();
   printf("Loading OpenCL ICD: %s\n", icdPath.c_str());

   HMODULE mod = LoadLibraryA(icdPath.c_str());
   if (!mod) {
      fprintf(stderr, "FAIL: LoadLibrary(%s) err=%lu\n", icdPath.c_str(), GetLastError());
      return 1;
   }

   auto pIcdGetPlatforms = (clIcdGetPlatformIDsKHR_t *)GetProcAddress(mod, "clIcdGetPlatformIDsKHR");
   if (!pIcdGetPlatforms) {
      fprintf(stderr, "FAIL: clIcdGetPlatformIDsKHR not exported\n");
      return 1;
   }

   cl_uint numPlat = 0;
   cl_platform_id plat = nullptr;
   CHECK_CL(pIcdGetPlatforms(1, &plat, &numPlat), "clIcdGetPlatformIDsKHR");
   if (numPlat < 1 || !plat) {
      fprintf(stderr, "FAIL: no OpenCL platforms\n");
      return 1;
   }
   const cl_icd_dispatch *d = ((const ClHandleHead *)plat)->dispatch;
   if (!d) {
      fprintf(stderr, "FAIL: platform dispatch table is NULL\n");
      return 1;
   }

   char pName[128] = {}, pVer[128] = {}, pSuf[64] = {};
   CHECK_CL(d->clGetPlatformInfo(plat, CL_PLATFORM_NAME, sizeof pName, pName, nullptr), "CL_PLATFORM_NAME");
   CHECK_CL(d->clGetPlatformInfo(plat, CL_PLATFORM_VERSION, sizeof pVer, pVer, nullptr), "CL_PLATFORM_VERSION");
   CHECK_CL(d->clGetPlatformInfo(plat, CL_PLATFORM_ICD_SUFFIX_KHR, sizeof pSuf, pSuf, nullptr), "CL_PLATFORM_ICD_SUFFIX_KHR");
   printf("PASS [1/6] Platform: %s | %s | suffix=%s\n", pName, pVer, pSuf);

   cl_device_id dev = nullptr;
   cl_uint numDev = 0;
   CHECK_CL(d->clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 1, &dev, &numDev), "clGetDeviceIDs");
   char dName[128] = {}, dVer[128] = {}, dIl[64] = {};
   cl_uint cus = 0;
   size_t maxWg = 0;
   CHECK_CL(d->clGetDeviceInfo(dev, CL_DEVICE_NAME, sizeof dName, dName, nullptr), "CL_DEVICE_NAME");
   CHECK_CL(d->clGetDeviceInfo(dev, CL_DEVICE_VERSION, sizeof dVer, dVer, nullptr), "CL_DEVICE_VERSION");
   CHECK_CL(d->clGetDeviceInfo(dev, CL_DEVICE_IL_VERSION, sizeof dIl, dIl, nullptr), "CL_DEVICE_IL_VERSION");
   CHECK_CL(d->clGetDeviceInfo(dev, CL_DEVICE_MAX_COMPUTE_UNITS, sizeof cus, &cus, nullptr), "CL_DEVICE_MAX_COMPUTE_UNITS");
   CHECK_CL(d->clGetDeviceInfo(dev, CL_DEVICE_MAX_WORK_GROUP_SIZE, sizeof maxWg, &maxWg, nullptr), "CL_DEVICE_MAX_WORK_GROUP_SIZE");
   printf("PASS [2/6] Device: %s | %s | CUs=%u | maxWG=%zu | IL=%s\n", dName, dVer, cus, maxWg, dIl);

   cl_int err = CL_SUCCESS;
   cl_context ctx = d->clCreateContext(nullptr, 1, &dev, nullptr, nullptr, &err);
   CHECK_CL(err, "clCreateContext");
   cl_command_queue q = d->clCreateCommandQueue(ctx, dev, CL_QUEUE_PROFILING_ENABLE, &err);
   CHECK_CL(err, "clCreateCommandQueue");

   /* Test 3: Buffer Fill + GPU Copy + Read */
   {
      const uint32_t N = 1024;
      cl_mem b0 = d->clCreateBuffer(ctx, CL_MEM_READ_WRITE, N * 4, nullptr, &err); CHECK_CL(err, "buf0");
      cl_mem b1 = d->clCreateBuffer(ctx, CL_MEM_READ_WRITE, N * 4, nullptr, &err); CHECK_CL(err, "buf1");
      uint32_t pat = 0xCAFEBABEu;
      CHECK_CL(d->clEnqueueFillBuffer(q, b0, &pat, 4, 0, N * 4, 0, nullptr, nullptr), "fill");
      CHECK_CL(d->clEnqueueCopyBuffer(q, b0, b1, 0, 0, N * 4, 0, nullptr, nullptr), "copy");
      std::vector<uint32_t> out(N, 0);
      CHECK_CL(d->clEnqueueReadBuffer(q, b1, CL_TRUE, 0, N * 4, out.data(), 0, nullptr, nullptr), "read");
      for (uint32_t i = 0; i < N; ++i) {
         if (out[i] != pat) { fprintf(stderr, "FAIL [3/6] mismatch at %u: 0x%08x\n", i, out[i]); return 1; }
      }
      d->clReleaseMemObject(b0);
      d->clReleaseMemObject(b1);
      printf("PASS [3/6] Buffer Fill + GPU Copy + Readback (%u u32s exact)\n", N);
   }

   /* Test 4: OpenCL C SAXPY kernel on 16384 floats with profiling */
   {
      const char *src =
         "__kernel void saxpy(__global const float *a, __global const float *b, __global float *c, float alpha, int n) {\n"
         "    int i = get_global_id(0);\n"
         "    if (i < n) {\n"
         "        c[i] = fma(alpha, a[i], b[i]);\n"
         "    }\n"
         "}\n";
      cl_program prog = d->clCreateProgramWithSource(ctx, 1, &src, nullptr, &err); CHECK_CL(err, "createProg");
      err = d->clBuildProgram(prog, 1, &dev, nullptr, nullptr, nullptr);
      if (err != CL_SUCCESS) {
         char log[512] = {};
         d->clGetProgramBuildInfo(prog, dev, CL_PROGRAM_BUILD_LOG, sizeof log, log, nullptr);
         fprintf(stderr, "FAIL [4/6] build: %s\n", log);
         return 1;
      }
      cl_kernel k = d->clCreateKernel(prog, "saxpy", &err); CHECK_CL(err, "createKernel saxpy");
      const int N = 16384;
      const float alpha = 2.75f;
      std::vector<float> ha(N), hb(N), hc(N, 0.0f);
      for (int i = 0; i < N; ++i) { ha[i] = (float)i * 0.25f - 100.0f; hb[i] = (float)(i % 97) * 0.5f; }
      cl_mem da = d->clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, N * 4, ha.data(), &err); CHECK_CL(err, "da");
      cl_mem db = d->clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, N * 4, hb.data(), &err); CHECK_CL(err, "db");
      cl_mem dc = d->clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, N * 4, nullptr, &err); CHECK_CL(err, "dc");
      CHECK_CL(d->clSetKernelArg(k, 0, sizeof(cl_mem), &da), "arg0");
      CHECK_CL(d->clSetKernelArg(k, 1, sizeof(cl_mem), &db), "arg1");
      CHECK_CL(d->clSetKernelArg(k, 2, sizeof(cl_mem), &dc), "arg2");
      CHECK_CL(d->clSetKernelArg(k, 3, sizeof(float), &alpha), "arg3");
      CHECK_CL(d->clSetKernelArg(k, 4, sizeof(int), &N), "arg4");
      size_t gs = (size_t)N, ls = 64;
      cl_event ev = nullptr;
      CHECK_CL(d->clEnqueueNDRangeKernel(q, k, 1, nullptr, &gs, &ls, 0, nullptr, &ev), "dispatch saxpy");
      CHECK_CL(d->clFinish(q), "finish");
      CHECK_CL(d->clEnqueueReadBuffer(q, dc, CL_TRUE, 0, N * 4, hc.data(), 0, nullptr, nullptr), "read dc");
      cl_ulong t0 = 0, t1 = 0;
      d->clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_START, sizeof t0, &t0, nullptr);
      d->clGetEventProfilingInfo(ev, CL_PROFILING_COMMAND_END, sizeof t1, &t1, nullptr);
      float maxErr = 0.0f;
      for (int i = 0; i < N; ++i) {
         float ref = alpha * ha[i] + hb[i];
         float diff = fabsf(hc[i] - ref);
         if (diff > maxErr) maxErr = diff;
      }
      d->clReleaseEvent(ev);
      d->clReleaseMemObject(da); d->clReleaseMemObject(db); d->clReleaseMemObject(dc);
      d->clReleaseKernel(k); d->clReleaseProgram(prog);
      if (maxErr > 1e-3f) { fprintf(stderr, "FAIL [4/6] saxpy maxErr=%g\n", maxErr); return 1; }
      printf("PASS [4/6] OpenCL C SAXPY (%d floats, maxErr=%g, gpu=%.3f ms)\n", N, maxErr, (double)(t1 - t0) / 1e6);
   }

   /* Test 5: 2D 32x32 Matrix Multiply (loops + 2D global_id + scalar N) */
   {
      const char *src =
         "__kernel void matmul(__global const float *A, __global const float *B, __global float *C, int N) {\n"
         "    int col = get_global_id(0);\n"
         "    int row = get_global_id(1);\n"
         "    if (row < N && col < N) {\n"
         "        float sum = 0.0f;\n"
         "        for (int k = 0; k < N; ++k) {\n"
         "            sum += A[row * N + k] * B[k * N + col];\n"
         "        }\n"
         "        C[row * N + col] = sum;\n"
         "    }\n"
         "}\n";
      cl_program prog = d->clCreateProgramWithSource(ctx, 1, &src, nullptr, &err); CHECK_CL(err, "mm prog");
      CHECK_CL(d->clBuildProgram(prog, 1, &dev, nullptr, nullptr, nullptr), "mm build");
      cl_kernel k = d->clCreateKernel(prog, "matmul", &err); CHECK_CL(err, "mm kernel");
      const int N = 32;
      std::vector<float> A(N * N), B(N * N), C(N * N, 0.0f);
      for (int i = 0; i < N * N; ++i) { A[i] = (float)((i % 13) - 6) * 0.25f; B[i] = (float)((i % 11) - 5) * 0.5f; }
      cl_mem dA = d->clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, N * N * 4, A.data(), &err); CHECK_CL(err, "dA");
      cl_mem dB = d->clCreateBuffer(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, N * N * 4, B.data(), &err); CHECK_CL(err, "dB");
      cl_mem dC = d->clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, N * N * 4, nullptr, &err); CHECK_CL(err, "dC");
      CHECK_CL(d->clSetKernelArg(k, 0, sizeof(cl_mem), &dA), "mm a0");
      CHECK_CL(d->clSetKernelArg(k, 1, sizeof(cl_mem), &dB), "mm a1");
      CHECK_CL(d->clSetKernelArg(k, 2, sizeof(cl_mem), &dC), "mm a2");
      CHECK_CL(d->clSetKernelArg(k, 3, sizeof(int), &N), "mm a3");
      size_t gs[2] = {(size_t)N, (size_t)N};
      size_t ls[2] = {8, 8};
      CHECK_CL(d->clEnqueueNDRangeKernel(q, k, 2, nullptr, gs, ls, 0, nullptr, nullptr), "mm dispatch");
      CHECK_CL(d->clEnqueueReadBuffer(q, dC, CL_TRUE, 0, N * N * 4, C.data(), 0, nullptr, nullptr), "mm read");
      float maxErr = 0.0f;
      for (int r = 0; r < N; ++r) {
         for (int c = 0; c < N; ++c) {
            float ref = 0.0f;
            for (int kk = 0; kk < N; ++kk) ref += A[r * N + kk] * B[kk * N + c];
            float diff = fabsf(C[r * N + c] - ref);
            if (diff > maxErr) maxErr = diff;
         }
      }
      d->clReleaseMemObject(dA); d->clReleaseMemObject(dB); d->clReleaseMemObject(dC);
      d->clReleaseKernel(k); d->clReleaseProgram(prog);
      if (maxErr > 1e-3f) { fprintf(stderr, "FAIL [5/6] matmul maxErr=%g\n", maxErr); return 1; }
      printf("PASS [5/6] OpenCL C 2D MatMul (%dx%d, maxErr=%g)\n", N, N, maxErr);
   }

   /* Test 6: Atomic global histogram + math sqrt */
   {
      const char *src =
         "__kernel void hist_sqrt(__global uint *bins, __global float *out, int n) {\n"
         "    int i = get_global_id(0);\n"
         "    if (i < n) {\n"
         "        atomic_add(&bins[i & 7], 1u);\n"
         "        out[i] = sqrt((float)(i * i));\n"
         "    }\n"
         "}\n";
      cl_program prog = d->clCreateProgramWithSource(ctx, 1, &src, nullptr, &err); CHECK_CL(err, "at prog");
      CHECK_CL(d->clBuildProgram(prog, 1, &dev, nullptr, nullptr, nullptr), "at build");
      cl_kernel k = d->clCreateKernel(prog, "hist_sqrt", &err); CHECK_CL(err, "at kernel");
      const int N = 1024;
      uint32_t zero = 0;
      cl_mem dBins = d->clCreateBuffer(ctx, CL_MEM_READ_WRITE, 8 * 4, nullptr, &err); CHECK_CL(err, "dBins");
      cl_mem dOut  = d->clCreateBuffer(ctx, CL_MEM_WRITE_ONLY, N * 4, nullptr, &err); CHECK_CL(err, "dOut");
      CHECK_CL(d->clEnqueueFillBuffer(q, dBins, &zero, 4, 0, 8 * 4, 0, nullptr, nullptr), "zero bins");
      CHECK_CL(d->clSetKernelArg(k, 0, sizeof(cl_mem), &dBins), "at a0");
      CHECK_CL(d->clSetKernelArg(k, 1, sizeof(cl_mem), &dOut), "at a1");
      CHECK_CL(d->clSetKernelArg(k, 2, sizeof(int), &N), "at a2");
      size_t gs = (size_t)N, ls = 64;
      CHECK_CL(d->clEnqueueNDRangeKernel(q, k, 1, nullptr, &gs, &ls, 0, nullptr, nullptr), "at dispatch");
      uint32_t bins[8] = {};
      std::vector<float> out(N, 0.0f);
      CHECK_CL(d->clEnqueueReadBuffer(q, dBins, CL_TRUE, 0, 8 * 4, bins, 0, nullptr, nullptr), "read bins");
      CHECK_CL(d->clEnqueueReadBuffer(q, dOut, CL_TRUE, 0, N * 4, out.data(), 0, nullptr, nullptr), "read out");
      for (int b = 0; b < 8; ++b) {
         if (bins[b] != (uint32_t)(N / 8)) {
            fprintf(stderr, "FAIL [6/6] bin[%d]=%u expected %u\n", b, bins[b], (uint32_t)(N / 8));
            return 1;
         }
      }
      float maxErr = 0.0f;
      for (int i = 0; i < N; ++i) {
         float diff = fabsf(out[i] - (float)i);
         if (diff > maxErr) maxErr = diff;
      }
      d->clReleaseMemObject(dBins); d->clReleaseMemObject(dOut);
      d->clReleaseKernel(k); d->clReleaseProgram(prog);
      if (maxErr > 1e-2f) { fprintf(stderr, "FAIL [6/6] sqrt maxErr=%g\n", maxErr); return 1; }
      printf("PASS [6/6] OpenCL C atomic_add histogram (8x128 exact) + sqrt (maxErr=%g)\n", maxErr);
   }

   d->clReleaseCommandQueue(q);
   d->clReleaseContext(ctx);
   printf("ALL 6/6 OPENCL POWERVR CDM HARDWARE TESTS PASSED!\n");
   return 0;
}
