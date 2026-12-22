// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * sunxi_h264_mft.dll: the COM object around h264_mft_core.
 *
 * A synchronous IMFTransform (no MF_TRANSFORM_ASYNC), one input stream
 * (MFVideoFormat_H264 / MFVideoFormat_H264_ES, Annex B), one output stream
 * (MFVideoFormat_NV12 in caller-allocated system-memory samples). One lock
 * guards everything. The video engine is opened at the first input sample
 * (h264_mft_core), so enumerating or creating the transform does not take
 * the device; it is closed at NOTIFY_END_STREAMING and when the object
 * goes away.
 *
 * Logging: ETW string events of the project's provider, "sunxi_h264_mft:"
 * first; nothing on stdout, stderr or OutputDebugString.
 *
 * Seam for a D3D11 / DXVA path: MFT_MESSAGE_SET_D3D_MANAGER is answered
 * E_NOTIMPL and MF_SA_D3D11_AWARE is FALSE. A D3D11 path would keep this
 * object and the core's front half (parsing, timestamps, back-pressure,
 * format changes) and replace the back end's read_frame copy with output
 * samples that wrap decoded surfaces; see README.md, "Later: D3D11".
 */
#include <windows.h>
#include <evntprov.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "sunxi_h264_mft.h"
#include "h264_mft_core.h"

/* ---- module ------------------------------------------------------------------------ */

static HMODULE g_module;
static volatile LONG g_objects, g_locks;

/* ---- ETW ------------------------------------------------------------------------------- */

static INIT_ONCE g_etwOnce = INIT_ONCE_STATIC_INIT;
static REGHANDLE g_etw;

static BOOL CALLBACK EtwInit(PINIT_ONCE, PVOID, PVOID *)
{
    if (EventRegister(&SUNXI_ETW_PROVIDER, nullptr, nullptr, &g_etw) != ERROR_SUCCESS) g_etw = 0;
    return TRUE;
}

static void EtwLine(const char *text)
{
    InitOnceExecuteOnce(&g_etwOnce, EtwInit, nullptr, nullptr);
    if (!g_etw) return;
    WCHAR w[600];
    int n = _snwprintf(w, 600, L"sunxi_h264_mft: %hs", text);
    if (n < 0) w[599] = 0;
    EventWriteString(g_etw, 4 /* informational */, 0, w);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
static void Log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    EtwLine(line);
}

static void CoreLog(void *ctx, const char *line)
{
    Log("[%p] %s", ctx, line);
}

/* ---- helpers --------------------------------------------------------------------------- */

template <class T> static void SafeRelease(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static UINT64 Pack(UINT32 hi, UINT32 lo) { return ((UINT64)hi << 32) | lo; }

static HRESULT StatusToHr(int rc)
{
    switch (rc) {
    case H264_MFT_OK: return S_OK;
    case H264_MFT_NOT_ACCEPTING: return MF_E_NOTACCEPTING;
    case H264_MFT_NEED_MORE_INPUT: return MF_E_TRANSFORM_NEED_MORE_INPUT;
    case H264_MFT_FORMAT_CHANGED: return MF_E_TRANSFORM_STREAM_CHANGE;
    case H264_MFT_ERR_INVALID_ARG: return E_INVALIDARG;
    case H264_MFT_ERR_NO_MEMORY: return E_OUTOFMEMORY;
    case H264_MFT_ERR_UNSUPPORTED: return MF_E_UNSUPPORTED_FORMAT;
    case H264_MFT_ERR_BUSY: return HRESULT_FROM_WIN32(ERROR_BUSY);
    case H264_MFT_ERR_ACCESS_DENIED: return E_ACCESSDENIED;
    case H264_MFT_ERR_BUFFER_TOO_SMALL: return MF_E_BUFFERTOOSMALL;
    case H264_MFT_ERR_DEVICE:
    default: return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_AVAILABLE);
    }
}

/* H.264 VUI codes (E.2.1) to Media Foundation's; 0 = leave the attribute out */
static UINT32 MapPrimaries(uint32_t v)
{
    switch (v) {
    case 1: return MFVideoPrimaries_BT709;
    case 4: return MFVideoPrimaries_BT470_2_SysM;
    case 5: return MFVideoPrimaries_BT470_2_SysBG;
    case 6: return MFVideoPrimaries_SMPTE170M;
    case 7: return MFVideoPrimaries_SMPTE240M;
    case 9: return MFVideoPrimaries_BT2020;
    case 10: return MFVideoPrimaries_XYZ;
    case 11: return MFVideoPrimaries_DCI_P3;
    default: return 0;
    }
}

