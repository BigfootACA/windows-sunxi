// SPDX-License-Identifier: GPL-2.0-or-later
/* Output emission, async hardware MFT events, COM factory and DLL registration. */
#include "video_mft_internal.h"

/* ---- IMFMediaEventGenerator and IMFShutdown ---- */

/* IMFMediaEventGenerator (the hardware class): the event queue does the work and its own
 * locking; GetEvent may block, so none of these takes m_cs. */
STDMETHODIMP SunxiVideoMft::GetEvent(DWORD flags, IMFMediaEvent **event)
{
    return m_events ? m_events->GetEvent(flags, event) : MF_E_SHUTDOWN;
}

STDMETHODIMP SunxiVideoMft::BeginGetEvent(IMFAsyncCallback *cb, IUnknown *state)
{
    return m_events ? m_events->BeginGetEvent(cb, state) : MF_E_SHUTDOWN;
}

STDMETHODIMP SunxiVideoMft::EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **event)
{
    return m_events ? m_events->EndGetEvent(result, event) : MF_E_SHUTDOWN;
}

STDMETHODIMP SunxiVideoMft::QueueEvent(MediaEventType type, REFGUID ext, HRESULT status, const PROPVARIANT *value)
{
    return m_events ? m_events->QueueEventParamVar(type, ext, status, value) : MF_E_SHUTDOWN;
}

/* IMFShutdown */
STDMETHODIMP SunxiVideoMft::Shutdown()
{
    Locked l(this);
    if (m_shutdown) return S_OK;
    m_shutdown = true;
    if (m_events) m_events->Shutdown();
    ResetStream();
    ReleaseOutput();
    return S_OK;
}

STDMETHODIMP SunxiVideoMft::GetShutdownStatus(MFSHUTDOWN_STATUS *status)
{
    if (!status) return E_POINTER;
    Locked l(this);
    if (!m_shutdown) return MF_E_INVALIDREQUEST;
    *status = MFSHUTDOWN_COMPLETED;
    return S_OK;
}

/* ---- the hardware (asynchronous) class ----
 *
 * Decoding is eager: an input sample is decoded at once (ProcessInput, on the caller's thread)
 * into the display queue, so that the next event is known:
 *  - a picture queued: one METransformHaveOutput (one outstanding at a time); ProcessOutput
 *    hands it out and pumps again;
 *  - a new picture size: METransformHaveOutput, ProcessOutput returns
 *    MF_E_TRANSFORM_STREAM_CHANGE, decoding resumes after SetOutputType;
 *  - nothing queued and the sample used up: METransformNeedInput (one outstanding), or
 *    METransformDrainComplete while draining;
 *  - D3D output with every allocator sample in use: wait for one to come back
 *    (IMFVideoSampleAllocatorNotify) before METransformHaveOutput.
 * A marker goes out (METransformMarker) once everything before it is out. */

bool SunxiVideoMft::AsyncLocked() const
{
    return m_async && !MFGetAttributeUINT32(m_attrs, MF_TRANSFORM_ASYNC_UNLOCK, FALSE);
}

void SunxiVideoMft::Post(MediaEventType type, bool inputStream)
{
    IMFMediaEvent *e = nullptr;
    HRESULT hr = MFCreateMediaEvent(type, GUID_NULL, S_OK, nullptr, &e);
    if (SUCCEEDED(hr) && inputStream) hr = e->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, 0);
    if (SUCCEEDED(hr)) hr = m_events->QueueEvent(e);
    if (FAILED(hr)) Log("event %lu: 0x%08lx", (unsigned long)type, (unsigned long)hr);
    SafeRelease(e);
}

void SunxiVideoMft::PostMarker()
{
    IMFMediaEvent *e = nullptr;
    HRESULT hr = MFCreateMediaEvent(METransformMarker, GUID_NULL, S_OK, nullptr, &e);
    if (SUCCEEDED(hr)) hr = e->SetUINT64(MF_EVENT_MFT_CONTEXT, (UINT64)m_marker.context);
    if (SUCCEEDED(hr)) hr = m_events->QueueEvent(e);
    if (FAILED(hr)) Log("marker event: 0x%08lx", (unsigned long)hr);
    SafeRelease(e);
    m_marker.pending = false;
}

