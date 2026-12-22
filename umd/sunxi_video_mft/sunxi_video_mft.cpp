// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * sunxi_video_mft.dll: see sunxi_video_mft.h and README.md.
 *
 * A synchronous IMFTransform (no MF_TRANSFORM_ASYNC), MF_SA_D3D11_AWARE,
 * one input and one output stream. One lock guards everything.
 *
 * Pictures decode into slices of one NV12 texture array (the DPB: the DXVA
 * picture indices are its slices). SUNXI_VIDEO_DIRECT_OUTPUT can expose
 * a pinned slice on the manager device. By default there is a GPU copy:
 *  - with a D3D manager (MFT_MESSAGE_SET_D3D_MANAGER) on the manager's
 *    device, into textures of an IMFVideoSampleAllocatorEx
 *    (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES);
 *  - without one on a D3D11 device of our own, through a staging texture
 *    into a system-memory sample (the caller's, or ours:
 *    MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES).
 *
 * ProcessInput only takes the sample; ProcessOutput decodes it (all of its
 * pictures: a DivX packed sample holds two) into a queue of pictures in
 * display order and hands out one per call. The sample stays pending across
 * an MF_E_TRANSFORM_STREAM_CHANGE (a new picture size), with the position of
 * the next picture in it, so nothing is parsed twice.
 *
 * MJPEG: each JPEG through sunxi_mjpeg_parse() (the UMD's parser) into
 * DXVA_PicParams_MJPEG / QMatrix / HuffmanTable; the bitstream buffer holds
 * the whole picture (scanOffset counts from its SOI). No DQT / DHT: that
 * buffer is not sent and the UMD uses the T.81 Annex K tables.
 *
 * MPEG-4 Part 2 (SP / ASP without GMC): sunxi_mpeg4_parse.c on the codec
 * data (MF_MT_MPEG_SEQUENCE_HEADER) and each sample, into
 * DXVA_PicParams_MPEG4_PART2, DXVA_QmatrixData and one DXVA_SliceInfo per
 * video packet (the D3D11 MPEG4PT2_VLD_ADVSIMPLE_NOGMC profile). References:
 * I / P / S forward = the newer reference; B forward = the older, backward =
 * the newer one. Display order: a B-VOP goes out at once, a reference when
 * the next reference arrives (or at drain); with low_delay in the VOL a
 * reference goes out at once. A not-coded VOP repeats the newest reference
 * (skipped in a DivX packed stream, where it is the packed B's placeholder).
 * Timestamps: each output takes the smallest input time not yet used.
 *
 * What the engine cannot decode (progressive JPEG, GMC, data partitioning,
 * ...) is dropped with a log line: there is no software fallback in here.
 *
 * Logging: ETW string events of the project's provider, "sunxi_video_mft:"
 * first; nothing on stdout, stderr or OutputDebugString.
 */
#include "video_mft_internal.h"

/* The input subtypes, in GetInputAvailableType order. */
const InputTypeInfo kInputs[kInputCount] = {
    { "MJPG", kMjpeg, SUNXI_MPEG4_STREAM_MPEG4 },
    { "MP4V", kMpeg4, SUNXI_MPEG4_STREAM_MPEG4 }, { "M4S2", kMpeg4, SUNXI_MPEG4_STREAM_MPEG4 },
    { "XVID", kMpeg4, SUNXI_MPEG4_STREAM_MPEG4 }, { "DX50", kMpeg4, SUNXI_MPEG4_STREAM_MPEG4 },
    { "DIVX", kMpeg4, SUNXI_MPEG4_STREAM_MPEG4 }, { "FMP4", kMpeg4, SUNXI_MPEG4_STREAM_MPEG4 },
    /* baseline H.263 (MFVideoFormat_H263) and Sorenson Spark: short-header pictures through the
     * MPEG-4 profile with the sunxi extension bits (sunxi_dxva_mpeg4.h); FLV1 samples are the
     * picture after the FLV video tag header byte */
    { "H263", kMpeg4, SUNXI_MPEG4_STREAM_H263 },
    { "FLV1", kMpeg4, SUNXI_MPEG4_STREAM_FLV1 },
};

Codec CodecOf(const GUID &sub, sunxi_mpeg4_stream *kind)
{
    for (const auto &i : kInputs)
        if (IsEqualGUID(sub, Fourcc(i.fcc[0], i.fcc[1], i.fcc[2], i.fcc[3]))) {
            *kind = i.kind;
            return i.codec;
        }
    return kNone;
}

/* ---- module ------------------------------------------------------------------------ */

HMODULE g_module;
volatile LONG g_objects, g_locks;

/* ---- ETW ------------------------------------------------------------------------------- */

static INIT_ONCE g_etwOnce = INIT_ONCE_STATIC_INIT;
static REGHANDLE g_etw;

static BOOL CALLBACK EtwInit(PINIT_ONCE, PVOID, PVOID *)
{
    if (EventRegister(&SUNXI_VIDEO_MFT_ETW_PROVIDER, nullptr, nullptr, &g_etw) != ERROR_SUCCESS) g_etw = 0;
    return TRUE;
}

void EtwShutdown()
{
    if (g_etw) {
        EventUnregister(g_etw);     /* FreeLibrary, not process exit */
        g_etw = 0;
    }
}

void Log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    InitOnceExecuteOnce(&g_etwOnce, EtwInit, nullptr, nullptr);
    if (!g_etw) return;
    WCHAR w[600];
    if (_snwprintf(w, 600, L"sunxi_video_mft: %hs", line) < 0) w[599] = 0;
    EventWriteString(g_etw, 4 /* informational */, 0, w);
}

/* ---- helpers --------------------------------------------------------------------------- */

const GUID *MjpegProfile(sunxi_mjpeg_chroma c)
{
    switch (c) {
    case SUNXI_MJPEG_422: return &kProfileMjpeg422;
    case SUNXI_MJPEG_444: return &kProfileMjpeg444;
    default: return &kProfileMjpeg420;   /* 4:2:0 and greyscale */
    }
}

/* Does the device offer a decode profile for the codec? */
bool HasProfile(ID3D11VideoDevice *vdev, Codec c)
{
    const UINT n = vdev->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < n; ++i) {
        GUID g;
        if (FAILED(vdev->GetVideoDecoderProfile(i, &g))) continue;
        if (c == kMjpeg && (IsEqualGUID(g, kProfileMjpeg420) || IsEqualGUID(g, kProfileMjpeg422) ||
                            IsEqualGUID(g, kProfileMjpeg444)))
            return true;
        if (c == kMpeg4 && IsEqualGUID(g, kProfileMpeg4AdvSimpleNoGmc)) return true;
    }
    return false;
}

