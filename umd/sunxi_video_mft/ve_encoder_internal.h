/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <windows.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <vfwmsgs.h>
#include <control.h>
#include <evcode.h>
#include <uuids.h>
#include "sunxi_ve_encoder.h"
#include "sunxi_video_mft.h"
#include "ve_nv12_input.h"
#include <cfgmgr32.h>
#include <new>
#include <memory>
#include <cmath>
#ifdef VE_ENCODER_DEFINE_GUIDS
#include <initguid.h>
#endif
#include "sunxi_cedar_ve_enc_ioctl.h"
#include "ve_enc_rate.h"

using Microsoft::WRL::ComPtr;
#define TRY(expr) do { const HRESULT check = (expr); if (FAILED(check)) return check; } while (0)
extern LONG objects;
static_assert(sizeof(SUNXI_VE_ENC_MAP_OUT)==40 && offsetof(SUNXI_VE_ENC_MAP_OUT,MappingId)==32,
              "VE2 mapping ABI");
static_assert(sizeof(SUNXI_VE_ENC_SUBMIT_IN)==24 && sizeof(SUNXI_VE_ENC_NV12_IN)==28,
              "VE2 submission ABI");

#ifndef SUNXI_MFT_ENABLE_AUTO_BIND_HINT
/* Experimental automatic MF_SA_D3D11_BINDFLAGS direct-texture handoff (not yet
 * board-verified); keep disabled by default while explicit direct mode stays on. */
#define SUNXI_MFT_ENABLE_AUTO_BIND_HINT 0
#endif

struct Guard {
    SRWLOCK *p;
    explicit Guard(SRWLOCK &lock) : p(&lock) { AcquireSRWLockExclusive(p); }
    ~Guard() { ReleaseSRWLockExclusive(p); }
};
struct Format {
    bool texture = false, hevc = false, cbr = false, scan = false;
    bool allowBinding = false;
    bool jpeg = false, vui = false, outputQueue = false;
    bool upload = false, timing = false, inplace = false;
    bool gopSet = false; // The application chose the key frame spacing.
    UINT32 quality = 80;
    UINT32 w = 0, h = 0, num = 30, den = 1, pitch = 0, profile = 66, bps = 0, gop = 1;
};

HRESULT Parse(IMFMediaType *type, bool output, Format *f);