/* D3D output: is an allocator sample free? If not, ask to be told when one comes back. */
bool SunxiVideoMft::OutputSampleFree()
{
    if (m_queued && CanExpose(m_queue[0])) return true;
    if (!m_mgr || !m_allocator) return true;   /* system memory, or the allocator not made yet */
    IMFVideoSampleAllocatorCallback *cb = nullptr;
    if (FAILED(m_allocator->QueryInterface(__uuidof(IMFVideoSampleAllocatorCallback), (void **)&cb)))
        return true;
    LONG n = 1;
    bool free = SUCCEEDED(cb->GetFreeSampleCount(&n)) && n > 0;
    if (!free) {
        m_sampleWait = true;
        if (FAILED(cb->SetCallback(&m_notify))) free = true;   /* no notification: try anyway */
    }
    cb->Release();
    return free;
}

void SunxiVideoMft::OnSampleReturned()
{
    Locked l(this);
    if (!m_sampleWait || m_shutdown) return;
    m_sampleWait = false;
    Pump();
}

void SunxiVideoMft::Pump()
{
    if (!m_async || m_shutdown || !m_events) return;
    if (m_outPosted || m_awaitingType || m_sampleWait) return;
    while (!m_queued && m_pending && m_outType) {
        const HRESULT hr = DecodePending();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            m_changeWaiting = true;
            m_outPosted = true;
            Post(METransformHaveOutput, false);
            return;
        }
        if (FAILED(hr)) Log("sample %u: 0x%08lx, dropped", m_samples, (unsigned long)hr);
    }
    if (!m_queued && !m_pending && m_draining && m_held >= 0) {
        Queue(m_held);
        m_held = -1;
    }
    if (m_queued) {
        if (!OutputSampleFree()) return;
        m_outPosted = true;
        Post(METransformHaveOutput, false);
        return;
    }
    if (m_pending) return;   /* no output type yet */
    if (m_marker.pending) PostMarker();
    if (m_draining) {
        m_draining = false;
        Post(METransformDrainComplete, true);
        return;
    }
    if (m_started && !m_needPosted) {
        m_needPosted = true;
        Post(METransformNeedInput, true);
    }
}

