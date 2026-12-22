/* SPDX-License-Identifier: MIT */
/*
 * g1-d3d9-smoke.cpp --
 *   End-to-end verification of native D3D9 / D3D9Ex / DirectDraw UMD on
 *   Radxa CM-A7 (PowerVR BXM-4-64 MC1, sunxi_gpu_umd.dll).
 *
 *   Cross-compile (ARM64):
 *     aarch64-w64-mingw32-clang++ -O2 -std=c++17 tools/g1-d3d9-smoke.cpp \
 *       -ld3d9 -ld3dcompiler -lgdi32 -luser32 -o g1-d3d9-smoke.exe
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <ddraw.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
   if (cond) { \
      g_pass++; \
      printf("  [PASS] " fmt "\n", ##__VA_ARGS__); \
   } else { \
      g_fail++; \
      printf("  [FAIL] " fmt "\n", ##__VA_ARGS__); \
   } \
} while (0)

static bool
ColorNear(DWORD bgra, int er, int eg, int eb, int tol = 8)
{
   int b = (bgra >> 0) & 0xff;
   int g = (bgra >> 8) & 0xff;
   int r = (bgra >> 16) & 0xff;
   return abs(r - er) <= tol && abs(g - eg) <= tol && abs(b - eb) <= tol;
}

static bool
ReadPixel(IDirect3DDevice9 *dev, IDirect3DSurface9 *rt, UINT x, UINT y, DWORD *out_bgra)
{
   D3DSURFACE_DESC desc = {};
   if (FAILED(rt->GetDesc(&desc)))
      return false;
   IDirect3DSurface9 *sys = nullptr;
   if (FAILED(dev->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format,
                                               D3DPOOL_SYSTEMMEM, &sys, nullptr)))
      return false;
   HRESULT hr = dev->GetRenderTargetData(rt, sys);
   if (FAILED(hr)) {
      sys->Release();
      return false;
   }
   D3DLOCKED_RECT lr = {};
   hr = sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
   if (FAILED(hr)) {
      sys->Release();
      return false;
   }
   const uint8_t *row = static_cast<const uint8_t *>(lr.pBits) + (size_t)y * lr.Pitch;
   *out_bgra = reinterpret_cast<const DWORD *>(row)[x];
   sys->UnlockRect();
   sys->Release();
   return true;
}

static void
PrintPixel(const char *label, DWORD bgra)
{
   printf("    %s = 0x%08lx (R=%u G=%u B=%u A=%u)\n", label, (unsigned long)bgra,
          (unsigned)((bgra >> 16) & 0xff), (unsigned)((bgra >> 8) & 0xff),
          (unsigned)(bgra & 0xff), (unsigned)((bgra >> 24) & 0xff));
}

struct VtxXyzRhw {
   float x, y, z, rhw;
   DWORD color;
};

struct Vtx3D {
   float x, y, z;
   float nx, ny, nz;
   float u, v;
};

static ID3DBlob *
CompileHlsl(const char *src, const char *entry, const char *target)
{
   ID3DBlob *code = nullptr, *err = nullptr;
   HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr,
                           entry, target, 0, 0, &code, &err);
   if (FAILED(hr)) {
      printf("    D3DCompile(%s) failed hr=0x%08lx: %s\n", target, (unsigned long)hr,
             err ? (const char *)err->GetBufferPointer() : "(no msg)");
      if (err) err->Release();
      return nullptr;
   }
   if (err) err->Release();
   return code;
}

static LRESULT CALLBACK
WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
   if (msg == WM_DESTROY) {
      PostQuitMessage(0);
      return 0;
   }
   return DefWindowProcA(hwnd, msg, wp, lp);
}

static void
TestDirectDraw(void)
{
   printf("\n=== Test 6: DirectDraw ===\n");
   HMODULE hdd = LoadLibraryA("ddraw.dll");
   if (!hdd) {
      printf("  [SKIP] ddraw.dll not present\n");
      return;
   }
   typedef HRESULT (WINAPI *PFN_DDCreateEx)(GUID *, LPVOID *, REFIID, IUnknown *);
   auto fn = reinterpret_cast<PFN_DDCreateEx>(GetProcAddress(hdd, "DirectDrawCreateEx"));
   if (!fn) {
      printf("  [SKIP] DirectDrawCreateEx not found\n");
      FreeLibrary(hdd);
      return;
   }
   IDirectDraw7 *dd = nullptr;
   HRESULT hr = fn(nullptr, reinterpret_cast<void **>(&dd), IID_IDirectDraw7, nullptr);
   CHECK(SUCCEEDED(hr) && dd != nullptr, "DirectDrawCreateEx hr=0x%08lx", (unsigned long)hr);
   if (dd) {
      DDCAPS hal = {}, hel = {};
      hal.dwSize = sizeof(hal);
      hel.dwSize = sizeof(hel);
      hr = dd->GetCaps(&hal, &hel);
      CHECK(SUCCEEDED(hr), "IDirectDraw7::GetCaps hr=0x%08lx dwCaps=0x%08lx dwCaps2=0x%08lx",
            (unsigned long)hr, (unsigned long)hal.dwCaps, (unsigned long)hal.dwCaps2);
      dd->SetCooperativeLevel(nullptr, DDSCL_NORMAL);
      DDSURFACEDESC2 ddsd = {};
      ddsd.dwSize = sizeof(ddsd);
      ddsd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
      ddsd.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN;
      ddsd.dwWidth = 128;
      ddsd.dwHeight = 128;
      IDirectDrawSurface7 *surf = nullptr;
      hr = dd->CreateSurface(&ddsd, &surf, nullptr);
      CHECK(SUCCEEDED(hr) && surf != nullptr, "IDirectDraw7::CreateSurface 128x128 hr=0x%08lx",
            (unsigned long)hr);
      if (surf) {
         DDBLTFX fx = {};
         fx.dwSize = sizeof(fx);
         fx.dwFillColor = 0x00FF00FF;
         hr = surf->Blt(nullptr, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
         CHECK(SUCCEEDED(hr), "IDirectDrawSurface7::Blt(COLORFILL) hr=0x%08lx", (unsigned long)hr);
         surf->Release();
      }
      dd->Release();
   }
   FreeLibrary(hdd);
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, nullptr, _IONBF, 0);
   int hold_ms = 0;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--hold") && i + 1 < argc)
         hold_ms = atoi(argv[++i]);
   }

   WNDCLASSA wc = {};
   wc.lpfnWndProc = WndProc;
   wc.hInstance = GetModuleHandleA(nullptr);
   wc.lpszClassName = "SunxiD3D9Smoke";
   RegisterClassA(&wc);

   const UINT W = 640, H = 480;
   HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "Sunxi D3D9 Native UMD Smoke",
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               120, 120, (int)W, (int)H, nullptr, nullptr, wc.hInstance, nullptr);
   ShowWindow(hwnd, SW_SHOW);
   UpdateWindow(hwnd);

   printf("=== Test 0: Adapter & Caps (D3D9 + D3D9Ex) ===\n");
   IDirect3D9Ex *d3d9ex = nullptr;
   HRESULT hr = Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d9ex);
   CHECK(SUCCEEDED(hr) && d3d9ex != nullptr, "Direct3DCreate9Ex hr=0x%08lx", (unsigned long)hr);
   if (!d3d9ex) {
      printf("FATAL: Direct3DCreate9Ex failed\n");
      return 1;
   }

   D3DADAPTER_IDENTIFIER9 ident = {};
   hr = d3d9ex->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &ident);
   CHECK(SUCCEEDED(hr), "Adapter: '%s' driver='%s'", ident.Description, ident.Driver);

   D3DCAPS9 caps = {};
   hr = d3d9ex->GetDeviceCaps(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps);
   CHECK(SUCCEEDED(hr) && caps.VertexShaderVersion >= D3DVS_VERSION(3, 0) &&
         caps.PixelShaderVersion >= D3DPS_VERSION(3, 0),
         "HAL Caps hr=0x%08lx: VS=%u.%u PS=%u.%u MaxVSConst=%lu MaxTex=%lux%lu MRT=%lu",
         (unsigned long)hr,
         (unsigned)D3DSHADER_VERSION_MAJOR(caps.VertexShaderVersion),
         (unsigned)D3DSHADER_VERSION_MINOR(caps.VertexShaderVersion),
         (unsigned)D3DSHADER_VERSION_MAJOR(caps.PixelShaderVersion),
         (unsigned)D3DSHADER_VERSION_MINOR(caps.PixelShaderVersion),
         (unsigned long)caps.MaxVertexShaderConst,
         (unsigned long)caps.MaxTextureWidth, (unsigned long)caps.MaxTextureHeight,
         (unsigned long)caps.NumSimultaneousRTs);

   D3DPRESENT_PARAMETERS pp = {};
   pp.Windowed = TRUE;
   pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
   pp.BackBufferFormat = D3DFMT_A8R8G8B8;
   pp.BackBufferWidth = W;
   pp.BackBufferHeight = H;
   pp.EnableAutoDepthStencil = TRUE;
   pp.AutoDepthStencilFormat = D3DFMT_D24S8;
   pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

   IDirect3DDevice9Ex *dev = nullptr;
   hr = d3d9ex->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                               D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr, &dev);
   CHECK(SUCCEEDED(hr) && dev != nullptr, "CreateDeviceEx(HAL|HWVP) hr=0x%08lx", (unsigned long)hr);
   if (!dev) {
      d3d9ex->Release();
      return 1;
   }

   IDirect3DSurface9 *backbuf = nullptr;
   dev->GetRenderTarget(0, &backbuf);

   /* ---- Test 1: FFP XYZRHW colored triangle ---- */
   printf("\n=== Test 1: FFP XYZRHW Triangle + Clear ===\n");
   dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_ARGB(255, 0, 32, 64), 1.0f, 0);
   dev->BeginScene();
   dev->SetRenderState(D3DRS_LIGHTING, FALSE);
   dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
   dev->SetRenderState(D3DRS_ZENABLE, FALSE);
   dev->SetTexture(0, nullptr);
   dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
   dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
   dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
   VtxXyzRhw tri1[3] = {
      { 320.0f,  60.0f, 0.5f, 1.0f, D3DCOLOR_ARGB(255, 255, 0, 0) },
      { 560.0f, 420.0f, 0.5f, 1.0f, D3DCOLOR_ARGB(255, 255, 0, 0) },
      {  80.0f, 420.0f, 0.5f, 1.0f, D3DCOLOR_ARGB(255, 255, 0, 0) },
   };
   dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri1, sizeof(VtxXyzRhw));
   dev->EndScene();

   DWORD px_bg = 0, px_tri = 0;
   ReadPixel(dev, backbuf, 10, 10, &px_bg);
   ReadPixel(dev, backbuf, 320, 280, &px_tri);
   PrintPixel("corner(10,10)", px_bg);
   PrintPixel("center(320,280)", px_tri);
   CHECK(ColorNear(px_bg, 0, 32, 64), "Clear color navy (0,32,64)");
   CHECK(ColorNear(px_tri, 255, 0, 0), "FFP XYZRHW triangle red (255,0,0)");

   /* ---- Test 2: FFP 3D Lit Textured Quad ---- */
   printf("\n=== Test 2: FFP 3D Lit Textured Quad ===\n");
   /* D3D9Ex disallows D3DPOOL_MANAGED; upload via SYSTEMMEM + UpdateTexture -> DEFAULT. */
   IDirect3DTexture9 *tex = nullptr;
   IDirect3DTexture9 *sys_tex = nullptr;
   hr = dev->CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr);
   HRESULT hr_sys = dev->CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys_tex, nullptr);
   CHECK(SUCCEEDED(hr) && tex != nullptr && SUCCEEDED(hr_sys) && sys_tex != nullptr,
         "CreateTexture 64x64 DEFAULT+SYSTEMMEM hr=0x%08lx/0x%08lx",
         (unsigned long)hr, (unsigned long)hr_sys);
   if (tex && sys_tex) {
      D3DLOCKED_RECT lr = {};
      sys_tex->LockRect(0, &lr, nullptr, 0);
      for (UINT y = 0; y < 64; y++) {
         DWORD *row = reinterpret_cast<DWORD *>(static_cast<uint8_t *>(lr.pBits) + y * lr.Pitch);
         for (UINT x = 0; x < 64; x++)
            row[x] = D3DCOLOR_ARGB(255, 0, 220, 60);
      }
      sys_tex->UnlockRect(0);
      hr = dev->UpdateTexture(sys_tex, tex);
      sys_tex->Release();
      sys_tex = nullptr;
      CHECK(SUCCEEDED(hr), "UpdateTexture SYSTEMMEM->DEFAULT hr=0x%08lx", (unsigned long)hr);

      D3DMATRIX id = {};
      id._11 = id._22 = id._33 = id._44 = 1.0f;
      dev->SetTransform(D3DTS_WORLD, &id);
      dev->SetTransform(D3DTS_VIEW, &id);
      dev->SetTransform(D3DTS_PROJECTION, &id);

      D3DMATERIAL9 mat = {};
      mat.Diffuse = {1.0f, 1.0f, 1.0f, 1.0f};
      mat.Ambient = {0.2f, 0.2f, 0.2f, 1.0f};
      dev->SetMaterial(&mat);

      D3DLIGHT9 light = {};
      light.Type = D3DLIGHT_DIRECTIONAL;
      light.Diffuse = {1.0f, 1.0f, 1.0f, 1.0f};
      light.Direction = {0.0f, 0.0f, 1.0f}; /* light shining toward +Z, normal faces -Z */
      dev->SetLight(0, &light);
      dev->LightEnable(0, TRUE);

      dev->SetRenderState(D3DRS_LIGHTING, TRUE);
      dev->SetRenderState(D3DRS_AMBIENT, D3DCOLOR_ARGB(255, 0, 0, 0));
      dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      dev->SetRenderState(D3DRS_ZENABLE, FALSE);
      dev->SetTexture(0, tex);
      dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
      dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
      dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);

      Vtx3D quad[4] = {
         { -0.8f,  0.8f, 0.5f,  0.0f, 0.0f, -1.0f,  0.0f, 0.0f },
         {  0.8f,  0.8f, 0.5f,  0.0f, 0.0f, -1.0f,  1.0f, 0.0f },
         { -0.8f, -0.8f, 0.5f,  0.0f, 0.0f, -1.0f,  0.0f, 1.0f },
         {  0.8f, -0.8f, 0.5f,  0.0f, 0.0f, -1.0f,  1.0f, 1.0f },
      };
      dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 0, 0, 0), 1.0f, 0);
      dev->BeginScene();
      dev->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);
      dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vtx3D));
      dev->EndScene();

      DWORD px_lit = 0;
      ReadPixel(dev, backbuf, 320, 240, &px_lit);
      PrintPixel("lit_tex_center(320,240)", px_lit);
      CHECK(ColorNear(px_lit, 0, 220, 60, 12), "FFP 3D lit textured quad green (0,220,60)");
      dev->LightEnable(0, FALSE);
   }

   /* ---- Test 3: Programmable SM 3.0 VS/PS + Depth + Alpha Blend + Alpha Test + Occlusion Query ---- */
   printf("\n=== Test 3: SM 3.0 Shaders + Depth + Blend + AlphaTest + Query ===\n");
   const char *vs3_src =
      "float4 cTint : register(c0);\n"
      "struct VSIn { float3 pos : POSITION; float2 uv : TEXCOORD0; };\n"
      "struct VSOut { float4 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
      "VSOut main(VSIn i) {\n"
      "  VSOut o;\n"
      "  o.pos = float4(i.pos, 1.0);\n"
      "  o.uv = i.uv;\n"
      "  o.col = cTint;\n"
      "  return o;\n"
      "}\n";
   const char *ps3_src =
      "sampler2D s0 : register(s0);\n"
      "float4 cScale : register(c0);\n"
      "struct PSIn { float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
      "float4 main(PSIn i) : COLOR0 {\n"
      "  float4 t = tex2D(s0, i.uv);\n"
      "  return t * i.col * cScale;\n"
      "}\n";

   ID3DBlob *vsb = CompileHlsl(vs3_src, "main", "vs_3_0");
   ID3DBlob *psb = CompileHlsl(ps3_src, "main", "ps_3_0");
   IDirect3DVertexShader9 *vs3 = nullptr;
   IDirect3DPixelShader9 *ps3 = nullptr;
   if (vsb) {
      hr = dev->CreateVertexShader(reinterpret_cast<const DWORD *>(vsb->GetBufferPointer()), &vs3);
      CHECK(SUCCEEDED(hr) && vs3 != nullptr, "CreateVertexShader(vs_3_0) hr=0x%08lx", (unsigned long)hr);
      vsb->Release();
   }
   if (psb) {
      hr = dev->CreatePixelShader(reinterpret_cast<const DWORD *>(psb->GetBufferPointer()), &ps3);
      CHECK(SUCCEEDED(hr) && ps3 != nullptr, "CreatePixelShader(ps_3_0) hr=0x%08lx", (unsigned long)hr);
      psb->Release();
   }

   if (vs3 && ps3 && tex) {
      struct VPosUv { float x, y, z, u, v; };
      D3DVERTEXELEMENT9 decl_elems[] = {
         { 0, 0,  D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
         { 0, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
         D3DDECL_END()
      };
      IDirect3DVertexDeclaration9 *vdecl = nullptr;
      dev->CreateVertexDeclaration(decl_elems, &vdecl);
      dev->SetVertexDeclaration(vdecl);
      dev->SetVertexShader(vs3);
      dev->SetPixelShader(ps3);
      dev->SetTexture(0, tex);

      /* Depth test: draw near quad at z=0.2 (cyan tint), then far quad at z=0.8 (red tint).
       * Near cyan must win! */
      dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_ARGB(255, 0, 0, 0), 1.0f, 0);
      dev->SetRenderState(D3DRS_ZENABLE, TRUE);
      dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
      dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
      dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
      dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);

      IDirect3DQuery9 *qOcc = nullptr;
      dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &qOcc);

      dev->BeginScene();
      if (qOcc) qOcc->Issue(D3DISSUE_BEGIN);

      float tint_near[4] = { 0.0f, 1.0f, 1.0f, 1.0f };
      float scale_one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
      dev->SetVertexShaderConstantF(0, tint_near, 1);
      dev->SetPixelShaderConstantF(0, scale_one, 1);
      VPosUv near_q[4] = {
         { -0.5f,  0.5f, 0.2f, 0.0f, 0.0f },
         {  0.5f,  0.5f, 0.2f, 1.0f, 0.0f },
         { -0.5f, -0.5f, 0.2f, 0.0f, 1.0f },
         {  0.5f, -0.5f, 0.2f, 1.0f, 1.0f },
      };
      dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, near_q, sizeof(VPosUv));

      /* Far quad behind it (should fail Z test) */
      float tint_far[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
      dev->SetVertexShaderConstantF(0, tint_far, 1);
      VPosUv far_q[4] = {
         { -0.5f,  0.5f, 0.8f, 0.0f, 0.0f },
         {  0.5f,  0.5f, 0.8f, 1.0f, 0.0f },
         { -0.5f, -0.5f, 0.8f, 0.0f, 1.0f },
         {  0.5f, -0.5f, 0.8f, 1.0f, 1.0f },
      };
      dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, far_q, sizeof(VPosUv));

      if (qOcc) qOcc->Issue(D3DISSUE_END);
      dev->EndScene();

      DWORD px_sm3 = 0;
      ReadPixel(dev, backbuf, 320, 240, &px_sm3);
      PrintPixel("sm3_depth_center(320,240)", px_sm3);
      /* tex(0,220,60) * tint(0,1,1) = (0, 220, 60) */
      CHECK(ColorNear(px_sm3, 0, 220, 60, 12), "SM 3.0 + Depth test near wins (0,220,60)");

      if (qOcc) {
         DWORD pixels = 0;
         while (qOcc->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH) == S_FALSE)
            Sleep(1);
         CHECK(pixels > 10000, "D3DQUERYTYPE_OCCLUSION pixels=%lu", (unsigned long)pixels);
         qOcc->Release();
      }

      /* Alpha test: draw with alpha=0.25 and ALPHAFUNC=GREATER, ALPHAREF=128 -> must discard! */
      dev->SetRenderState(D3DRS_ZENABLE, FALSE);
      dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
      dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
      dev->SetRenderState(D3DRS_ALPHAREF, 128);
      dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 10, 20, 30), 1.0f, 0);
      dev->BeginScene();
      float tint_lo[4] = { 1.0f, 1.0f, 1.0f, 0.25f };
      dev->SetVertexShaderConstantF(0, tint_lo, 1);
      dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, near_q, sizeof(VPosUv));
      dev->EndScene();
      DWORD px_at = 0;
      ReadPixel(dev, backbuf, 320, 240, &px_at);
      PrintPixel("sm3_alphatest_discard", px_at);
      CHECK(ColorNear(px_at, 10, 20, 30), "SM 3.0 AlphaTest discarded low-alpha quad");
      dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);

      /* ---- Test 4: SM 3.0 MRT (2 Render Targets) ---- */
      printf("\n=== Test 4: SM 3.0 MRT (2 Render Targets) ===\n");
      const char *ps_mrt_src =
         "struct PSOut { float4 c0 : COLOR0; float4 c1 : COLOR1; };\n"
         "PSOut main() {\n"
         "  PSOut o;\n"
         "  o.c0 = float4(0.0, 1.0, 1.0, 1.0);\n"
         "  o.c1 = float4(1.0, 0.0, 1.0, 1.0);\n"
         "  return o;\n"
         "}\n";
      ID3DBlob *pmrtb = CompileHlsl(ps_mrt_src, "main", "ps_3_0");
      IDirect3DPixelShader9 *ps_mrt = nullptr;
      if (pmrtb) {
         dev->CreatePixelShader(reinterpret_cast<const DWORD *>(pmrtb->GetBufferPointer()), &ps_mrt);
         pmrtb->Release();
      }
      IDirect3DSurface9 *rt0 = nullptr, *rt1 = nullptr;
      dev->CreateRenderTarget(128, 128, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt0, nullptr);
      dev->CreateRenderTarget(128, 128, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt1, nullptr);
      if (ps_mrt && rt0 && rt1) {
         dev->SetRenderTarget(0, rt0);
         dev->SetRenderTarget(1, rt1);
         dev->SetPixelShader(ps_mrt);
         dev->BeginScene();
         VPosUv full_q[4] = {
            { -1.0f,  1.0f, 0.5f, 0.0f, 0.0f },
            {  1.0f,  1.0f, 0.5f, 1.0f, 0.0f },
            { -1.0f, -1.0f, 0.5f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.5f, 1.0f, 1.0f },
         };
         dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, full_q, sizeof(VPosUv));
         dev->EndScene();

         DWORD p0 = 0, p1 = 0;
         ReadPixel(dev, rt0, 64, 64, &p0);
         ReadPixel(dev, rt1, 64, 64, &p1);
         PrintPixel("MRT RT0", p0);
         PrintPixel("MRT RT1", p1);
         CHECK(ColorNear(p0, 0, 255, 255), "MRT RT0 cyan (0,255,255)");
         CHECK(ColorNear(p1, 255, 0, 255), "MRT RT1 magenta (255,0,255)");

         dev->SetRenderTarget(1, nullptr);
         dev->SetRenderTarget(0, backbuf);
      }
      if (rt0) rt0->Release();
      if (rt1) rt1->Release();
      if (ps_mrt) ps_mrt->Release();
      if (vdecl) vdecl->Release();
   }

   /* ---- Test 5: Windowed Present (60 frames + optional visual hold) ---- */
   printf("\n=== Test 5: Windowed Present ===\n");
   dev->SetVertexShader(nullptr);
   dev->SetPixelShader(nullptr);
   dev->SetTexture(0, nullptr);
   dev->SetRenderState(D3DRS_LIGHTING, FALSE);
   dev->SetRenderState(D3DRS_ZENABLE, FALSE);
   dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
   dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
   dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
   dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

   LARGE_INTEGER freq, t0, t1;
   QueryPerformanceFrequency(&freq);
   QueryPerformanceCounter(&t0);
   const int NFRAMES = 60;
   HRESULT pres_hr = S_OK;
   for (int f = 0; f < NFRAMES; f++) {
      dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 24, 32, 48), 1.0f, 0);
      dev->BeginScene();
      /* 4 vivid colored quadrants + animated white triangle */
      auto drawRect = [&](float x0, float y0, float x1, float y1, DWORD col) {
         VtxXyzRhw q[4] = {
            { x0, y0, 0.5f, 1.0f, col },
            { x1, y0, 0.5f, 1.0f, col },
            { x0, y1, 0.5f, 1.0f, col },
            { x1, y1, 0.5f, 1.0f, col },
         };
         dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(VtxXyzRhw));
      };
      drawRect(0, 0, W * 0.5f, H * 0.5f, D3DCOLOR_ARGB(255, 220, 40, 40));
      drawRect(W * 0.5f, 0, (float)W, H * 0.5f, D3DCOLOR_ARGB(255, 40, 200, 60));
      drawRect(0, H * 0.5f, W * 0.5f, (float)H, D3DCOLOR_ARGB(255, 40, 100, 230));
      drawRect(W * 0.5f, H * 0.5f, (float)W, (float)H, D3DCOLOR_ARGB(255, 240, 200, 30));
      VtxXyzRhw wt[3] = {
         { W * 0.5f, 80.0f, 0.5f, 1.0f, D3DCOLOR_ARGB(255, 255, 255, 255) },
         { W * 0.5f + 160.0f, 380.0f, 0.5f, 1.0f, D3DCOLOR_ARGB(255, 255, 255, 255) },
         { W * 0.5f - 160.0f, 380.0f, 0.5f, 1.0f, D3DCOLOR_ARGB(255, 255, 255, 255) },
      };
      dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, wt, sizeof(VtxXyzRhw));
      dev->EndScene();
      pres_hr = dev->PresentEx(nullptr, nullptr, nullptr, nullptr, 0);
      if (FAILED(pres_hr))
         break;
      MSG msg;
      while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
         TranslateMessage(&msg);
         DispatchMessageA(&msg);
      }
   }
   QueryPerformanceCounter(&t1);
   double sec = double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);
   CHECK(SUCCEEDED(pres_hr), "PresentEx x%d hr=0x%08lx (%.1f fps)", NFRAMES,
         (unsigned long)pres_hr, sec > 0 ? NFRAMES / sec : 0.0);

   if (hold_ms > 0) {
      printf("  Holding window for %d ms...\n", hold_ms);
      fflush(stdout);
      DWORD end = GetTickCount() + (DWORD)hold_ms;
      while ((int)(end - GetTickCount()) > 0) {
         MSG msg;
         while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
         }
         Sleep(16);
      }
   }

   if (vs3) vs3->Release();
   if (ps3) ps3->Release();
   if (tex) tex->Release();
   if (backbuf) backbuf->Release();
   dev->Release();
   d3d9ex->Release();
   DestroyWindow(hwnd);

   TestDirectDraw();

   printf("\n=== SUMMARY: %d PASSED, %d FAILED ===\n", g_pass, g_fail);
   return g_fail == 0 ? 0 : 1;
}