/* ---- the transform ----------------------------------------------------------------------- */

SunxiVideoMft::SunxiVideoMft(bool async) : m_async(async)
{
    InterlockedIncrement(&g_objects);
    InitializeCriticalSection(&m_cs);
}

SunxiVideoMft::~SunxiVideoMft()
{
    if (m_events) {
        m_events->Shutdown();
        SafeRelease(m_events);
    }
    SafeRelease(m_pending);
    ReleaseDevice();
    SafeRelease(m_inType);
    SafeRelease(m_outType);
    SafeRelease(m_outputAttrs);
    SafeRelease(m_attrs);
    free(m_pic);
    DeleteCriticalSection(&m_cs);
    InterlockedDecrement(&g_objects);
}

HRESULT SunxiVideoMft::Init()
{
    m_pic = static_cast<sunxi_mpeg4_picture *>(calloc(1, sizeof(*m_pic)));
    if (!m_pic) return E_OUTOFMEMORY;
    HRESULT hr = MFCreateAttributes(&m_attrs, 6);
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&m_outputAttrs, 1);
    if (SUCCEEDED(hr)) hr = m_attrs->SetUINT32(MF_SA_D3D11_AWARE, TRUE);
    if (SUCCEEDED(hr)) hr = m_attrs->SetUINT32(MF_TRANSFORM_ASYNC, m_async ? TRUE : FALSE);
    if (SUCCEEDED(hr) && m_async) hr = m_attrs->SetUINT32(MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
    if (SUCCEEDED(hr) && m_async) hr = m_attrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, SUNXI_VIDEO_MFT_HW_URL);
    if (SUCCEEDED(hr) && m_async) hr = MFCreateEventQueue(&m_events);
    return hr;
}

/* IUnknown */
STDMETHODIMP SunxiVideoMft::QueryInterface(REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFTransform))
        *ppv = static_cast<IMFTransform *>(this);
    else if (m_async && IsEqualIID(riid, IID_IMFMediaEventGenerator))
        *ppv = static_cast<IMFMediaEventGenerator *>(this);
    else if (m_async && IsEqualIID(riid, IID_IMFShutdown))
        *ppv = static_cast<IMFShutdown *>(this);
    else
        return E_NOINTERFACE;
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) SunxiVideoMft::Release()
{
    const LONG r = InterlockedDecrement(&m_ref);
    if (r == 0) delete this;
    return (ULONG)r;
}