static UINT32 MapTransfer(uint32_t v)
{
    switch (v) {
    case 1: case 6: case 14: case 15: return MFVideoTransFunc_709;
    case 4: return MFVideoTransFunc_22;
    case 5: return MFVideoTransFunc_28;
    case 7: return MFVideoTransFunc_240M;
    case 8: return MFVideoTransFunc_10;
    case 9: return MFVideoTransFunc_Log_100;
    case 10: return MFVideoTransFunc_Log_316;
    case 13: return MFVideoTransFunc_sRGB;
    case 16: return MFVideoTransFunc_2084;
    case 18: return MFVideoTransFunc_HLG;
    default: return 0;
    }
}

static UINT32 MapMatrix(uint32_t v)
{
    switch (v) {
    case 1: return MFVideoTransferMatrix_BT709;
    case 5: case 6: return MFVideoTransferMatrix_BT601;
    case 7: return MFVideoTransferMatrix_SMPTE240M;
    case 9: case 10: return MFVideoTransferMatrix_BT2020_10;
    default: return 0;
    }
}

static bool IsAnnexB(const UINT8 *p, UINT32 n)
{
    return (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 1) || (n >= 5 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1);
}

/* ---- the transform ----------------------------------------------------------------------- */

class SunxiH264Mft final : public IMFTransform {
public:
    SunxiH264Mft() { InterlockedIncrement(&g_objects); InitializeCriticalSection(&m_cs); }

    /* the process heap, so that the DLL needs no C++ runtime */
    static void *operator new(size_t n) noexcept { return HeapAlloc(GetProcessHeap(), 0, n); }
    static void operator delete(void *p) noexcept { HeapFree(GetProcessHeap(), 0, p); }

