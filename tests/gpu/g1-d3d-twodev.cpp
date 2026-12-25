/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d-twodev: surfaces that two devices of one process share.
 *
 * The devices of a process may be on different queues of the GPU, so what one
 * draws has to be ordered before what the other reads. One device writes a
 * colour into the shared surface behind a lot of other work and flushes; the
 * other copies the surface out and compares. Both directions, several
 * formats, with and without a keyed mutex, Direct3D 11 with Direct3D 11 and
 * Direct3D 9Ex with Direct3D 11.
 *
 * aarch64-w64-mingw32-clang++ -O2 -static g1-d3d-twodev.cpp -o g1-d3d-twodev.exe -ld3d11 -ldxgi -ld3d9 -luuid
 * Usage: g1-d3d-twodev [rounds]    exit code: number of failed cases
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>

static const UINT W = 1024, H = 768, BIG = 2048;
static int rounds = 60;

struct Dev {
   ID3D11Device *d = nullptr;
   ID3D11DeviceContext *c = nullptr;
   ID3D11Texture2D *big[2] = {};

   bool init()
   {
      D3D_FEATURE_LEVEL fl;
      if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &d, &fl, &c)))
         return false;
      D3D11_TEXTURE2D_DESC t = {};
      t.Width = t.Height = BIG;
      t.MipLevels = t.ArraySize = 1;
      t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      t.SampleDesc.Count = 1;
      t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      return SUCCEEDED(d->CreateTexture2D(&t, nullptr, &big[0])) &&
             SUCCEEDED(d->CreateTexture2D(&t, nullptr, &big[1]));
   }
   /* Several milliseconds of work in front of what follows. */
   void load()
   {
      for (int i = 0; i < 6; i++)
         c->CopyResource(big[i & 1], big[!(i & 1)]);
   }
};

struct Fmt {
   DXGI_FORMAT f;
   const char *name;
   UINT bytes;
};

/* The colour of round i, and the first bytes of a pixel of it. */
static void colour(int i, DXGI_FORMAT f, float c[4], BYTE px[16], UINT *n)
{
   const BYTE r = (BYTE)(i * 37 + 11), g = (BYTE)(i * 91 + 5), b = (BYTE)(i * 53 + 200);
   c[0] = r / 255.0f, c[1] = g / 255.0f, c[2] = b / 255.0f, c[3] = 1.0f;
   switch (f) {
   case DXGI_FORMAT_B8G8R8A8_UNORM: px[0] = b, px[1] = g, px[2] = r, px[3] = 255, *n = 4; break;
   case DXGI_FORMAT_R8G8B8A8_UNORM: px[0] = r, px[1] = g, px[2] = b, px[3] = 255, *n = 4; break;
   case DXGI_FORMAT_R8_UNORM: px[0] = r, *n = 1; break;
   case DXGI_FORMAT_A8_UNORM: c[3] = g / 255.0f, px[0] = g, *n = 1; break;
   case DXGI_FORMAT_R8G8_UNORM: px[0] = r, px[1] = g, *n = 2; break;
   case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
      memcpy(px, c, f == DXGI_FORMAT_R32_FLOAT ? 4 : 16), *n = f == DXGI_FORMAT_R32_FLOAT ? 4 : 16; break;
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   /* 0 and 1 are the same in sRGB */
      for (int k = 0; k < 4; k++) c[k] = (float)((i + k) & 1), px[k] = (i + k) & 1 ? 255 : 0;
      *n = 4; break;
   case DXGI_FORMAT_R11G11B10_FLOAT: {   /* 0.5 = exponent 14, 0.25 = 13 */
      const DWORD e = 14 - (i & 1), v = e << 6 | e << 17 | e << 27;
      c[0] = c[1] = c[2] = i & 1 ? 0.25f : 0.5f, memcpy(px, &v, 4), *n = 4; break;
   }
   default: { /* R16G16B16A16_FLOAT: 0.5, 0.25 or 0.125 by round, exact */
      static const WORD half[3] = {0x3800, 0x3400, 0x3000};
      static const float val[3] = {0.5f, 0.25f, 0.125f};
      for (int k = 0; k < 4; k++) {
         c[k] = val[(i + k) % 3];
         ((WORD *)px)[k] = half[(i + k) % 3];
      }
      *n = 8;
   }
   }
}

