// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <evntprov.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <new>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "sunxi_video_mft.h"
#include "sunxi_dxva_mjpeg.h"
#include "sunxi_dxva_mpeg4.h"

/* D3D11_DECODER_PROFILE_* and D3D11_VIDEO_DECODER_BUFFER_HUFFMAN_TABLE (Windows SDK 10.0.28000
 * d3d11.h; not in llvm-mingw's). */
inline constexpr GUID kProfileMjpeg420 =
    { 0x725cb506, 0x0c29, 0x43c4, { 0x94, 0x40, 0x8e, 0x93, 0x97, 0x90, 0x3a, 0x04 } };
inline constexpr GUID kProfileMjpeg422 =
    { 0x5b77b9cd, 0x1a35, 0x4c30, { 0x9f, 0xd8, 0xef, 0x4b, 0x60, 0xc0, 0x35, 0xdd } };
inline constexpr GUID kProfileMjpeg444 =
    { 0xd95161f9, 0x0d44, 0x47e6, { 0xbc, 0xf5, 0x1b, 0xfb, 0xfb, 0x26, 0x8f, 0x97 } };
inline constexpr GUID kProfileMpeg4AdvSimpleNoGmc =
    { 0xed418a9f, 0x010d, 0x4eda, { 0x9a, 0xe3, 0x9a, 0x65, 0x35, 0x8d, 0x8d, 0x2e } };
inline constexpr D3D11_VIDEO_DECODER_BUFFER_TYPE kBufferHuffmanTable = (D3D11_VIDEO_DECODER_BUFFER_TYPE)9;

inline GUID Fourcc(char a, char b, char c, char d)
{
    GUID g = { (DWORD)(a | b << 8 | c << 16 | d << 24), 0x0000, 0x0010,
               { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
    return g;
}

enum Codec { kNone, kMjpeg, kMpeg4 };

struct InputTypeInfo {
    char fcc[5];
    Codec codec;
    sunxi_mpeg4_stream kind;   /* kMpeg4: the parser's stream kind */
};

extern const InputTypeInfo kInputs[9];
inline constexpr unsigned kInputCount = 9;

Codec CodecOf(const GUID &sub, sunxi_mpeg4_stream *kind);

inline constexpr unsigned kSlots = 8;      /* DPB: 2 references, the held one, the current one, the queue */
inline constexpr unsigned kEvenSlots = 6;  /* as above, with space for two retained outputs */
inline constexpr unsigned kJpegSlots = 3;  /* two retained outputs and one new picture */
inline constexpr unsigned kMaxSlices = 2 * kEvenSlots - 1;
inline constexpr unsigned kQueue = 4;
inline constexpr unsigned kTimes = 16;

extern HMODULE g_module;
extern volatile LONG g_objects;
extern volatile LONG g_locks;

/* The decoder holds one reference per exposed DPB slot. Each surface buffer
 * adds one, even when the same picture is displayed twice. No callback into
 * the MFT is needed when an old buffer outlives a flush or device change. */
inline constexpr GUID kSlicePin =
    { 0x81b91b31, 0xa94b, 0x4821, { 0x88, 0x01, 0xa3, 0x54, 0x23, 0x08, 0xcd, 0xb3 } };

class SlicePin final : public IUnknown {
    volatile LONG refs = 1;
public:
    SlicePin() { InterlockedIncrement(&g_objects); }
    STDMETHODIMP QueryInterface(REFIID id, void **p) override
    {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (!IsEqualIID(id, IID_IUnknown)) return E_NOINTERFACE;
        *p = static_cast<IUnknown *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        ULONG n = InterlockedDecrement(&refs);
        if (!n) {
            delete this;
            InterlockedDecrement(&g_objects);
        }
        return n;
    }
    bool Held() { return InterlockedCompareExchange(&refs, 0, 0) > 1; }
};

void EtwShutdown();

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void Log(const char *fmt, ...);

template <class T> inline void SafeRelease(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

inline UINT32 Align2(UINT32 v) { return (v + 1u) & ~1u; }
inline UINT32 Align16(UINT32 v) { return (v + 15u) & ~15u; }

const GUID *MjpegProfile(sunxi_mjpeg_chroma c);
bool HasProfile(ID3D11VideoDevice *vdev, Codec c);

#ifndef SUNXI_MFT_ENABLE_AUTO_BIND_HINT
/* Experimental automatic MF_SA_D3D11_BINDFLAGS direct-texture handoff (not yet
 * board-verified); keep disabled by default while explicit direct mode stays on. */
#define SUNXI_MFT_ENABLE_AUTO_BIND_HINT 0
#endif

class SunxiVideoMft final : public IMFTransform, public IMFMediaEventGenerator, public IMFShutdown {
public:
    explicit SunxiVideoMft(bool async);
    HRESULT Init();

    /* IUnknown */
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override;

    /* IMFTransform: streams */
    STDMETHODIMP GetStreamLimits(DWORD *inMin, DWORD *inMax, DWORD *outMin, DWORD *outMax) override;
    STDMETHODIMP GetStreamCount(DWORD *in, DWORD *out) override;
    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO *info) override;
    STDMETHODIMP GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO *info) override;
    STDMETHODIMP GetAttributes(IMFAttributes **attrs) override;
    STDMETHODIMP GetInputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP GetOutputStreamAttributes(DWORD id, IMFAttributes **attrs) override;
    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }

    /* IMFTransform: types */
    STDMETHODIMP GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **type) override;
    STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **type) override;
    STDMETHODIMP SetInputType(DWORD id, IMFMediaType *type, DWORD flags) override;
    STDMETHODIMP SetOutputType(DWORD id, IMFMediaType *type, DWORD flags) override;
    STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType **type) override;
    STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType **type) override;

    /* IMFTransform: status and messages */
    STDMETHODIMP GetInputStatus(DWORD id, DWORD *flags) override;
    STDMETHODIMP GetOutputStatus(DWORD *flags) override;
    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE msg, ULONG_PTR param) override;

    /* IMFTransform: data */
    STDMETHODIMP ProcessInput(DWORD id, IMFSample *sample, DWORD flags) override;
    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) override;

    /* IMFMediaEventGenerator */
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent **event) override;
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *cb, IUnknown *state) override;
    STDMETHODIMP EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **event) override;
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID ext, HRESULT status, const PROPVARIANT *value) override;

    /* IMFShutdown */
    STDMETHODIMP Shutdown() override;
    STDMETHODIMP GetShutdownStatus(MFSHUTDOWN_STATUS *status) override;