    HRESULT Init()
    {
        HRESULT hr = MFCreateAttributes(&m_attrs, 4);
        if (FAILED(hr)) return hr;
        m_attrs->SetUINT32(MF_SA_D3D_AWARE, FALSE);
        m_attrs->SetUINT32(MF_SA_D3D11_AWARE, FALSE);      /* seam: TRUE once a D3D11 output path exists */
        m_attrs->SetUINT32(MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
        m_attrs->SetString(MFT_FRIENDLY_NAME_Attribute, SUNXI_H264_MFT_NAME);
        /* so that a client holding the IMFTransform (IMFSourceReaderEx::GetTransformForStream) can tell which it is */
        m_attrs->SetGUID(MFT_TRANSFORM_CLSID_Attribute, CLSID_SunxiH264DecoderMFT);
        ve_backend *be = nullptr;
        if (ve_backend_ioctl_create(0xFFFFFFFFu /* keep the driver's quirks */, &be) != VE_BACKEND_OK) return E_OUTOFMEMORY;
        if (h264_mft_core_create(be, &m_core) != H264_MFT_OK) {
            ve_backend_destroy(be);
            return E_OUTOFMEMORY;
        }
        h264_mft_core_set_log(m_core, CoreLog, this);
        Log("[%p] created (synchronous, system-memory NV12)", (void *)this);
        return S_OK;
    }

    /* IUnknown */
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFTransform)) {
            *ppv = static_cast<IMFTransform *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const LONG n = InterlockedDecrement(&m_refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    /* IMFTransform: streams */
    STDMETHODIMP GetStreamLimits(DWORD *inMin, DWORD *inMax, DWORD *outMin, DWORD *outMax) override
    {
        if (!inMin || !inMax || !outMin || !outMax) return E_POINTER;
        *inMin = *inMax = *outMin = *outMax = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamCount(DWORD *in, DWORD *out) override
    {
        if (!in || !out) return E_POINTER;
        *in = *out = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override { return E_NOTIMPL; }

    STDMETHODIMP GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO *info) override
    {
        if (!info) return E_POINTER;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        memset(info, 0, sizeof(*info));
        info->dwFlags = MFT_INPUT_STREAM_DOES_NOT_ADDREF;  /* the data is copied in ProcessInput */
        return S_OK;
    }

    STDMETHODIMP GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO *info) override
    {
        if (!info) return E_POINTER;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        Lock l(this);
        memset(info, 0, sizeof(*info));
        info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                        MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE;
        h264_mft_format f;
        h264_mft_core_get_format(m_core, &f);
        info->cbSize = OutputStride(f) * f.height * 3u / 2u;
        return S_OK;
    }

    STDMETHODIMP GetAttributes(IMFAttributes **attrs) override
    {
        if (!attrs) return E_POINTER;
        *attrs = m_attrs;
        m_attrs->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetInputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP GetOutputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }

    /* IMFTransform: types */
    STDMETHODIMP GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **type) override
    {
        if (!type) return E_POINTER;
        *type = nullptr;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (index > 1) return MF_E_NO_MORE_TYPES;
        IMFMediaType *t = nullptr;
        HRESULT hr = MFCreateMediaType(&t);
        if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, index == 0 ? MFVideoFormat_H264 : MFVideoFormat_H264_ES);
        if (FAILED(hr)) {
            SafeRelease(t);
            return hr;
        }
        *type = t;
        return S_OK;
    }

    STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **type) override
    {
        if (!type) return E_POINTER;
        *type = nullptr;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        Lock l(this);
        if (!m_in) return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (index > 0) return MF_E_NO_MORE_TYPES;
        return MakeOutputType(type);
    }

    STDMETHODIMP SetInputType(DWORD id, IMFMediaType *type, DWORD flags) override
    {
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~(DWORD)MFT_SET_TYPE_TEST_ONLY) return E_INVALIDARG;
        Lock l(this);
        if (!type) {
            if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
            SafeRelease(m_in);
            SafeRelease(m_out);
            h264_mft_core_set_input_hint(m_core, 0, 0, 0, 0, nullptr, 0);
            return S_OK;
        }
        GUID major = GUID_NULL, sub = GUID_NULL;
        if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video)) {
            return MF_E_INVALIDMEDIATYPE;
        }
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &sub)) ||
            !(IsEqualGUID(sub, MFVideoFormat_H264) || IsEqualGUID(sub, MFVideoFormat_H264_ES))) {
            return MF_E_INVALIDMEDIATYPE;
        }
        UINT64 size = 0;
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(type->GetUINT64(MF_MT_FRAME_SIZE, &size))) {
            w = (UINT32)(size >> 32);
            h = (UINT32)size;
            if (w > 4096 || h > 4096) return MF_E_INVALIDMEDIATYPE;     /* 256 macroblocks, 4096 lines */
        }
        if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
        if (h264_mft_core_output_pending(m_core)) return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;

        UINT64 rate = 0;
        UINT32 fpsNum = 0, fpsDen = 0;
        if (SUCCEEDED(type->GetUINT64(MF_MT_FRAME_RATE, &rate))) {
            fpsNum = (UINT32)(rate >> 32);
            fpsDen = (UINT32)rate;
        }
        /* parameter sets: MF_MT_MPEG_SEQUENCE_HEADER, else MF_MT_USER_DATA, if Annex B */
        UINT8 *blob = nullptr;
        UINT32 blobBytes = 0;
        const char *from = "none";
        if (SUCCEEDED(type->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &blob, &blobBytes))) {
            from = "MF_MT_MPEG_SEQUENCE_HEADER";
            if (!IsAnnexB(blob, blobBytes)) {
                Log("[%p] MF_MT_MPEG_SEQUENCE_HEADER of %u bytes is not Annex B: ignored", (void *)this, blobBytes);
                CoTaskMemFree(blob);
                blob = nullptr;
                blobBytes = 0;
                from = "none";
            }
        }
        if (!blob && SUCCEEDED(type->GetAllocatedBlob(MF_MT_USER_DATA, &blob, &blobBytes))) {
            from = "MF_MT_USER_DATA";
            if (!IsAnnexB(blob, blobBytes)) {
                CoTaskMemFree(blob);
                blob = nullptr;
                blobBytes = 0;
                from = "none";
            }
        }
        IMFMediaType *copy = nullptr;
        HRESULT hr = MFCreateMediaType(&copy);
        if (SUCCEEDED(hr)) hr = type->CopyAllItems(copy);
        if (SUCCEEDED(hr) && h264_mft_core_set_input_hint(m_core, w, h, fpsNum, fpsDen, blob, blobBytes) != H264_MFT_OK) {
            hr = E_OUTOFMEMORY;
        }
        if (blob) CoTaskMemFree(blob);
        if (FAILED(hr)) {
            SafeRelease(copy);
            return hr;
        }
        SafeRelease(m_in);
        m_in = copy;
        UINT32 naluSet = 0;
        m_samplePerPicture = SUCCEEDED(type->GetUINT32(SUNXI_MF_NALU_LENGTH_SET, &naluSet)) && naluSet;
        m_naluMismatchLogged = false;
        if (m_out && !OutputTypeFits(m_out)) SafeRelease(m_out);
        Log("[%p] input type %s %ux%u, %u/%u fps, parameter sets from %s (%u bytes)%s", (void *)this,
            IsEqualGUID(sub, MFVideoFormat_H264) ? "H264" : "H264_ES", w, h, fpsNum, fpsDen, from, blobBytes,
            m_samplePerPicture ? ", MF_NALU_LENGTH_SET: a picture per sample" : "");
        return S_OK;
    }

    STDMETHODIMP SetOutputType(DWORD id, IMFMediaType *type, DWORD flags) override
    {
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~(DWORD)MFT_SET_TYPE_TEST_ONLY) return E_INVALIDARG;
        Lock l(this);
        if (!type) {
            if (!(flags & MFT_SET_TYPE_TEST_ONLY)) SafeRelease(m_out);
            return S_OK;
        }
        if (!m_in) return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (!OutputTypeFits(type)) return MF_E_INVALIDMEDIATYPE;
        if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
        IMFMediaType *copy = nullptr;
        HRESULT hr = MFCreateMediaType(&copy);
        if (SUCCEEDED(hr)) hr = type->CopyAllItems(copy);
        if (FAILED(hr)) {
            SafeRelease(copy);
            return hr;
        }
        SafeRelease(m_out);
        m_out = copy;
        UINT32 stride = 0;
        m_typeStride = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) ? stride : 0;
        h264_mft_format f;
        h264_mft_core_get_format(m_core, &f);
        Log("[%p] output type NV12 %ux%u, stride %u", (void *)this, f.width, f.height, OutputStride(f));
        return S_OK;
    }

    STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType **type) override
    {
        if (!type) return E_POINTER;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        Lock l(this);
        return CopyType(m_in, type);
    }
    STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType **type) override
    {
        if (!type) return E_POINTER;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        Lock l(this);
        return CopyType(m_out, type);
    }

    STDMETHODIMP GetInputStatus(DWORD id, DWORD *flags) override
    {
        if (!flags) return E_POINTER;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        Lock l(this);
        if (!m_in) return MF_E_TRANSFORM_TYPE_NOT_SET;
        *flags = h264_mft_core_accepting(m_core) ? MFT_INPUT_STATUS_ACCEPT_DATA : 0;
        return S_OK;
    }
    STDMETHODIMP GetOutputStatus(DWORD *flags) override
    {
        if (!flags) return E_POINTER;
        Lock l(this);
        if (!m_in || !m_out) return MF_E_TRANSFORM_TYPE_NOT_SET;
        *flags = h264_mft_core_output_pending(m_core) ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        return S_OK;
    }
    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }

    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE msg, ULONG_PTR param) override
    {
        Lock l(this);
        switch (msg) {
        case MFT_MESSAGE_COMMAND_FLUSH:
            h264_mft_core_flush(m_core);
            return S_OK;
        case MFT_MESSAGE_COMMAND_DRAIN:
            h264_mft_core_drain(m_core);       /* a sticky error comes back from ProcessOutput */
            return S_OK;
        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
            return S_OK;                        /* the device is opened by the first sample */
        case MFT_MESSAGE_NOTIFY_END_STREAMING:
        case MFT_MESSAGE_NOTIFY_RELEASE_RESOURCES:
            LogStats("end of streaming");
            h264_mft_core_end_streaming(m_core);
            return S_OK;
        case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
        case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
        case MFT_MESSAGE_NOTIFY_REACQUIRE_RESOURCES:
            return S_OK;
        case MFT_MESSAGE_SET_D3D_MANAGER:
            /*
             * Seam: a D3D11 path takes the IMFDXGIDeviceManager here, sets
             * MF_SA_D3D11_AWARE TRUE and hands out samples on D3D11 textures.
             * Until then the topology falls back to system memory.
             */
            return param ? E_NOTIMPL : S_OK;
        default:
            return S_OK;
        }
    }

    STDMETHODIMP ProcessInput(DWORD id, IMFSample *sample, DWORD flags) override
    {
        if (!sample) return E_POINTER;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (flags != 0) return E_INVALIDARG;
        Lock l(this);
        if (!m_in) return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (!h264_mft_core_accepting(m_core)) return MF_E_NOTACCEPTING;

        LONGLONG t = 0;
        const int64_t pts = SUCCEEDED(sample->GetSampleTime(&t)) ? (int64_t)t : H264_MFT_TIME_NONE;
        const int64_t dur = SUCCEEDED(sample->GetSampleDuration(&t)) ? (int64_t)t : H264_MFT_TIME_NONE;
        UINT32 disc = 0;
        if (FAILED(sample->GetUINT32(MFSampleExtension_Discontinuity, &disc))) disc = 0;

        /* several buffers: one contiguous copy (made by Media Foundation) */
        DWORD buffers = 0;
        IMFMediaBuffer *mb = nullptr;
        HRESULT hr = sample->GetBufferCount(&buffers);
        if (SUCCEEDED(hr)) hr = buffers == 1 ? sample->GetBufferByIndex(0, &mb) : sample->ConvertToContiguousBuffer(&mb);
        if (FAILED(hr)) return hr;
        BYTE *p = nullptr;
        DWORD len = 0;
        hr = mb->Lock(&p, nullptr, &len);
        if (FAILED(hr)) {
            SafeRelease(mb);
            return hr;
        }
        if (m_samplePerPicture && !m_naluMismatchLogged) CheckNaluLengths(sample, len);
        const int rc = h264_mft_core_process_input(m_core, p, len, pts, dur, disc != 0, m_samplePerPicture ? 1 : 0);
        mb->Unlock();
        SafeRelease(mb);
        if (rc < 0) {
            const HRESULT e = StatusToHr(rc);
            if (m_lastInputError != rc) {
                Log("[%p] ProcessInput: 0x%08lx (%s): %s", (void *)this, (unsigned long)e, h264_mft_status_text(rc),
                    h264_mft_core_error_text(m_core));
            }
            m_lastInputError = rc;
            return e;
        }
        m_lastInputError = 0;
        return StatusToHr(rc);
    }

    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) override
    {
        if (!out || !status) return E_POINTER;
        if (count != 1) return E_INVALIDARG;
        Lock l(this);
        *status = 0;
        out[0].dwStatus = 0;
        out[0].pEvents = nullptr;
        if (!m_in) return MF_E_TRANSFORM_TYPE_NOT_SET;

        int rc = h264_mft_core_prepare_output(m_core);
        if (rc == H264_MFT_FORMAT_CHANGED) {
            /* the type is cleared; GetOutputAvailableType offers the new one; this picture comes after SetOutputType */
            SafeRelease(m_out);
            out[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            h264_mft_format f;
            h264_mft_core_get_format(m_core, &f);
            Log("[%p] stream change: %ux%u", (void *)this, f.width, f.height);
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }
        if (rc != H264_MFT_OK) {
            if (rc < 0) {
                Log("[%p] ProcessOutput: %s: %s", (void *)this, h264_mft_status_text(rc), h264_mft_core_error_text(m_core));
            }
            return StatusToHr(rc);
        }
        if (!m_out) return MF_E_TRANSFORM_TYPE_NOT_SET;

        IMFSample *sample = out[0].pSample;
        h264_mft_frame fr;
        if (!sample) {
            if (!(flags & MFT_PROCESS_OUTPUT_DISCARD_WHEN_NO_BUFFER)) return E_INVALIDARG;
            rc = h264_mft_core_process_output(m_core, nullptr, 0, 0, &fr);
            return rc == H264_MFT_OK ? S_OK : StatusToHr(rc);
        }
        h264_mft_format f;
        h264_mft_core_get_format(m_core, &f);
        IMFMediaBuffer *mb = nullptr;
        HRESULT hr = sample->GetBufferByIndex(0, &mb);
        if (FAILED(hr)) return hr;

        /* 2D buffers: their own pitch; plain buffers: the type's stride */
        IMF2DBuffer2 *b2 = nullptr;
        IMF2DBuffer *b1 = nullptr;
        BYTE *dst = nullptr;
        LONG pitch = 0;
        DWORD bytes = 0, cur = 0;
        bool locked2d = false;
        if (SUCCEEDED(mb->QueryInterface(IID_IMF2DBuffer2, (void **)&b2))) {
            BYTE *start = nullptr;
            hr = b2->Lock2DSize(MF2DBuffer_LockFlags_Write, &dst, &pitch, &start, &bytes);
            if (SUCCEEDED(hr)) {
                locked2d = true;
                bytes -= (DWORD)(dst - start);
            }
        } else if (SUCCEEDED(mb->QueryInterface(IID_IMF2DBuffer, (void **)&b1))) {
            hr = b1->Lock2D(&dst, &pitch);
            if (SUCCEEDED(hr)) {
                locked2d = true;
                DWORD max = 0;
                mb->GetMaxLength(&max);
                bytes = pitch > 0 ? (DWORD)pitch * f.height * 3u / 2u : 0;    /* assumed: the planes follow each other */
                if (max && bytes > max) bytes = max;
            }
        } else {
            DWORD max = 0;
            hr = mb->Lock(&dst, &max, &cur);
            pitch = (LONG)OutputStride(f);
            bytes = max;
        }
        if (FAILED(hr)) {
            SafeRelease(b2);
            SafeRelease(b1);
            SafeRelease(mb);
            return hr;
        }
        if (pitch < (LONG)f.width) {
            rc = H264_MFT_ERR_INVALID_ARG;      /* bottom-up or too narrow */
        } else {
            rc = h264_mft_core_process_output(m_core, dst, bytes, (uint32_t)pitch, &fr);
        }
        const DWORD used = (DWORD)pitch * f.height * 3u / 2u;
        if (locked2d) {
            if (b2) b2->Unlock2D();
            else b1->Unlock2D();
        } else {
            mb->Unlock();
        }
        if (rc == H264_MFT_OK) {
            DWORD contiguous = 0;
            IMF2DBuffer *any2d = b2 ? static_cast<IMF2DBuffer *>(b2) : b1;
            if (any2d && SUCCEEDED(any2d->GetContiguousLength(&contiguous))) mb->SetCurrentLength(contiguous);
            else mb->SetCurrentLength(used);
        }
        SafeRelease(b2);
        SafeRelease(b1);
        SafeRelease(mb);
        if (rc != H264_MFT_OK) {
            Log("[%p] ProcessOutput: %s (buffer of %lu bytes, pitch %ld for %ux%u)", (void *)this, h264_mft_status_text(rc),
                (unsigned long)bytes, (long)pitch, f.width, f.height);
            return StatusToHr(rc);
        }
        sample->SetSampleTime(fr.pts);
        sample->SetSampleDuration(fr.duration);
        sample->SetUINT32(MFSampleExtension_CleanPoint, fr.idr ? TRUE : FALSE);
        sample->SetUINT32(MFSampleExtension_Discontinuity, fr.discontinuity ? TRUE : FALSE);
        sample->SetUINT32(MFSampleExtension_Interlaced, FALSE);
        return S_OK;
    }

private:
    class Lock {
    public:
        explicit Lock(SunxiH264Mft *m) : m_m(m) { EnterCriticalSection(&m_m->m_cs); }
        ~Lock() { LeaveCriticalSection(&m_m->m_cs); }
    private:
        SunxiH264Mft *m_m;
    };

    ~SunxiH264Mft()
    {
        if (m_core) {
            LogStats("released");
            h264_mft_core_destroy(m_core);      /* closes the device */
        }
        SafeRelease(m_in);
        SafeRelease(m_out);
        SafeRelease(m_attrs);
        DeleteCriticalSection(&m_cs);
        InterlockedDecrement(&g_objects);
    }

    uint32_t OutputStride(const h264_mft_format &f) const
    {
        return m_out && m_typeStride >= f.width && m_typeStride < 0x80000000u ? m_typeStride : f.width;
    }

    void LogStats(const char *why)
    {
        h264_mft_stats s;
        h264_mft_core_get_stats(m_core, &s);
        if (!s.inputs) return;
        Log("[%p] %s: %llu inputs, %llu pictures, %llu frames (%llu with errors), %llu of %llu slices failed, "
            "%llu broken, %llu unsupported, %llu configures, %llu format changes, %llu flushes, "
            "%.2f ms engine a picture, %.2f ms copy a frame",
            (void *)this, why, (unsigned long long)s.inputs, (unsigned long long)s.pictures, (unsigned long long)s.frames,
            (unsigned long long)s.error_frames, (unsigned long long)s.failed_slices, (unsigned long long)s.slices,
            (unsigned long long)s.corrupt, (unsigned long long)s.unsupported, (unsigned long long)s.configures,
            (unsigned long long)s.format_changes, (unsigned long long)s.flushes,
            s.pictures ? s.decode_ms / (double)s.pictures : 0.0, s.frames ? s.read_ms / (double)s.frames : 0.0);
    }

    /* MF_NALU_LENGTH_INFORMATION is not needed (start codes are scanned); compared once, for the log */
    void CheckNaluLengths(IMFSample *sample, DWORD len)
    {
        UINT8 *blob = nullptr;
        UINT32 n = 0;
        if (FAILED(sample->GetAllocatedBlob(SUNXI_MF_NALU_LENGTH_INFORMATION, &blob, &n))) {
            Log("[%p] MF_NALU_LENGTH_SET, but a sample without MF_NALU_LENGTH_INFORMATION", (void *)this);
            m_naluMismatchLogged = true;
            return;
        }
        uint64_t sum = 0;
        for (UINT32 i = 0; i + 4 <= n; i += 4) {
            DWORD v;
            memcpy(&v, blob + i, 4);
            sum += v;
        }
        CoTaskMemFree(blob);
        if (sum != len) {
            Log("[%p] MF_NALU_LENGTH_INFORMATION: %u lengths add up to %llu, the sample has %lu bytes", (void *)this,
                n / 4u, (unsigned long long)sum, (unsigned long)len);
            m_naluMismatchLogged = true;
        }
    }

    static HRESULT CopyType(IMFMediaType *from, IMFMediaType **to)
    {
        *to = nullptr;
        if (!from) return MF_E_TRANSFORM_TYPE_NOT_SET;
        IMFMediaType *t = nullptr;
        HRESULT hr = MFCreateMediaType(&t);
        if (SUCCEEDED(hr)) hr = from->CopyAllItems(t);
        if (FAILED(hr)) {
            SafeRelease(t);
            return hr;
        }
        *to = t;
        return S_OK;
    }

    /* An NV12 type whose size, if it names one, is the stream's (when known), with a usable stride. */
    bool OutputTypeFits(IMFMediaType *type)
    {
        GUID major = GUID_NULL, sub = GUID_NULL;
        if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video)) return false;
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &sub)) || !IsEqualGUID(sub, MFVideoFormat_NV12)) return false;
        h264_mft_format f;
        const bool known = h264_mft_core_get_format(m_core, &f) == H264_MFT_OK;
        UINT64 size = 0;
        if (known && SUCCEEDED(type->GetUINT64(MF_MT_FRAME_SIZE, &size)) &&
            ((UINT32)(size >> 32) != f.width || (UINT32)size != f.height)) {
            return false;
        }
        UINT32 stride = 0;
        if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) &&
            ((INT32)stride <= 0 || (known && stride < f.width))) {
            return false;
        }
        return true;
    }

    HRESULT MakeOutputType(IMFMediaType **type)
    {
        h264_mft_format f;
        const bool known = h264_mft_core_get_format(m_core, &f) == H264_MFT_OK;
        IMFMediaType *t = nullptr;
        HRESULT hr = MFCreateMediaType(&t);
        if (FAILED(hr)) return hr;
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        if (known) {
            /* the stride offered is the width; a type with a larger stride is accepted in SetOutputType */
            t->SetUINT64(MF_MT_FRAME_SIZE, Pack(f.width, f.height));
            t->SetUINT32(MF_MT_DEFAULT_STRIDE, f.width);
            t->SetUINT32(MF_MT_SAMPLE_SIZE, f.width * f.height * 3u / 2u);
            t->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, Pack(f.sar_num ? f.sar_num : 1, f.sar_den ? f.sar_den : 1));
        }
        UINT64 rate = 0;
        if (f.fps_num && f.fps_den) t->SetUINT64(MF_MT_FRAME_RATE, Pack(f.fps_num, f.fps_den));
        else if (SUCCEEDED(m_in->GetUINT64(MF_MT_FRAME_RATE, &rate))) t->SetUINT64(MF_MT_FRAME_RATE, rate);
        /* colour: the stream's VUI where it says something, else what the input type says */
        SetColour(t, MF_MT_VIDEO_PRIMARIES, f.from_stream ? MapPrimaries(f.colour_primaries) : 0);
        SetColour(t, MF_MT_TRANSFER_FUNCTION, f.from_stream ? MapTransfer(f.transfer_characteristics) : 0);
        SetColour(t, MF_MT_YUV_MATRIX, f.from_stream ? MapMatrix(f.matrix_coefficients) : 0);
        SetColour(t, MF_MT_VIDEO_NOMINAL_RANGE,
                  f.from_stream ? (f.video_full_range ? MFNominalRange_0_255 : MFNominalRange_16_235) : 0);
        *type = t;
        return S_OK;
    }

    void SetColour(IMFMediaType *t, REFGUID key, UINT32 fromStream)
    {
        UINT32 v = 0;
        if (fromStream) t->SetUINT32(key, fromStream);
        else if (SUCCEEDED(m_in->GetUINT32(key, &v))) t->SetUINT32(key, v);
    }

    LONG m_refs = 1;
    CRITICAL_SECTION m_cs;
    IMFAttributes *m_attrs = nullptr;
    IMFMediaType *m_in = nullptr, *m_out = nullptr;
    h264_mft_core *m_core = nullptr;
    UINT32 m_typeStride = 0;
    bool m_samplePerPicture = false, m_naluMismatchLogged = false;
    int m_lastInputError = 0;
};