HRESULT SunxiVideoMft::AsyncOutput(MFT_OUTPUT_DATA_BUFFER *out)
{
    if (!m_outPosted) return MF_E_TRANSFORM_NEED_MORE_INPUT;   /* not after METransformHaveOutput */
    if (m_changeWaiting) {
        m_changeWaiting = false;
        m_outPosted = false;
        m_awaitingType = true;   /* SetOutputType resumes */
        out->dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
        return MF_E_TRANSFORM_STREAM_CHANGE;
    }
    if (!m_queued) {
        m_outPosted = false;
        Pump();
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    HRESULT hr = Emit(out);
    if (hr == MF_E_SAMPLEALLOCATOR_EMPTY) {
        /* the free count said otherwise; the picture stays queued */
        Log("output: allocator empty after all");
        hr = MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    m_outPosted = false;
    Pump();
    return hr;
}

/* ---- output ---- */

LONGLONG SunxiVideoMft::TakeTime(bool *have)
{
    *have = m_timeCount > 0;
    if (!*have) return 0;
    unsigned m = 0;
    for (unsigned i = 1; i < m_timeCount; ++i)
        if (m_times[i] < m_times[m]) m = i;
    const LONGLONG t = m_times[m];
    m_times[m] = m_times[--m_timeCount];
    return t;
}

/* The first queued picture into an output sample. */
void SunxiVideoMft::Dequeue()
{
    m_queued--;
    memmove(m_queue, m_queue + 1, m_queued * sizeof(m_queue[0]));
}

bool SunxiVideoMft::CanExpose(int slot) const
{
    if (!m_mgr || (!m_direct && !(m_boundByHint && m_encoderSafe[slot]))) return false;
    // JPEG needs one writable slot. MPEG-4 also needs two references
    // and space for a delayed picture.
    // An application retaining more frames gets the allocator path.
    if (m_pins[slot] && m_pins[slot]->Held()) return true;
    unsigned held = 0;
    for (auto *pin : m_pins) if (pin && pin->Held()) ++held;
    if ((m_direct == 2 || m_boundByHint) && m_codec == kMjpeg) return held < kJpegSlots - 1;
    return held < (m_sliceCount == kMaxSlices ? kEvenSlots : kSlots) - 4;
}

HRESULT SunxiVideoMft::Expose(int slot, IMFSample **result)
{
    if (!m_pins[slot]) m_pins[slot] = new(std::nothrow) SlicePin;
    if (!m_pins[slot]) return E_OUTOFMEMORY;
    IMFMediaBuffer *buf = nullptr;
    IMFDXGIBuffer *dx = nullptr;
    IMFSample *sample = nullptr;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), m_dpb, (UINT)slot, FALSE, &buf);
    if (SUCCEEDED(hr)) hr = buf->QueryInterface(__uuidof(IMFDXGIBuffer), (void **)&dx);
    if (SUCCEEDED(hr)) hr = dx->SetUnknown(kSlicePin, m_pins[slot]);
    if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf);
    if (SUCCEEDED(hr)) hr = sample->SetUINT32(SUNXI_VIDEO_DIRECT_OUTPUT, m_boundByHint ? 2u : m_direct);
    if (SUCCEEDED(hr) && m_timeDxva)
        hr = sample->SetBlob(SUNXI_VIDEO_DECODE_TIMING, (const UINT8 *)&m_dxvaTimes[slot], sizeof(m_dxvaTimes[slot]));
    SafeRelease(dx);
    SafeRelease(buf);
    if (FAILED(hr)) SafeRelease(sample);
    *result = sample;
    return hr;
}

/* The first queued picture into an output sample. MF_E_SAMPLEALLOCATOR_EMPTY: it stays queued
 * (the caller waits for a sample); any other failure drops it. */
HRESULT SunxiVideoMft::Emit(MFT_OUTPUT_DATA_BUFFER *out)
{
    const int slot = m_queue[0];
    D3D11_BOX box = { 0, 0, 0, m_frameW, m_frameH, 1 };
    const UINT src = D3D11CalcSubresource(0, (UINT)slot, 1);
    IMFSample *sample = nullptr;
    HRESULT hr = S_OK;
    if (CanExpose(slot)) {
        hr = Expose(slot, &sample);
        Dequeue();
        if (FAILED(hr)) return hr;
    } else if (m_mgr) {
        if (!m_allocator) {
            hr = MFCreateVideoSampleAllocatorEx(__uuidof(IMFVideoSampleAllocatorEx), (void **)&m_allocator);
            if (SUCCEEDED(hr)) hr = m_allocator->SetDirectXManager(m_mgr);
            IMFAttributes *a = nullptr;
            if (SUCCEEDED(hr)) hr = MFCreateAttributes(&a, 2);
            if (SUCCEEDED(hr)) hr = a->SetUINT32(MF_SA_D3D11_BINDFLAGS, D3D11_BIND_DECODER);
            if (SUCCEEDED(hr)) hr = a->SetUINT32(MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT);
            if (SUCCEEDED(hr)) hr = m_allocator->InitializeSampleAllocatorEx(2, 16, a, m_outType);
            SafeRelease(a);
            if (FAILED(hr)) {
                Log("sample allocator: 0x%08lx", (unsigned long)hr);
                SafeRelease(m_allocator);
                Dequeue();
                return hr;
            }
        }
        hr = m_allocator->AllocateSample(&sample);
        if (hr == MF_E_SAMPLEALLOCATOR_EMPTY) return hr;
        Dequeue();
        IMFMediaBuffer *buf = nullptr;
        IMFDXGIBuffer *dx = nullptr;
        ID3D11Texture2D *tex = nullptr;
        UINT sub = 0;
        if (SUCCEEDED(hr)) hr = sample->GetBufferByIndex(0, &buf);
        if (SUCCEEDED(hr)) hr = buf->QueryInterface(__uuidof(IMFDXGIBuffer), (void **)&dx);
        if (SUCCEEDED(hr)) hr = dx->GetResource(__uuidof(ID3D11Texture2D), (void **)&tex);
        if (SUCCEEDED(hr)) hr = dx->GetSubresourceIndex(&sub);
        if (SUCCEEDED(hr)) m_ctx->CopySubresourceRegion(tex, sub, 0, 0, 0, m_dpb, src, &box);
        SafeRelease(tex);
        SafeRelease(dx);
        SafeRelease(buf);
        if (FAILED(hr)) {
            Log("output sample: 0x%08lx", (unsigned long)hr);
            SafeRelease(sample);
            return hr;
        }
    } else {
        Dequeue();
        hr = ReadBack(out, slot, &sample);
        if (FAILED(hr)) {
            Log("read-back: 0x%08lx", (unsigned long)hr);
            return hr;
        }
    }
    bool have = false;
    const LONGLONG t = TakeTime(&have);
    if (have) sample->SetSampleTime(t);
    if (m_duration) sample->SetSampleDuration(m_duration);
    sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    /* System mode with the caller's sample: ReadBack returned it with a reference of its own.
     * D3D mode: MFT_OUTPUT_STREAM_PROVIDES_SAMPLES, the caller passes none; ours goes out. */
    if (out->pSample == sample) sample->Release();
    out->pSample = sample;
    return S_OK;
}