// Both slots belong to the same device handle. An application may hold
// a sample past Flush, Shutdown or the lifetime of its transform.
struct Mapping {
    LONG refs=1;
    LONG pins[2]{}, readers[2]{};
    HANDLE handle=INVALID_HANDLE_VALUE;
    UINT32 jpegQuality=0; // Quality installed on the GPU stream, including across Flush.
    bool autoTexture=false;
    bool cbr=false; // Kernel rate state survives flush/drain on this handle.
    SUNXI_VE_ENC_MAP_OUT maps[2]{};
    UINT count=0;
    std::unique_ptr<BYTE[]> raw, coded;
    ULONG AddRef() { return InterlockedIncrement(&refs); }
    ULONG Release() {
        ULONG n=InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
    ~Mapping() {
        if (handle!=INVALID_HANDLE_VALUE) {
            DWORD got;
            if (count && !coded && maps[0].InputVa) DeviceIoControl(handle,IOCTL_SUNXI_VE_ENC_UNMAP,nullptr,0,nullptr,0,&got,nullptr);
            CloseHandle(handle);
        }
    }
};

class DmaBuffer final : public IMFMediaBuffer {
    LONG refs=1;
    ComPtr<Mapping> owner;
    unsigned index;
    BYTE *ptr;
    DWORD capacity;
    LONG length;
    bool readOnly;
public:
    DmaBuffer(Mapping *m, unsigned i, DWORD bytes, DWORD offset=0) :
        owner(m), index(i), ptr(reinterpret_cast<BYTE *>(static_cast<ULONG_PTR>(
            bytes ? m->maps[i].BitstreamVa + offset : m->maps[i].InputVa))),
        capacity(bytes ? bytes : m->maps[i].InputBytes), length(bytes), readOnly(bytes!=0)
    {
        InterlockedIncrement(&objects);
        InterlockedIncrement(readOnly ? &owner->readers[index] : &owner->pins[index]);
    }
    ~DmaBuffer()
    {
        InterlockedDecrement(readOnly ? &owner->readers[index] : &owner->pins[index]);
        owner.Reset();
        InterlockedDecrement(&objects);
    }
    STDMETHODIMP QueryInterface(REFIID iid,void **out) override {
        if (!out) return E_POINTER;
        *out=nullptr;
        if (iid!=IID_IUnknown && iid!=__uuidof(IMFMediaBuffer)) return E_NOINTERFACE;
        *out=static_cast<IMFMediaBuffer *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG n=InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
    STDMETHODIMP Lock(BYTE **data,DWORD *max,DWORD *bytes) override {
        if (!data) return E_POINTER;
        *data=ptr;
        if (max) *max=capacity;
        if (bytes) GetCurrentLength(bytes);
        return S_OK;
    }
    STDMETHODIMP Unlock() override { return S_OK; }
    STDMETHODIMP GetCurrentLength(DWORD *v) override {
        if (!v) return E_POINTER;
        *v=DWORD(InterlockedCompareExchange(&length,0,0));
        return S_OK;
    }
    STDMETHODIMP SetCurrentLength(DWORD v) override {
        if (v>capacity) return E_INVALIDARG;
        if (readOnly && v!=capacity) return E_ACCESSDENIED;
        InterlockedExchange(&length,LONG(v));
        return S_OK;
    }
    STDMETHODIMP GetMaxLength(DWORD *v) override {
        if (!v) return E_POINTER;
        *v=capacity;
        return S_OK;
    }
};

class Slot {
    ComPtr<Mapping> owner;
    ComPtr<IMFMediaBuffer> reservation, lookahead;
    unsigned index=0;
    SUNXI_VE_ENC_MAP_OUT map{};
    ComPtr<ID3D11Texture2D> staging;
    double debt = 0;
    ULONG qp = 26, position = 0;
    UINT32 activeBps=0, activeGop=0;
    bool bindUnavailable=false;
    bool intraOnly=false; // no memory for a 4K reference in this session
    // A released bank may rewind. While any reader holds it, even across
    // Flush, only append beyond the page following the last access unit.
    DWORD cursor[2]{}, streamOffset=0;
    bool Window(unsigned i, bool queued, DWORD &offset) const;
    static bool BoundTexture(IMFSample *sample, const Format &f, const Format &out);
    HRESULT Select(const Format &f, bool pair);
    HRESULT Open(const Format &f, bool pair);
    VeNv12Input Destination(const Format &f) const
    {
        return {reinterpret_cast<BYTE *>(static_cast<ULONG_PTR>(map.InputVa)),map.Stride,map.UvOffset,f.w,f.h};
    }
    HRESULT Texture(IMFDXGIBuffer *dx, IMFDXGIDeviceManager *mgr, const Format &f);
    HRESULT ReadTexture(ID3D11Device *device, ID3D11Texture2D *image, D3D11_TEXTURE2D_DESC desc,
                        UINT slice, const Format &f);
    HRESULT Load(IMFSample *s, IMFDXGIDeviceManager *mgr, const Format &f);

public:
    ~Slot() { Close(); }
    bool CanQueue() const
    {
        DWORD unused;
        return !owner || Window(0,true,unused) || Window(1,true,unused);
    }
    void Close();
    void ResetRate() { reservation.Reset(); lookahead.Reset(); position = 0; qp = 26; debt = 0; activeBps=activeGop=0; }
    HRESULT Acquire(const Format &f, IMFMediaBuffer **buffer, UINT *stride, UINT *uv);
    HRESULT Validate(IMFSample *s);

    // D3D11 video extensions carry a runtime-validated resource list.
    // No decoder pictures are submitted. The UMD waits on the producing
    // GPU fence and its kernel driver pins the selected layer for VE2.
    ComPtr<ID3D11VideoDecoder> bridge;
    HRESULT SubmitTexture(IMFSample *sample, IMFDXGIDeviceManager *mgr, const Format &f,
                          const SUNXI_VE_ENC_SUBMIT_IN &req, SUNXI_VE_ENC_NV12_OUT &reply);
    HRESULT Encode(IMFSample *input, IMFDXGIDeviceManager *mgr, Format f, const Format &out,
                   bool forceKey, IMFSample **result);
};