/* IMFTransform: streams */
STDMETHODIMP SunxiVideoMft::GetStreamLimits(DWORD *inMin, DWORD *inMax, DWORD *outMin, DWORD *outMax)
{
    if (!inMin || !inMax || !outMin || !outMax) return E_POINTER;
    *inMin = *inMax = *outMin = *outMax = 1;
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetStreamCount(DWORD *in, DWORD *out)
{
    if (!in || !out) return E_POINTER;
    *in = *out = 1;
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO *info)
{
    if (!info) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    info->hnsMaxLatency = 0;
    info->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
    info->cbSize = 0;
    info->cbMaxLookahead = 0;
    info->cbAlignment = 0;
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO *info)
{
    if (!info) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                    MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE |
                    (m_mgr ? MFT_OUTPUT_STREAM_PROVIDES_SAMPLES : MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
    info->cbSize = FrameBytes();
    info->cbAlignment = 0;
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetAttributes(IMFAttributes **attrs)
{
    if (!attrs) return E_POINTER;
    *attrs = m_attrs;
    m_attrs->AddRef();
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetOutputStreamAttributes(DWORD id, IMFAttributes **attrs)
{
    if (!attrs) return E_POINTER;
    *attrs = nullptr;
    if (id) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    if (m_shutdown) return MF_E_SHUTDOWN;
    *attrs = m_outputAttrs;
    (*attrs)->AddRef();
    return S_OK;
}

/* IMFTransform: types */
STDMETHODIMP SunxiVideoMft::GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **type)
{
    if (!type) return E_POINTER;
    *type = nullptr;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (index >= kInputCount) return MF_E_NO_MORE_TYPES;
    const char *f = kInputs[index].fcc;
    IMFMediaType *t = nullptr;
    HRESULT hr = MFCreateMediaType(&t);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, Fourcc(f[0], f[1], f[2], f[3]));
    if (SUCCEEDED(hr)) *type = t;
    else SafeRelease(t);
    return hr;
}

STDMETHODIMP SunxiVideoMft::GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **type)
{
    if (!type) return E_POINTER;
    *type = nullptr;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    if (!m_inType) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (index != 0) return MF_E_NO_MORE_TYPES;
    if (!m_width || !m_height) return MF_E_TRANSFORM_TYPE_NOT_SET;
    return MakeOutputType(type);
}

STDMETHODIMP SunxiVideoMft::SetInputType(DWORD id, IMFMediaType *type, DWORD flags)
{
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    if (!type) {
        if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
        SafeRelease(m_inType);
        SafeRelease(m_outType);
        m_codec = kNone;
        return S_OK;
    }
    if (m_pending || m_queued) return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
    GUID major = GUID_NULL, sub = GUID_NULL;
    type->GetGUID(MF_MT_MAJOR_TYPE, &major);
    type->GetGUID(MF_MT_SUBTYPE, &sub);
    sunxi_mpeg4_stream kind = SUNXI_MPEG4_STREAM_MPEG4;
    const Codec codec = CodecOf(sub, &kind);
    if (!IsEqualGUID(major, MFMediaType_Video) || codec == kNone) return MF_E_INVALIDMEDIATYPE;
    /* Only where the engine can decode: the pipeline's device, or one of our own. */
    HRESULT hr = EnsureDevice();
    if (SUCCEEDED(hr) && !HasProfile(m_vdev, codec)) hr = MF_E_UNSUPPORTED_D3D_TYPE;
    if (FAILED(hr)) {
        Log("SetInputType: no device with a profile for it (0x%08lx)", (unsigned long)hr);
        return MF_E_INVALIDMEDIATYPE;
    }
    sunxi_mpeg4_parser parser;
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h);
    if (codec == kMpeg4) {
        sunxi_mpeg4_parser_init(&parser, kind, -1);
        UINT8 *blob = nullptr;
        UINT32 n = 0;
        if (kind == SUNXI_MPEG4_STREAM_MPEG4 &&
            SUCCEEDED(type->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &blob, &n))) {
            const int rc = sunxi_mpeg4_parse_config(&parser, blob, n);
            CoTaskMemFree(blob);
            if (rc == SUNXI_DXVA_UNSUPPORTED) {
                Log("SetInputType: the VOL needs what the engine does not do");
                return MF_E_INVALIDMEDIATYPE;
            }
        }
        if (parser.have_vol) {
            w = parser.width;
            h = parser.height;
        }
    }
    if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
    SafeRelease(m_inType);
    m_inType = type;
    m_inType->AddRef();
    SafeRelease(m_outType);
    m_codec = codec;
    if (codec == kMpeg4) m_parser = parser;
    ResetStream();
    m_width = m_height = 0;
    if (w && h) SetPictureSize(w, h);
    Log("SetInputType: %.4s %ux%u", (const char *)&sub.Data1, w, h);
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::SetOutputType(DWORD id, IMFMediaType *type, DWORD flags)
{
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    if (!type) {
        if (!(flags & MFT_SET_TYPE_TEST_ONLY)) SafeRelease(m_outType);
        return S_OK;
    }
    if (!m_inType) return MF_E_TRANSFORM_TYPE_NOT_SET;
    GUID major = GUID_NULL, sub = GUID_NULL;
    type->GetGUID(MF_MT_MAJOR_TYPE, &major);
    type->GetGUID(MF_MT_SUBTYPE, &sub);
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h);
    if (!IsEqualGUID(major, MFMediaType_Video) || !IsEqualGUID(sub, MFVideoFormat_NV12) || w != m_frameW ||
        h != m_frameH)
        return MF_E_INVALIDMEDIATYPE;
    UINT32 direct = 0;
    const HRESULT attr = type->GetUINT32(SUNXI_VIDEO_DIRECT_OUTPUT, &direct);
    if ((FAILED(attr) && attr != MF_E_ATTRIBUTENOTFOUND) || direct > 2 || (direct && !m_mgr))
        return MF_E_INVALIDMEDIATYPE;
    // VE2's ISP reads 8-row units. Both MPEG-4 and 4:2:0 JPEG decode
    // full 16-row blocks, including the last block of a 1080-line frame.
    // Keep the 16-row storage height separate from the visible height.
    if (direct == 2 && ((w & 15u) || (h & 7u) || w != m_width || h != m_height))
        return MF_E_INVALIDMEDIATYPE;
    const bool allowHint = attr == MF_E_ATTRIBUTENOTFOUND;
    const bool changeLayout = (direct == 2) != (m_direct == 2) || (m_boundByHint && !allowHint);
    if (changeLayout && m_dpb &&
        (m_queued || m_held >= 0 || m_refs[0] >= 0 || m_refs[1] >= 0))
        return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
    if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
    if (changeLayout) ReleaseDpb();
    m_checkHint = m_allowBindHint = allowHint;
    m_direct = direct;
    m_timeDxva = (direct || allowHint) && MFGetAttributeUINT32(type, SUNXI_VIDEO_DECODE_TIMING, FALSE);
    ReleaseOutput();
    SafeRelease(m_outType);
    m_outType = type;
    m_outType->AddRef();
    if (m_async && m_awaitingType) {
        m_awaitingType = false;
        Pump();
    }
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetInputCurrentType(DWORD id, IMFMediaType **type)
{
    if (!type) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    return CopyType(m_inType, type);
}