/* An unaligned rectangle that the CPU writes into tex, seen by the other device: the rectangle, and what is around it. */
static bool cpu_write_check(Dev &w, ID3D11Texture2D *dst, Dev &r, ID3D11Texture2D *src, ID3D11Texture2D *staging, UINT n)
{
   const D3D11_BOX box = {37, 21, 0, 37 + 101, 21 + 59, 1};
   const UINT pitch = 101 * n + 12;
   BYTE *data = (BYTE *)malloc((size_t)pitch * 59), *before = (BYTE *)malloc((size_t)110 * n * 63);
   for (UINT k = 0; k < pitch * 59; k++) data[k] = (BYTE)((k * 7 + k / pitch) & 0x3f);
   const D3D11_BOX around = {33, 19, 0, 33 + 110, 19 + 63, 1};
   bool ok = true;
   for (int pass = 0; ok && pass < 2; pass++) {
      r.c->CopySubresourceRegion(staging, 0, 5, 7, 0, src, 0, &around);
      D3D11_MAPPED_SUBRESOURCE m;
      if (FAILED(r.c->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { ok = false; break; }
      for (UINT y = 0; y < 63; y++) {
         const BYTE *p = (const BYTE *)m.pData + (size_t)(y + 7) * m.RowPitch + 5 * n;
         BYTE *old = before + (size_t)y * 110 * n;
         if (!pass) { memcpy(old, p, 110 * n); continue; }
         const bool in = y >= 2 && y < 61;
         if (in) memcpy(old + 4 * n, data + (size_t)(y - 2) * pitch, 101 * n);
         if (memcmp(old, p, 110 * n)) {
            UINT k = 0;
            while (old[k] == p[k]) k++;
            printf("   cpu write: row %u byte %u read %02x, want %02x\n", y, k, p[k], old[k]);
            ok = false;
            break;
         }
      }
      r.c->Unmap(staging, 0);
      if (!pass) { r.c->Flush(); w.c->UpdateSubresource(dst, 0, &box, data, pitch, 0); w.c->Flush(); }
   }
   free(data);
   free(before);
   return ok;
}

static bool read_check(Dev &v, ID3D11Texture2D *tex, ID3D11Texture2D *staging, const BYTE *px, UINT n)
{
   v.c->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, nullptr);
   D3D11_MAPPED_SUBRESOURCE m;
   if (FAILED(v.c->Map(staging, 0, D3D11_MAP_READ, 0, &m)))
      return false;
   bool ok = true;
   for (int k = 0; ok && k < 9; k++) {
      const UINT x = (k % 3) * (W - 1) / 2, y = (k / 3) * (H - 1) / 2;
      const BYTE *p = (const BYTE *)m.pData + (size_t)y * m.RowPitch + (size_t)x * n;
      for (UINT b = 0; b < n; b++)
         ok &= abs((int)p[b] - (int)px[b]) <= 1;
      static int shown;
      if (!ok && shown++ < 6) {
         printf("   at %u,%u read", x, y);
         for (UINT b = 0; b < n; b++) printf(" %02x", p[b]);
         printf(", want");
         for (UINT b = 0; b < n; b++) printf(" %02x", px[b]);
         printf("\n");
      }
   }
   v.c->Unmap(staging, 0);
   return ok;
}

static int d3d11_pair(Dev &a, Dev &b, const Fmt &f, bool keyed, UINT mips = 1)
{
   D3D11_TEXTURE2D_DESC t = {};
   t.Width = W, t.Height = H;
   t.MipLevels = mips, t.ArraySize = 1;
   t.Format = f.f;
   t.SampleDesc.Count = 1;
   t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   t.MiscFlags = keyed ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED;
   ID3D11Texture2D *ta = nullptr, *tb = nullptr, *sa = nullptr, *sb = nullptr;
   IDXGIResource *res = nullptr;
   HANDLE h = nullptr;
   ID3D11RenderTargetView *ra = nullptr, *rb = nullptr;
   HRESULT hr = a.d->CreateTexture2D(&t, nullptr, &ta);
   if (SUCCEEDED(hr)) hr = ta->QueryInterface(__uuidof(IDXGIResource), (void **)&res);
   if (SUCCEEDED(hr)) hr = res->GetSharedHandle(&h);
   if (SUCCEEDED(hr)) hr = b.d->OpenSharedResource(h, __uuidof(ID3D11Texture2D), (void **)&tb);
   if (SUCCEEDED(hr)) hr = a.d->CreateRenderTargetView(ta, nullptr, &ra);
   if (SUCCEEDED(hr)) hr = b.d->CreateRenderTargetView(tb, nullptr, &rb);
   D3D11_TEXTURE2D_DESC s = t;
   s.MipLevels = 1, s.BindFlags = 0, s.MiscFlags = 0, s.Usage = D3D11_USAGE_STAGING, s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   if (SUCCEEDED(hr)) hr = a.d->CreateTexture2D(&s, nullptr, &sa);
   if (SUCCEEDED(hr)) hr = b.d->CreateTexture2D(&s, nullptr, &sb);
   IDXGIKeyedMutex *ma = nullptr, *mb = nullptr;
   if (SUCCEEDED(hr) && keyed) hr = ta->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&ma);
   if (SUCCEEDED(hr) && keyed) hr = tb->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&mb);
   int bad[2] = {0, 0}, cpu[2] = {0, 0};
   const DWORD start = GetTickCount();
   for (int i = 0; SUCCEEDED(hr) && i < rounds; i++) {
      float c[4];
      BYTE px[16];
      UINT n;
      const bool back = i & 1;   /* the device that opened the surface writes */
      Dev &w = back ? b : a, &r = back ? a : b;
      IDXGIKeyedMutex *mw = back ? mb : ma, *mr = back ? ma : mb;
      colour(i, f.f, c, px, &n);
      if (mw && mw->AcquireSync(0, 2000) != S_OK) { bad[back]++; continue; }
      w.load();
      w.c->ClearRenderTargetView(back ? rb : ra, c);
      if (mw) mw->ReleaseSync(0); else w.c->Flush();
      if (mr && mr->AcquireSync(0, 2000) != S_OK) { bad[back]++; continue; }
      bad[back] += !read_check(r, back ? ta : tb, back ? sa : sb, px, n);
      if (mr) mr->ReleaseSync(0);
      if (!keyed) cpu[back] += !cpu_write_check(w, back ? tb : ta, r, back ? ta : tb, back ? sa : sb, n);
   }
   const bool ok = SUCCEEDED(hr) && !bad[0] && !bad[1] && !cpu[0] && !cpu[1];
   printf("%5lu ms D3D11 <-> D3D11 %-8s mips %u %-6s: %s (hr 0x%08lx, creator writes: %d wrong, opener writes: %d wrong, CPU writes: %d and %d wrong)\n", GetTickCount() - start, f.name, mips,
          keyed ? "keyed" : "flush", ok ? "PASS" : "FAIL", (unsigned long)hr, bad[0], bad[1], cpu[0], cpu[1]);
   fflush(stdout);
   IUnknown *all[] = {ma, mb, ra, rb, sa, sb, res, tb, ta};
   for (IUnknown *u : all) if (u) u->Release();
   return !ok;
}