/* ---- class factory and DLL entry points -------------------------------------------------- */

class Factory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { InterlockedIncrement(&g_locks); return 2; }
    STDMETHODIMP_(ULONG) Release() override { InterlockedDecrement(&g_locks); return 1; }
    STDMETHODIMP CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        SunxiH264Mft *m = new SunxiH264Mft();
        if (!m) return E_OUTOFMEMORY;
        HRESULT hr = m->Init();
        if (SUCCEEDED(hr)) hr = m->QueryInterface(riid, ppv);
        if (FAILED(hr)) Log("CreateInstance failed: 0x%08lx", (unsigned long)hr);
        m->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        if (lock) InterlockedIncrement(&g_locks);
        else InterlockedDecrement(&g_locks);
        return S_OK;
    }
};

static Factory g_factory;   /* static: its AddRef / Release count server locks, not itself */

extern "C" BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
    } else if (reason == DLL_PROCESS_DETACH && !reserved && g_etw) {
        EventUnregister(g_etw);     /* FreeLibrary, not process exit */
        g_etw = 0;
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(clsid, CLSID_SunxiH264DecoderMFT)) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}

extern "C" HRESULT __stdcall DllCanUnloadNow(void)
{
    return g_objects == 0 && g_locks == 0 ? S_OK : S_FALSE;
}