/* A DPB slice -> a system-memory NV12 sample (the caller's or a new one). */
HRESULT SunxiVideoMft::ReadBack(MFT_OUTPUT_DATA_BUFFER *out, int slot, IMFSample **result)
{
    *result = nullptr;
    HRESULT hr = S_OK;
    if (!m_staging) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = m_frameW;
        td.Height = m_frameH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = m_dev->CreateTexture2D(&td, nullptr, &m_staging);
        if (FAILED(hr)) return hr;
    }
    const DWORD bytes = FrameBytes();
    IMFSample *s = out->pSample;
    IMFMediaBuffer *buf = nullptr;
    if (s) {
        s->AddRef();
        hr = s->ConvertToContiguousBuffer(&buf);
    } else {
        hr = MFCreateSample(&s);
        if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(bytes, &buf);
        if (SUCCEEDED(hr)) hr = s->AddBuffer(buf);
    }
    BYTE *dst = nullptr;
    DWORD max = 0;
    if (SUCCEEDED(hr)) hr = buf->Lock(&dst, &max, nullptr);
    if (SUCCEEDED(hr)) {
        if (max < bytes) {
            hr = MF_E_BUFFERTOOSMALL;
        } else {
            D3D11_BOX box = { 0, 0, 0, m_frameW, m_frameH, 1 };
            m_ctx->CopySubresourceRegion(m_staging, 0, 0, 0, 0, m_dpb, D3D11CalcSubresource(0, (UINT)slot, 1), &box);
            D3D11_MAPPED_SUBRESOURCE m = {};
            hr = m_ctx->Map(m_staging, 0, D3D11_MAP_READ, 0, &m);
            if (SUCCEEDED(hr)) {
                const BYTE *srcp = static_cast<const BYTE *>(m.pData);
                for (UINT y = 0; y < m_frameH; ++y)
                    memcpy(dst + (size_t)y * m_frameW, srcp + (size_t)y * m.RowPitch, m_frameW);
                const BYTE *uv = srcp + (size_t)m.RowPitch * m_frameH;
                BYTE *duv = dst + (size_t)m_frameW * m_frameH;
                for (UINT y = 0; y < m_frameH / 2; ++y)
                    memcpy(duv + (size_t)y * m_frameW, uv + (size_t)y * m.RowPitch, m_frameW);
                m_ctx->Unmap(m_staging, 0);
            }
        }
        buf->Unlock();
    }
    if (SUCCEEDED(hr)) hr = buf->SetCurrentLength(bytes);
    SafeRelease(buf);
    if (FAILED(hr)) {
        SafeRelease(s);
        return hr;
    }
    *result = s;
    return S_OK;
}