static int d3d9_pair(Dev &a)
{
   IDirect3D9Ex *d3d = nullptr;
   IDirect3DDevice9Ex *dev = nullptr;
   HWND wnd = CreateWindowExA(0, "STATIC", "twodev", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
   D3DPRESENT_PARAMETERS pp = {};
   pp.Windowed = TRUE, pp.SwapEffect = D3DSWAPEFFECT_DISCARD, pp.BackBufferFormat = D3DFMT_X8R8G8B8;
   pp.BackBufferWidth = pp.BackBufferHeight = 64, pp.hDeviceWindow = wnd;
   HRESULT hr = Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d);
   if (SUCCEEDED(hr))
      hr = d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                               &pp, nullptr, &dev);
   IDirect3DTexture9 *t9 = nullptr;
   IDirect3DSurface9 *s9 = nullptr, *big[2] = {}, *sys = nullptr;
   IDirect3DQuery9 *q = nullptr;
   ID3D11Texture2D *t11 = nullptr, *staging = nullptr;
   ID3D11RenderTargetView *rtv = nullptr;
   HANDLE h = nullptr;
   if (SUCCEEDED(hr)) hr = dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t9, &h);
   if (SUCCEEDED(hr)) hr = t9->GetSurfaceLevel(0, &s9);
   for (int k = 0; SUCCEEDED(hr) && k < 2; k++)
      hr = dev->CreateRenderTarget(BIG, BIG, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &big[k], nullptr);
   if (SUCCEEDED(hr)) hr = dev->CreateOffscreenPlainSurface(W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
   if (SUCCEEDED(hr)) hr = dev->CreateQuery(D3DQUERYTYPE_EVENT, &q);
   if (SUCCEEDED(hr)) hr = a.d->OpenSharedResource(h, __uuidof(ID3D11Texture2D), (void **)&t11);
   if (SUCCEEDED(hr)) hr = a.d->CreateRenderTargetView(t11, nullptr, &rtv);
   D3D11_TEXTURE2D_DESC s = {};
   s.Width = W, s.Height = H, s.MipLevels = s.ArraySize = 1, s.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
   s.SampleDesc.Count = 1, s.Usage = D3D11_USAGE_STAGING, s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   if (SUCCEEDED(hr)) hr = a.d->CreateTexture2D(&s, nullptr, &staging);
   int bad[2] = {0, 0};
   const DWORD start = GetTickCount();
   for (int i = 0; SUCCEEDED(hr) && i < rounds; i++) {
      float c[4];
      BYTE px[16];
      UINT n;
      colour(i, DXGI_FORMAT_B8G8R8A8_UNORM, c, px, &n);
      if (!(i & 1)) {
         for (int k = 0; k < 6; k++)
            dev->StretchRect(big[!(k & 1)], nullptr, big[k & 1], nullptr, D3DTEXF_NONE);
         dev->ColorFill(s9, nullptr, D3DCOLOR_ARGB(px[3], px[2], px[1], px[0]));
         q->Issue(D3DISSUE_END);
         q->GetData(nullptr, 0, D3DGETDATA_FLUSH);
         bad[0] += !read_check(a, t11, staging, px, 4);
      } else {
         a.load();
         a.c->ClearRenderTargetView(rtv, c);
         a.c->Flush();
         D3DLOCKED_RECT lr;
         if (FAILED(dev->GetRenderTargetData(s9, sys)) || FAILED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            bad[1]++;
            continue;
         }
         const BYTE *p = (const BYTE *)lr.pBits + (size_t)(H / 2) * lr.Pitch + W / 2 * 4;
         bool ok = true;
         for (int b = 0; b < 4; b++)
            ok &= abs((int)p[b] - (int)px[b]) <= 1;
         bad[1] += !ok;
         sys->UnlockRect();
      }
   }
   const bool ok = SUCCEEDED(hr) && !bad[0] && !bad[1];
   printf("%5lu ms D3D9Ex <-> D3D11 BGRA8   flush : %s (hr 0x%08lx, D3D9 writes: %d wrong, D3D11 writes: %d wrong)\n",
          GetTickCount() - start, ok ? "PASS" : "FAIL", (unsigned long)hr, bad[0], bad[1]);
   IUnknown *all[] = {rtv, staging, t11, q, sys, big[0], big[1], s9, t9, dev, d3d};
   for (IUnknown *u : all) if (u) u->Release();
   if (wnd) DestroyWindow(wnd);
   return !ok;
}

int main(int argc, char **argv)
{
   if (argc > 1) rounds = atoi(argv[1]);
   Dev a, b;
   if (!a.init() || !b.init()) {
      printf("no device\n");
      return 100;
   }
   static const Fmt formats[] = {
      {DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8", 4}, {DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8", 4},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, "RGBA16F", 8}, {DXGI_FORMAT_R8_UNORM, "R8", 1}, {DXGI_FORMAT_A8_UNORM, "A8", 1},
      {DXGI_FORMAT_R8G8_UNORM, "RG8", 2}, {DXGI_FORMAT_R32G32B32A32_FLOAT, "RGBA32F", 16}, {DXGI_FORMAT_R32_FLOAT, "R32F", 4},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "SRGB8", 4}, {DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10", 4},
   };
   int failed = 0;
   for (const Fmt &f : formats)
      for (int keyed = 0; keyed < 2; keyed++)
         failed += d3d11_pair(a, b, f, keyed != 0);
   failed += d3d9_pair(b);
   failed += d3d9_pair(a);
   printf("%s\n", failed ? "FAILED" : "ALL PASS");
   return failed;
}
