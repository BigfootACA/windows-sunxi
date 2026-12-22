// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <mfapi.h>
#include <mferror.h>
#include <wrl/client.h>

// The media type specifies the source pitch. The encoder may pad the
// destination luma plane vertically and both planes horizontally.
struct VeNv12Input {
    BYTE *dst;
    UINT stride, uv, width, height;

    HRESULT Copy(const BYTE *src, size_t bytes, UINT pitch, UINT rows) const
    {
        if (!src || pitch < width || rows < height || UINT64(pitch) * (UINT64(rows) + height/2) > bytes)
            return MF_E_BUFFERTOOSMALL;
        for (UINT i = 0; i < 2; ++i) {
            const BYTE *p = src + (i ? size_t(pitch)*rows : 0);
            BYTE *q = dst + (i ? uv : 0);
            if (pitch == width && stride == width) memcpy(q, p, size_t(width)*(height >> i));
            else for (UINT y = 0; y < (height >> i); ++y) memcpy(q + size_t(y)*stride, p + size_t(y)*pitch, width);
        }
        return S_OK;
    }

    // A fragment can end inside a row, its padding, or a UV pair. Never
    // flatten the sample, which would replace the caller's buffers.
    HRESULT Load(IMFSample *sample, UINT pitch) const
    {
        if (pitch < width) return MF_E_INVALIDMEDIATYPE;
        DWORD count = 0;
        HRESULT hr = sample->GetBufferCount(&count);
        if (FAILED(hr)) return hr;
        const size_t luma = size_t(pitch)*height;
        const size_t total = luma + luma/2;
        size_t pos = 0;
        for (DWORD i = 0; i < count && pos < total; ++i) {
            Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
            hr = sample->GetBufferByIndex(i,&buffer);
            if (FAILED(hr)) return hr;
            BYTE *p = nullptr;
            DWORD bytes = 0;
            hr = buffer->Lock(&p,nullptr,&bytes);
            if (FAILED(hr)) return hr;
            if (!p && bytes) hr = E_UNEXPECTED;
            else if (count == 1) hr = Copy(p,bytes,pitch,height);
            else while (bytes && pos < total) {
                const bool chroma = pos >= luma;
                const size_t offset = chroma ? pos - luma : pos;
                BYTE *plane = dst + (chroma ? uv : 0);
                size_t take = 0;
                if (pitch == width && stride == width) {
                    const size_t left = (chroma ? total : luma) - pos;
                    take = bytes < left ? bytes : left;
                    memcpy(plane + offset,p,take);
                } else {
                    const size_t x = offset % pitch;
                    take = bytes < pitch - x ? bytes : pitch - x;
                    if (x < width)
                        memcpy(plane + offset / pitch * stride + x,p,take < width-x ? take : width-x);
                }
                pos += take;
                p += take;
                bytes -= DWORD(take);
            }
            const HRESULT unlocked = buffer->Unlock();
            if (FAILED(hr)) return hr;
            if (FAILED(unlocked)) return unlocked;
            if (count == 1) return S_OK;
        }
        return pos == total ? S_OK : MF_E_BUFFERTOOSMALL;
    }
};