/* ---- class factory and DLL entry points -------------------------------------------------- */

class Factory final : public IClassFactory {
public:
    explicit Factory(bool async) : m_async(async) {}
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
        SunxiVideoMft *m = new SunxiVideoMft(m_async);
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

private:
    const bool m_async;
};

/* static: their AddRef / Release count server locks, not themselves */
static Factory g_factory(false), g_hwFactory(true);

extern "C" BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        EtwShutdown();
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualCLSID(clsid, CLSID_SunxiVideoDecoderMFT)) return g_factory.QueryInterface(riid, ppv);
    if (IsEqualCLSID(clsid, CLSID_SunxiVideoDecoderHwMFT)) return g_hwFactory.QueryInterface(riid, ppv);
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT __stdcall DllCanUnloadNow(void)
{
    return g_objects == 0 && g_locks == 0 ? S_OK : S_FALSE;
}

static void ClsidKey(REFCLSID clsid, WCHAR *key, size_t n)
{
    WCHAR guid[64];
    StringFromGUID2(clsid, guid, 64);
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

static LONG RegisterClass(REFCLSID clsid, const WCHAR *name, const WCHAR *path)
{
    WCHAR key[160], inproc[200];
    ClsidKey(clsid, key, 160);
    _snwprintf(inproc, 200, L"%ls\\InprocServer32", key);
    inproc[199] = 0;
    LONG r = SetString(HKEY_LOCAL_MACHINE, key, nullptr, name);
    if (r == ERROR_SUCCESS) r = SetString(HKEY_LOCAL_MACHINE, inproc, nullptr, path);
    if (r == ERROR_SUCCESS) r = SetString(HKEY_LOCAL_MACHINE, inproc, L"ThreadingModel", L"Both");
    return r;
}

static bool AdapterVendor(WCHAR *out, size_t n)
{
    IDXGIFactory1 *f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&f))) return false;
    bool found = false;
    IDXGIAdapter1 *ad = nullptr;
    for (UINT i = 0; !found && SUCCEEDED(f->EnumAdapters1(i, &ad)); ++i) {
        DXGI_ADAPTER_DESC1 d;
        ID3D11Device *dev = nullptr;
        ID3D11VideoDevice *vdev = nullptr;
        if (SUCCEEDED(ad->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, nullptr, nullptr)) &&
            SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&vdev)) &&
            (HasProfile(vdev, kMjpeg) || HasProfile(vdev, kMpeg4))) {
            _snwprintf(out, n, L"VEN_%X", d.VendorId);
            out[n - 1] = 0;
            found = true;
        }
        SafeRelease(vdev);
        SafeRelease(dev);
        SafeRelease(ad);
    }
    SafeRelease(f);
    return found;
}

/* MFTEnumEx leaves out every hardware video decoder unless
 * HKLM\SOFTWARE\Microsoft\Windows Media Foundation\HardwareMFT EnableDecoders is non-zero; absent
 * means 0 (mfplat's per-category table: decoders 0, encoders and video processors 1). Set it when
 * absent; an explicit 0 from the administrator stays. Returns whether it is on. */