STDMETHODIMP SunxiVideoMft::GetOutputCurrentType(DWORD id, IMFMediaType **type)
{
    if (!type) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    return CopyType(m_outType, type);
}

/* IMFTransform: status and messages */
STDMETHODIMP SunxiVideoMft::GetInputStatus(DWORD id, DWORD *flags)
{
    if (!flags) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    Locked l(this);
    *flags = m_pending || m_queued ? 0 : MFT_INPUT_STATUS_ACCEPT_DATA;
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetOutputStatus(DWORD *flags)
{
    if (!flags) return E_POINTER;
    Locked l(this);
    *flags = m_pending || m_queued ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::ProcessMessage(MFT_MESSAGE_TYPE msg, ULONG_PTR param)
{
    Locked l(this);
    if (AsyncLocked()) return MF_E_TRANSFORM_ASYNC_LOCKED;
    if (m_shutdown) return MF_E_SHUTDOWN;
    switch (msg) {
    case MFT_MESSAGE_COMMAND_FLUSH:
        ResetStream();
        if (m_async) {
            /* the queued pictures and the outstanding requests are gone; ask for input again */
            m_needPosted = m_outPosted = m_changeWaiting = m_awaitingType = false;
            if (m_started) Pump();
        }
        return S_OK;
    case MFT_MESSAGE_COMMAND_DRAIN:
        m_draining = true;
        if (m_async) Pump();
        return S_OK;
    case MFT_MESSAGE_COMMAND_MARKER:
        if (!m_async) return S_OK;
        m_marker.pending = true;
        m_marker.context = param;
        Pump();
        return S_OK;
    case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
        if (m_async) {
            m_started = true;
            Pump();
        }
        return S_OK;
    case MFT_MESSAGE_NOTIFY_END_STREAMING:
        if (m_async) m_started = false;
        return S_OK;
    case MFT_MESSAGE_SET_D3D_MANAGER:
        return SetManager(reinterpret_cast<IUnknown *>(param));
    default:
        return S_OK;
    }
}

/* IMFTransform: data */
STDMETHODIMP SunxiVideoMft::ProcessInput(DWORD id, IMFSample *sample, DWORD flags)
{
    if (!sample) return E_POINTER;
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (flags) return E_INVALIDARG;
    Locked l(this);
    if (AsyncLocked()) return MF_E_TRANSFORM_ASYNC_LOCKED;
    if (m_shutdown) return MF_E_SHUTDOWN;
    if (!m_inType || !m_outType) return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (m_async && !m_needPosted) return MF_E_NOTACCEPTING;   /* only after METransformNeedInput */
    if (m_pending || m_queued) return MF_E_NOTACCEPTING;
    m_pending = sample;
    m_pending->AddRef();
    m_pos = 0;
    m_havePic = false;
    LONGLONG t = 0;
    if (SUCCEEDED(sample->GetSampleTime(&t)) && m_timeCount < kTimes) m_times[m_timeCount++] = t;
    if (SUCCEEDED(sample->GetSampleDuration(&t))) m_duration = t;
    m_draining = false;
    if (m_async) {
        m_needPosted = false;
        Pump();
    }
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status)
{
    if (!out || !status) return E_POINTER;
    if (count != 1 || flags) return E_INVALIDARG;
    *status = 0;
    out[0].dwStatus = 0;
    out[0].pEvents = nullptr;
    Locked l(this);
    if (AsyncLocked()) return MF_E_TRANSFORM_ASYNC_LOCKED;
    if (m_shutdown) return MF_E_SHUTDOWN;
    if (m_async) return AsyncOutput(&out[0]);
    if (!m_inType || !m_outType) return MF_E_TRANSFORM_TYPE_NOT_SET;
    while (!m_queued && m_pending) {
        const HRESULT hr = DecodePending();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            out[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            return hr;
        }
        if (FAILED(hr)) return hr;
    }
    if (!m_queued && m_draining && m_held >= 0) {
        Queue(m_held);
        m_held = -1;
    }
    if (!m_queued) {
        m_draining = false;
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    return Emit(&out[0]);
}

HRESULT SunxiVideoMft::CopyType(IMFMediaType *src, IMFMediaType **type)
{
    *type = nullptr;
    if (!src) return MF_E_TRANSFORM_TYPE_NOT_SET;
    IMFMediaType *t = nullptr;
    HRESULT hr = MFCreateMediaType(&t);
    if (SUCCEEDED(hr)) hr = src->CopyAllItems(t);
    if (SUCCEEDED(hr)) *type = t;
    else SafeRelease(t);
    return hr;
}

/* ---- stream state ---- */

/* Flush: no pending sample, no queued or held picture, no references, the times gone. */
void SunxiVideoMft::ResetStream()
{
    SafeRelease(m_pending);
    m_pos = 0;
    m_havePic = false;
    m_queued = 0;
    m_held = -1;
    m_refs[0] = m_refs[1] = -1;
    m_timeCount = 0;
    m_draining = false;
    m_sentQm = false;
    m_checkHint = m_allowBindHint;
}

void SunxiVideoMft::SetPictureSize(UINT32 w, UINT32 h)
{
    m_width = w;
    m_height = h;
    m_frameW = Align2(w);
    m_frameH = Align2(h);
}

HRESULT SunxiVideoMft::MakeOutputType(IMFMediaType **type)
{
    IMFMediaType *t = nullptr;
    HRESULT hr = MFCreateMediaType(&t);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(t, MF_MT_FRAME_SIZE, m_frameW, m_frameH);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_DEFAULT_STRIDE, m_frameW);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_SAMPLE_SIZE, FrameBytes());
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    UINT32 n = 0, d = 0;
    if (SUCCEEDED(hr)) {
        if (FAILED(MFGetAttributeRatio(m_inType, MF_MT_PIXEL_ASPECT_RATIO, &n, &d)) || !n || !d) n = d = 1;
        hr = MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, n, d);
    }
    if (SUCCEEDED(hr) && SUCCEEDED(MFGetAttributeRatio(m_inType, MF_MT_FRAME_RATE, &n, &d)) && n && d)
        hr = MFSetAttributeRatio(t, MF_MT_FRAME_RATE, n, d);
    if (SUCCEEDED(hr) && (m_width != m_frameW || m_height != m_frameH)) {
        MFVideoArea a = {};
        a.Area.cx = (LONG)m_width;
        a.Area.cy = (LONG)m_height;
        hr = t->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (const UINT8 *)&a, sizeof(a));
    }
    if (SUCCEEDED(hr)) *type = t;
    else SafeRelease(t);
    return hr;
}