private:
    bool AsyncLocked() const;
    void Post(MediaEventType type, bool inputStream);
    void PostMarker();
    bool OutputSampleFree();
    void OnSampleReturned();
    void Pump();
    HRESULT AsyncOutput(MFT_OUTPUT_DATA_BUFFER *out);

    /* The allocator's sample-returned notification; owned by the transform, which clears it
     * (ReleaseOutput) before it goes away. */
    class SampleNotify final : public IMFVideoSampleAllocatorNotify {
    public:
        explicit SampleNotify(SunxiVideoMft *owner) : m_owner(owner) {}
        STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
        {
            if (!ppv) return E_POINTER;
            if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IMFVideoSampleAllocatorNotify))) {
                *ppv = static_cast<IMFVideoSampleAllocatorNotify *>(this);
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return 2; }
        STDMETHODIMP_(ULONG) Release() override { return 1; }
        STDMETHODIMP NotifyRelease() override
        {
            m_owner->OnSampleReturned();
            return S_OK;
        }

    private:
        SunxiVideoMft *m_owner;
    };

    ~SunxiVideoMft();

    class Locked {
    public:
        explicit Locked(SunxiVideoMft *m) : m_m(m) { EnterCriticalSection(&m_m->m_cs); }
        ~Locked() { LeaveCriticalSection(&m_m->m_cs); }

    private:
        SunxiVideoMft *m_m;
    };

    static HRESULT CopyType(IMFMediaType *src, IMFMediaType **type);

    bool LowDelay() const { return m_parser.low_delay || m_parser.kind != SUNXI_MPEG4_STREAM_MPEG4; }
    void ResetStream();
    void SetPictureSize(UINT32 w, UINT32 h);
    DWORD FrameBytes() const { return m_frameW * m_frameH * 3u / 2u; }
    HRESULT MakeOutputType(IMFMediaType **type);

    void ReleaseOutput();
    void ReleaseDecoder();
    void ReleaseDpb();
    void ReleaseDevice();
    HRESULT TakeDevice(ID3D11Device *dev);
    void DropDevice();
    HRESULT SetManager(IUnknown *unk);
    HRESULT EnsureDevice();
    HRESULT CheckManagerDevice();
    bool WantsEncoderBinding(UINT w, UINT h) const;
    HRESULT EnsureDpb(UINT w, UINT h, bool bound);
    HRESULT EnsureDecoder(const GUID &profile, UINT w, UINT h);
    HRESULT CreateDecoder(const GUID &profile, UINT w, UINT h, bool bound);
    int FreeSlot() const;
    void Queue(int slot);

    struct Buf {
        D3D11_VIDEO_DECODER_BUFFER_TYPE type;
        const void *data;
        UINT size;
    };

    HRESULT PutBuffer(D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void *data, UINT size,
                      D3D11_VIDEO_DECODER_BUFFER_DESC *descs, UINT *n);
    HRESULT Execute(int cur, const Buf *bufs, unsigned count);
    HRESULT SizeChange(UINT w, UINT h);
    void DoneWithPending();
    HRESULT DecodePending();
    HRESULT DecodeMjpeg(const BYTE *data, DWORD len);
    HRESULT DecodeMpeg4(const BYTE *data, DWORD len);
    HRESULT DecodeVop(const sunxi_mpeg4_picture *pic, const uint8_t *vop);

    LONGLONG TakeTime(bool *have);
    void Dequeue();
    bool CanExpose(int slot) const;
    HRESULT Expose(int slot, IMFSample **result);
    HRESULT Emit(MFT_OUTPUT_DATA_BUFFER *out);
    HRESULT ReadBack(MFT_OUTPUT_DATA_BUFFER *out, int slot, IMFSample **result);

    volatile LONG m_ref = 1;
    CRITICAL_SECTION m_cs;
    IMFAttributes *m_attrs = nullptr, *m_outputAttrs = nullptr;
    IMFMediaType *m_inType = nullptr, *m_outType = nullptr;
    Codec m_codec = kNone;
    UINT32 m_width = 0, m_height = 0;     /* the picture */
    UINT32 m_frameW = 0, m_frameH = 0;    /* the NV12 frame: even */

    /* the sample being decoded */
    IMFSample *m_pending = nullptr;
    size_t m_pos = 0, m_picAt = 0;        /* MPEG-4: the next picture / the parsed one in it */
    bool m_havePic = false;               /* MPEG-4: *m_pic parsed, not decoded yet (stream change) */
    bool m_draining = false;
    unsigned m_pictures = 0, m_samples = 0;
    UINT m_feedback = 0;

    /* display order */
    int m_queue[kQueue] = {};
    unsigned m_queued = 0;
    int m_held = -1;                      /* the newest reference, shown when the next one arrives */
    int m_refs[2] = { -1, -1 };           /* older, newer */
    unsigned m_nextSlot = 0;
    LONGLONG m_times[kTimes] = {};
    unsigned m_timeCount = 0;
    LONGLONG m_duration = 0;

    /* MPEG-4 */
    sunxi_mpeg4_parser m_parser = {};
    sunxi_mpeg4_picture *m_pic = nullptr;
    DXVA_SliceInfo m_slices[SUNXI_MPEG4_MAX_PACKETS];
    bool m_sentQm = false;

    /* device */
    IMFDXGIDeviceManager *m_mgr = nullptr;
    HANDLE m_handle = nullptr;
    ID3D11Device *m_dev = nullptr;
    ID3D11DeviceContext *m_ctx = nullptr;
    ID3D11VideoDevice *m_vdev = nullptr;
    ID3D11VideoContext *m_vctx = nullptr;
    ID3D11Texture2D *m_dpb = nullptr;
    UINT32 m_direct = 0;
    bool m_allowBindHint = false, m_checkHint = false, m_boundByHint = false;
    bool m_encoderSafe[kMaxSlices] = {};
    bool m_timeDxva = false;
    SunxiVideoDecodeTiming m_dxvaTimes[kMaxSlices] = {};
    UINT m_sliceCount = kSlots;
    SlicePin *m_pins[kMaxSlices] = {};
    UINT m_dpbW = 0, m_dpbH = 0;
    ID3D11VideoDecoder *m_decoder = nullptr;
    ID3D11VideoDecoderOutputView *m_views[kMaxSlices] = {};
    GUID m_decProfile = GUID_NULL;
    UINT m_decW = 0, m_decH = 0;
    IMFVideoSampleAllocatorEx *m_allocator = nullptr;
    ID3D11Texture2D *m_staging = nullptr;

    /* the hardware class */
    const bool m_async;
    IMFMediaEventQueue *m_events = nullptr;
    bool m_shutdown = false, m_started = false;
    bool m_needPosted = false;            /* METransformNeedInput out, no input yet */
    bool m_outPosted = false;             /* METransformHaveOutput out, no ProcessOutput yet */
    bool m_changeWaiting = false;         /* that event is for a stream change */
    bool m_awaitingType = false;          /* stream change reported, no SetOutputType yet */
    bool m_sampleWait = false;            /* waiting for an allocator sample to come back */
    struct {
        bool pending;
        ULONG_PTR context;
    } m_marker = {};
    SampleNotify m_notify{ this };
};