static bool EnableHardwareDecoders()
{
    HKEY k;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Media Foundation\\HardwareMFT", 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    DWORD v = 0, size = sizeof(v), type = 0;
    const LONG r = RegQueryValueExW(k, L"EnableDecoders", nullptr, &type, (BYTE *)&v, &size);
    bool on = r == ERROR_SUCCESS && type == REG_DWORD && v != 0;
    if (r == ERROR_FILE_NOT_FOUND) {
        v = 1;
        on = RegSetValueExW(k, L"EnableDecoders", 0, REG_DWORD, (const BYTE *)&v, sizeof(v)) == ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return on;
}

/* Both classes are COM-creatable; only the hardware one is in the MFT registry (video decoder,
 * MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT), so that MFTEnumEx for a D3D-aware topology
 * offers it ahead of the software decoders. The synchronous class is for tools
 * (g1-dxva-mf --mft-dll) and stays out of enumeration. */
extern "C" HRESULT __stdcall DllRegisterServer(void)
{
    WCHAR path[MAX_PATH];
    if (!GetModuleFileNameW(g_module, path, MAX_PATH)) return HRESULT_FROM_WIN32(GetLastError());
    LONG r = RegisterClass(CLSID_SunxiVideoDecoderMFT, SUNXI_VIDEO_MFT_NAME, path);
    if (r == ERROR_SUCCESS) r = RegisterClass(CLSID_SunxiVideoDecoderHwMFT, SUNXI_VIDEO_MFT_HW_NAME, path);
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
    MFT_REGISTER_TYPE_INFO in[kInputCount];
    for (unsigned i = 0; i < kInputCount; ++i) {
        const char *f = kInputs[i].fcc;
        in[i] = { MFMediaType_Video, Fourcc(f[0], f[1], f[2], f[3]) };
    }
    MFT_REGISTER_TYPE_INFO out[1] = { { MFMediaType_Video, MFVideoFormat_NV12 } };
    MFTUnregister(CLSID_SunxiVideoDecoderMFT);   /* earlier builds registered the synchronous class */
    IMFAttributes *a = nullptr;
    HRESULT hr = MFCreateAttributes(&a, 3);
    if (SUCCEEDED(hr)) hr = a->SetString(MFT_ENUM_HARDWARE_URL_Attribute, SUNXI_VIDEO_MFT_HW_URL);
    /* The vendor of the adapter whose decoder it drives ("VEN_%X" of DXGI's VendorId): hardware
     * MFTs go with an adapter. The first adapter that offers one of our profiles. */
    /* MFTEnum2 with an adapter keeps a hardware MFT only if this matches "VEN_%04X" of that
     * adapter's VendorId (read from mfplat's code, not measured); MFTEnumEx does not look at it. */
    WCHAR vendor[64] = L"";
    if (SUCCEEDED(hr) && AdapterVendor(vendor, 64)) hr = a->SetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, vendor);
    /* A merit sorts it ahead of the software decoders, and ahead of the Preferred entries
     * (M4S2, MP4V, H263 -> the inbox Mpeg4s decoder) which the Source Reader otherwise takes. */
    if (SUCCEEDED(hr)) hr = a->SetUINT32(MFT_CODEC_MERIT_Attribute, SUNXI_VIDEO_MFT_MERIT);
    if (SUCCEEDED(hr))
        hr = MFTRegister(CLSID_SunxiVideoDecoderHwMFT, MFT_CATEGORY_VIDEO_DECODER,
                         const_cast<LPWSTR>(SUNXI_VIDEO_MFT_HW_NAME), MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT,
                         ARRAYSIZE(in), in, 1, out, a);
    SafeRelease(a);
    const bool policy = SUCCEEDED(hr) && EnableHardwareDecoders();
    Log("DllRegisterServer: %ls, vendor %ls, MFTRegister (hardware) 0x%08lx, EnableDecoders %s", path,
        vendor[0] ? vendor : L"(none)", (unsigned long)hr, policy ? "on" : "off");
    return hr;
}

extern "C" HRESULT __stdcall DllUnregisterServer(void)
{
    const HRESULT hr = MFTUnregister(CLSID_SunxiVideoDecoderHwMFT);
    MFTUnregister(CLSID_SunxiVideoDecoderMFT);
    LONG r = ERROR_SUCCESS;
    static const GUID *const kClasses[] = { &CLSID_SunxiVideoDecoderMFT, &CLSID_SunxiVideoDecoderHwMFT };
    for (const GUID *c : kClasses) {
        WCHAR key[160];
        ClsidKey(*c, key, 160);
        const LONG k = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
        if (k != ERROR_SUCCESS && k != ERROR_FILE_NOT_FOUND) r = k;
    }
    Log("DllUnregisterServer: MFTUnregister 0x%08lx, CLSID keys %ld", (unsigned long)hr, r);
    if (r != ERROR_SUCCESS && r != ERROR_FILE_NOT_FOUND) return HRESULT_FROM_WIN32(r);
    return hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ? S_OK : hr;
}