static void ClsidKey(WCHAR *key, size_t n)
{
    WCHAR guid[64];
    StringFromGUID2(CLSID_SunxiH264DecoderMFT, guid, 64);
    _snwprintf(key, n, L"Software\\Classes\\CLSID\\%ls", guid);
    key[n - 1] = 0;
}

static LONG SetString(HKEY root, const WCHAR *sub, const WCHAR *name, const WCHAR *value)
{
    HKEY k = nullptr;
    LONG r = RegCreateKeyExW(root, sub, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)value, (DWORD)((wcslen(value) + 1) * sizeof(WCHAR)));
    RegCloseKey(k);
    return r;
}

extern "C" HRESULT __stdcall DllRegisterServer(void)
{
    WCHAR path[MAX_PATH], key[160], inproc[200];
    if (!GetModuleFileNameW(g_module, path, MAX_PATH)) return HRESULT_FROM_WIN32(GetLastError());
    ClsidKey(key, 160);
    _snwprintf(inproc, 200, L"%ls\\InprocServer32", key);
    inproc[199] = 0;
    LONG r = SetString(HKEY_LOCAL_MACHINE, key, nullptr, SUNXI_H264_MFT_NAME);
    if (r == ERROR_SUCCESS) r = SetString(HKEY_LOCAL_MACHINE, inproc, nullptr, path);
    if (r == ERROR_SUCCESS) r = SetString(HKEY_LOCAL_MACHINE, inproc, L"ThreadingModel", L"Both");
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);

    MFT_REGISTER_TYPE_INFO in[2] = { { MFMediaType_Video, MFVideoFormat_H264 }, { MFMediaType_Video, MFVideoFormat_H264_ES } };
    MFT_REGISTER_TYPE_INFO out[1] = { { MFMediaType_Video, MFVideoFormat_NV12 } };
    const HRESULT hr = MFTRegister(CLSID_SunxiH264DecoderMFT, MFT_CATEGORY_VIDEO_DECODER,
                                   const_cast<LPWSTR>(SUNXI_H264_MFT_NAME), 0, 2, in, 1, out, nullptr);
    Log("DllRegisterServer: %ls, MFTRegister 0x%08lx", path, (unsigned long)hr);
    return hr;
}

extern "C" HRESULT __stdcall DllUnregisterServer(void)
{
    const HRESULT hr = MFTUnregister(CLSID_SunxiH264DecoderMFT);
    WCHAR key[160];
    ClsidKey(key, 160);
    const LONG r = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
    Log("DllUnregisterServer: MFTUnregister 0x%08lx, CLSID key %ld", (unsigned long)hr, r);
    if (r != ERROR_SUCCESS && r != ERROR_FILE_NOT_FOUND) return HRESULT_FROM_WIN32(r);
    return hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ? S_OK : hr;
}
