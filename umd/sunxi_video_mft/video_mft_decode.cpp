// SPDX-License-Identifier: GPL-2.0-or-later
/* D3D11 device, DPB, decoder lifecycle and DXVA MJPEG/MPEG-4 decoding. */
#include "video_mft_internal.h"

/* ---- device ---- */

void SunxiVideoMft::ReleaseOutput()
{
    if (m_allocator) {
        IMFVideoSampleAllocatorCallback *cb = nullptr;
        if (SUCCEEDED(m_allocator->QueryInterface(__uuidof(IMFVideoSampleAllocatorCallback), (void **)&cb))) {
            cb->SetCallback(nullptr);
            cb->Release();
        }
        m_allocator->UninitializeSampleAllocator();
    }
    m_sampleWait = false;
    SafeRelease(m_allocator);
    SafeRelease(m_staging);
}

void SunxiVideoMft::ReleaseDecoder()
{
    for (auto &view : m_views) SafeRelease(view);
    SafeRelease(m_decoder);
    m_decW = m_decH = 0;
}

void SunxiVideoMft::ReleaseDpb()
{
    ReleaseDecoder();
    for (auto &pin : m_pins) SafeRelease(pin);
    SafeRelease(m_dpb);
    m_boundByHint = false;
    m_dpbW = m_dpbH = 0;
    m_sliceCount = kSlots;
    m_queued = 0;
    m_held = -1;
    m_refs[0] = m_refs[1] = -1;
}

void SunxiVideoMft::ReleaseDevice()
{
    ReleaseOutput();
    ReleaseDpb();
    SafeRelease(m_vctx);
    SafeRelease(m_vdev);
    SafeRelease(m_ctx);
    SafeRelease(m_dev);
    if (m_mgr && m_handle) m_mgr->CloseDeviceHandle(m_handle);
    m_handle = nullptr;
    SafeRelease(m_mgr);
}

HRESULT SunxiVideoMft::TakeDevice(ID3D11Device *dev)
{
    HRESULT hr = dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&m_vdev);
    if (FAILED(hr)) return hr;
    if (!HasProfile(m_vdev, kMjpeg) && !HasProfile(m_vdev, kMpeg4)) return MF_E_UNSUPPORTED_D3D_TYPE;
    dev->GetImmediateContext(&m_ctx);
    hr = m_ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void **)&m_vctx);
    if (FAILED(hr)) return hr;
    ID3D11Multithread *mt = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt))) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    m_dev = dev;
    m_dev->AddRef();
    return S_OK;
}

void SunxiVideoMft::DropDevice()
{
    SafeRelease(m_vctx);
    SafeRelease(m_vdev);
    SafeRelease(m_ctx);
    SafeRelease(m_dev);
}

HRESULT SunxiVideoMft::SetManager(IUnknown *unk)
{
    ReleaseDevice();
    ResetStream();
    if (!unk) {
        Log("SET_D3D_MANAGER: none (system-memory output)");
        return S_OK;
    }
    IMFDXGIDeviceManager *mgr = nullptr;
    HRESULT hr = unk->QueryInterface(__uuidof(IMFDXGIDeviceManager), (void **)&mgr);
    if (FAILED(hr)) return hr;
    HANDLE handle = nullptr;
    hr = mgr->OpenDeviceHandle(&handle);
    ID3D11Device *dev = nullptr;
    if (SUCCEEDED(hr)) hr = mgr->GetVideoService(handle, __uuidof(ID3D11Device), (void **)&dev);
    if (SUCCEEDED(hr)) hr = TakeDevice(dev);
    SafeRelease(dev);
    if (FAILED(hr)) {
        Log("SET_D3D_MANAGER: refused (0x%08lx)", (unsigned long)hr);
        DropDevice();
        if (handle) mgr->CloseDeviceHandle(handle);
        mgr->Release();
        return hr;
    }
    m_mgr = mgr;
    m_handle = handle;
    Log("SET_D3D_MANAGER: decoding on the pipeline's device");
    return S_OK;
}

/* A device to decode on: the manager's, else our own. */
HRESULT SunxiVideoMft::EnsureDevice()
{
    if (m_dev) return S_OK;
    ID3D11Device *dev = nullptr;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                         D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev, nullptr, nullptr);
    if (SUCCEEDED(hr)) hr = TakeDevice(dev);
    SafeRelease(dev);
    if (FAILED(hr)) {
        DropDevice();
        return hr;
    }
    Log("own D3D11 device (system-memory output)");
    return S_OK;
}

/* The pipeline reset its device: decode on the new one (the stream starts over). */
HRESULT SunxiVideoMft::CheckManagerDevice()
{
    if (!m_mgr) return EnsureDevice();
    const HRESULT hr = m_mgr->TestDevice(m_handle);
    if (hr != MF_E_DXGI_NEW_VIDEO_DEVICE) return hr;
    IMFDXGIDeviceManager *mgr = m_mgr;
    IMFSample *pending = m_pending;
    mgr->AddRef();
    if (pending) pending->AddRef();
    HRESULT r = SetManager(mgr);
    mgr->Release();
    m_pending = pending;   /* SetManager flushed; keep this sample */
    return r;
}

/* With a 64-byte aligned pitch, a 16-row multiple aligns the UV plane
 * to 1024 bytes, but the 3/2 NV12 layer stride may be off by 512.
 * VE2 needs the actual height for UV. Use only even array indices in
 * that case. All DPB indices, including DXVA references, stay physical. */
bool SunxiVideoMft::WantsEncoderBinding(UINT w, UINT h) const
{
#if !SUNXI_MFT_ENABLE_AUTO_BIND_HINT
    (void)w;
    (void)h;
    return false;
#else
    if (!m_allowBindHint || !m_mgr || w != m_frameW || h != m_frameH || (w & 15u) || (h & 7u))
        return false;
    const UINT flags = MFGetAttributeUINT32(m_outputAttrs, MF_SA_D3D11_BINDFLAGS, 0);
    return flags == D3D11_BIND_VIDEO_ENCODER || flags == (D3D11_BIND_VIDEO_ENCODER | D3D11_BIND_DECODER);
#endif
}

HRESULT SunxiVideoMft::EnsureDpb(UINT w, UINT h, bool bound)
{
    const UINT dw = Align16(w), dh = bound ? Align16(h) : (h + 31u) & ~31u;
    const bool evenOnly = (dh & 31u) != 0;
    const UINT slots = bound && m_codec == kMjpeg ? kJpegSlots : (evenOnly ? kEvenSlots : kSlots);
    const UINT layers = evenOnly ? 2 * slots - 1 : slots;
    if (m_dpb && dw == m_dpbW && dh == m_dpbH && layers == m_sliceCount) return S_OK;
    ReleaseDpb();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = dw;
    td.Height = dh;
    td.MipLevels = 1;
    td.ArraySize = layers;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DECODER;
    if (bound) td.BindFlags |= D3D11_BIND_VIDEO_ENCODER;
    const HRESULT hr = m_dev->CreateTexture2D(&td, nullptr, &m_dpb);
    if (FAILED(hr)) {
        Log("DPB %ux%u x %u: 0x%08lx", dw, dh, td.ArraySize, (unsigned long)hr);
        return hr;
    }
    m_boundByHint = bound && m_direct != 2;
    m_dpbW = dw;
    m_dpbH = dh;
    m_sliceCount = td.ArraySize;
    return S_OK;
}

HRESULT SunxiVideoMft::EnsureDecoder(const GUID &profile, UINT w, UINT h)
{
    // Read the allocator hint once per DPB, including when a topology
    // sets it after SetOutputType. Never discard a reference to retry.
    const bool canReplace = !m_queued && m_held < 0 && m_refs[0] < 0 && m_refs[1] < 0;
    bool hint = m_boundByHint;
    if (!m_dpb || (m_checkHint && canReplace)) {
        hint = WantsEncoderBinding(w, h);
        if (hint != m_boundByHint) ReleaseDpb();
        m_checkHint = false;
    }
    HRESULT hr = CreateDecoder(profile, w, h, m_direct == 2 || hint);
    if (FAILED(hr) && hint && canReplace) {
        Log("encoder bind hint unavailable 0x%08lx, using decoder allocation", (unsigned long)hr);
        ReleaseDpb();
        hr = CreateDecoder(profile, w, h, false);
    }
    return hr;
}

HRESULT SunxiVideoMft::CreateDecoder(const GUID &profile, UINT w, UINT h, bool bound)
{
    HRESULT hr = EnsureDpb(w, h, bound);
    if (FAILED(hr)) return hr;
    if (m_decoder && IsEqualGUID(profile, m_decProfile) && w == m_decW && h == m_decH) return S_OK;
    ReleaseDecoder();
    D3D11_VIDEO_DECODER_DESC desc = {};
    desc.Guid = profile;
    desc.SampleWidth = w;
    desc.SampleHeight = h;
    desc.OutputFormat = DXGI_FORMAT_NV12;
    UINT n = 0;
    hr = m_vdev->GetVideoDecoderConfigCount(&desc, &n);
    if (SUCCEEDED(hr) && n == 0) hr = MF_E_UNSUPPORTED_FORMAT;
    D3D11_VIDEO_DECODER_CONFIG cfg = {};
    if (SUCCEEDED(hr)) hr = m_vdev->GetVideoDecoderConfig(&desc, 0, &cfg);
    if (SUCCEEDED(hr)) hr = m_vdev->CreateVideoDecoder(&desc, &cfg, &m_decoder);
    for (unsigned i = 0; SUCCEEDED(hr) && i < m_sliceCount; ++i) {
        if ((m_dpbH & 31u) && (i & 1u)) continue;
        D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vd = {};
        vd.DecodeProfile = profile;
        vd.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
        vd.Texture2D.ArraySlice = i;
        hr = m_vdev->CreateVideoDecoderOutputView(m_dpb, &vd, &m_views[i]);
    }
    if (FAILED(hr)) {
        Log("decoder %ux%u: 0x%08lx", w, h, (unsigned long)hr);
        ReleaseDecoder();
        return hr;
    }
    m_decProfile = profile;
    m_decW = w;
    m_decH = h;
    return S_OK;
}

/* A slice nothing holds: not a reference, not held for display, not queued. */
int SunxiVideoMft::FreeSlot() const
{
    for (unsigned s = 0; s < m_sliceCount; ++s) {
        const int i = (int)((m_nextSlot + s) % m_sliceCount);
        if ((m_dpbH & 31u) && (i & 1)) continue;
        bool busy = i == m_refs[0] || i == m_refs[1] || i == m_held;
        for (unsigned q = 0; q < m_queued; ++q) busy |= m_queue[q] == i;
        if (!busy && (!m_pins[i] || !m_pins[i]->Held())) return i;
    }
    return -1;
}

void SunxiVideoMft::Queue(int slot)
{
    if (slot >= 0 && m_queued < kQueue) m_queue[m_queued++] = slot;
}

/* ---- decoding ---- */

HRESULT SunxiVideoMft::PutBuffer(D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void *data, UINT size,
                                 D3D11_VIDEO_DECODER_BUFFER_DESC *descs, UINT *n)
{
    UINT cap = 0;
    void *p = nullptr;
    HRESULT hr = m_vctx->GetDecoderBuffer(m_decoder, type, &cap, &p);
    if (FAILED(hr)) return hr;
    if (cap < size) hr = MF_E_BUFFERTOOSMALL;
    else memcpy(p, data, size);
    const HRESULT r = m_vctx->ReleaseDecoderBuffer(m_decoder, type);
    if (SUCCEEDED(hr)) hr = r;
    if (FAILED(hr)) return hr;
    D3D11_VIDEO_DECODER_BUFFER_DESC &d = descs[(*n)++];
    memset(&d, 0, sizeof(d));
    d.BufferType = type;
    d.DataSize = size;
    return S_OK;
}

/* One picture into slice cur. */
HRESULT SunxiVideoMft::Execute(int cur, const Buf *bufs, unsigned count)
{
    LARGE_INTEGER start{}, begun{}, filled{}, submitted{}, ended{};
    if (m_timeDxva) QueryPerformanceCounter(&start);
    HRESULT hr = m_vctx->DecoderBeginFrame(m_decoder, m_views[cur], 0, nullptr);
    for (unsigned tries = 0; hr == E_PENDING && tries < 1000; ++tries) {
        SwitchToThread();
        hr = m_vctx->DecoderBeginFrame(m_decoder, m_views[cur], 0, nullptr);
    }
    if (FAILED(hr)) return hr;
    if (m_timeDxva) QueryPerformanceCounter(&begun);
    D3D11_VIDEO_DECODER_BUFFER_DESC descs[5];
    UINT n = 0;
    for (unsigned i = 0; SUCCEEDED(hr) && i < count; ++i)
        if (bufs[i].data) hr = PutBuffer(bufs[i].type, bufs[i].data, bufs[i].size, descs, &n);
    if (m_timeDxva) QueryPerformanceCounter(&filled);
    if (SUCCEEDED(hr)) hr = m_vctx->SubmitDecoderBuffers(m_decoder, n, descs);
    if (m_timeDxva) QueryPerformanceCounter(&submitted);
    const HRESULT e = m_vctx->DecoderEndFrame(m_decoder);
    if (m_timeDxva) {
        QueryPerformanceCounter(&ended);
        m_dxvaTimes[cur] = { UINT64(begun.QuadPart - start.QuadPart),
                             UINT64(filled.QuadPart - begun.QuadPart),
                             UINT64(submitted.QuadPart - filled.QuadPart),
                             UINT64(ended.QuadPart - submitted.QuadPart) };
    } else {
        m_dxvaTimes[cur] = {};
    }
    return SUCCEEDED(hr) ? e : hr;
}

/* Renegotiate the output type for a new picture size: the pictures of the old size go out
 * first (S_OK: something queued, call again), then MF_E_TRANSFORM_STREAM_CHANGE. */
HRESULT SunxiVideoMft::SizeChange(UINT w, UINT h)
{
    if (m_held >= 0) {
        Queue(m_held);
        m_held = -1;
        return S_OK;
    }
    Log("picture %u: size %ux%u (was %ux%u): stream change", m_pictures, w, h, m_width, m_height);
    SetPictureSize(w, h);
    SafeRelease(m_outType);
    ReleaseOutput();
    m_refs[0] = m_refs[1] = -1;
    return MF_E_TRANSFORM_STREAM_CHANGE;
}

void SunxiVideoMft::DoneWithPending()
{
    SafeRelease(m_pending);
    m_pos = 0;
    m_havePic = false;
}

/* Decode what is left of the pending sample. S_OK: done with it or something queued;
 * MF_E_TRANSFORM_STREAM_CHANGE; else an error (the sample is dropped). */
HRESULT SunxiVideoMft::DecodePending()
{
    HRESULT hr = CheckManagerDevice();
    if (FAILED(hr)) {
        DoneWithPending();
        return hr;
    }
    IMFMediaBuffer *in = nullptr;
    BYTE *data = nullptr;
    DWORD len = 0;
    hr = m_pending->ConvertToContiguousBuffer(&in);
    if (SUCCEEDED(hr)) hr = in->Lock(&data, nullptr, &len);
    if (FAILED(hr)) {
        SafeRelease(in);
        DoneWithPending();
        return hr;
    }
    hr = m_codec == kMjpeg ? DecodeMjpeg(data, len) : DecodeMpeg4(data, len);
    in->Unlock();
    SafeRelease(in);
    return hr;
}

HRESULT SunxiVideoMft::DecodeMjpeg(const BYTE *data, DWORD len)
{
    SUNXI_DXVA_PicParams_MJPEG pp;
    SUNXI_DXVA_QMatrix_MJPEG qm;
    SUNXI_DXVA_HuffmanTable_MJPEG ht;
    bool hasQm = false, hasHt = false;
    sunxi_mjpeg_chroma chroma = SUNXI_MJPEG_420;
    const int prc = sunxi_mjpeg_parse(data, len, &pp, &qm, &hasQm, &ht, &hasHt, &chroma);
    if (prc != SUNXI_DXVA_OK) {
        Log("picture %u (%lu bytes) dropped: %s", m_pictures++, (unsigned long)len,
            prc == SUNXI_DXVA_UNSUPPORTED ? "not baseline 8-bit 4:2:0 / 4:2:2 / 4:4:4 / grey" : "not a JPEG picture");
        DoneWithPending();
        return S_OK;
    }
    if (Align2(pp.width) != m_frameW || Align2(pp.height) != m_frameH) return SizeChange(pp.width, pp.height);
    const bool encoderSafe = pp.width == m_frameW && pp.height == m_frameH &&
        (!(m_frameH & 15u) || (pp.numComponents == 3 && chroma == SUNXI_MJPEG_420));
    if (m_direct == 2 && !encoderSafe) {
        DoneWithPending();
        return MF_E_INVALIDMEDIATYPE;
    }
    HRESULT hr = EnsureDecoder(*MjpegProfile(chroma), pp.width, pp.height);
    const int cur = FreeSlot();
    if (SUCCEEDED(hr) && cur < 0) hr = E_UNEXPECTED;
    if (SUCCEEDED(hr)) {
        m_encoderSafe[cur] = encoderSafe;
        pp.statusReportFeedbackNumber = ++m_feedback;
        const Buf bufs[] = {
            { D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &pp, sizeof(pp) },
            { D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, hasQm ? &qm : nullptr, sizeof(qm) },
            { kBufferHuffmanTable, hasHt ? &ht : nullptr, sizeof(ht) },
            { D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, data, len },
        };
        hr = Execute(cur, bufs, ARRAYSIZE(bufs));
    }
    if (FAILED(hr)) {
        Log("picture %u (%ux%u, %lu bytes): decode failed 0x%08lx", m_pictures, pp.width, pp.height,
            (unsigned long)len, (unsigned long)hr);
    } else {
        Queue(cur);
        m_nextSlot = (unsigned)cur + 1;
    }
    m_pictures++;
    DoneWithPending();
    return hr;
}

HRESULT SunxiVideoMft::DecodeMpeg4(const BYTE *data, DWORD len)
{
    while (!m_queued) {
        sunxi_mpeg4_picture *pic = m_pic;
        if (!m_havePic) {
            if (m_pos >= len) {
                DoneWithPending();
                return S_OK;
            }
            size_t used = 0;
            const int rc = sunxi_mpeg4_parse_picture(&m_parser, data + m_pos, len - m_pos, &used, pic);
            if (rc == 1) {   /* no picture left */
                DoneWithPending();
                return S_OK;
            }
            if (rc != SUNXI_DXVA_OK) {
                Log("sample %u, offset %zu: %s, rest of the sample dropped", m_samples, m_pos,
                    rc == SUNXI_DXVA_UNSUPPORTED ? "a VOP the engine cannot decode" : "corrupt");
                m_samples++;
                DoneWithPending();
                return S_OK;
            }
            m_picAt = m_pos;
            m_pos += used ? used : len - m_pos;
            m_havePic = true;
        }
        /* (an N-VOP has no size: the parser stops at vop_coded) */
        if (pic->coded && (Align2(pic->width) != m_frameW || Align2(pic->height) != m_frameH)) {
            const HRESULT hr = SizeChange(pic->width, pic->height);
            if (hr != S_OK) return hr;
            continue;   /* the held picture is queued: emit it first */
        }
        if (m_direct == 2 && pic->coded && (pic->width != m_frameW || pic->height != m_frameH)) {
            DoneWithPending();
            return MF_E_INVALIDMEDIATYPE;
        }
        m_havePic = false;
        const HRESULT hr = DecodeVop(pic, data + m_picAt + pic->offset);
        if (FAILED(hr)) {
            DoneWithPending();
            return hr;
        }
    }
    return S_OK;
}

/* One parsed VOP; queues what goes out in display order. */
HRESULT SunxiVideoMft::DecodeVop(const sunxi_mpeg4_picture *pic, const uint8_t *vop)
{
    const SUNXI_VE_MPEG4_PARAMS *v = &pic->v;
    const unsigned index = m_pictures++;
    if (!pic->coded) {
        /* N-VOP: the newest reference again (a DivX packed stream's placeholder: nothing) */
        if (!m_parser.divx_packed && m_refs[1] >= 0) {
            if (LowDelay()) Queue(m_refs[1]);
            else if (m_held >= 0) Queue(m_held), m_held = m_refs[1];
            else Queue(m_refs[1]);
        }
        return S_OK;
    }
    const bool isB = v->VopCodingType == SUNXI_VE_MPEG4_VOP_B;
    int fwd = -1, bwd = -1;
    if (v->VopCodingType != SUNXI_VE_MPEG4_VOP_I) fwd = m_refs[isB ? 0 : 1];
    if (isB) bwd = m_refs[1];
    if ((v->VopCodingType != SUNXI_VE_MPEG4_VOP_I && fwd < 0) || (isB && bwd < 0)) {
        Log("picture %u: no reference yet (after a flush?), skipped", index);
        return S_OK;
    }
    HRESULT hr = EnsureDecoder(kProfileMpeg4AdvSimpleNoGmc, pic->width, pic->height);
    if (FAILED(hr)) return hr;
    const int cur = FreeSlot();
    if (cur < 0) return E_UNEXPECTED;

    m_encoderSafe[cur] = pic->width == m_frameW && pic->height == m_frameH;
    SUNXI_DXVA_PicParams_MPEG4_PART2 pp;
    memset(&pp, 0, sizeof(pp));
    pp.short_video_header = v->ShortVideoHeader;
    pp.vop_coding_type = v->VopCodingType;
    pp.vop_quant = pic->packets[0].quantizer;
    pp.wDecodedPictureIndex = (USHORT)cur;
    pp.wDeblockedPictureIndex = SUNXI_DXVA_MPEG4_NONE;
    pp.wForwardRefPictureIndex = fwd >= 0 ? (USHORT)fwd : SUNXI_DXVA_MPEG4_NONE;
    pp.wBackwardRefPictureIndex = bwd >= 0 ? (USHORT)bwd : SUNXI_DXVA_MPEG4_NONE;
    pp.vop_time_increment_resolution = (USHORT)m_parser.time_res;
    pp.TRB[0] = v->Trb;
    pp.TRD[0] = v->Trd;
    pp.TRB[1] = v->TrbField / 2u;
    pp.TRD[1] = v->TrdField / 2u;
    pp.wPicFlagBitFields = (USHORT)((v->Interlaced << 2) | (v->QuantType << 3) | (v->QuarterSample << 4) |
                                    (v->ResyncMarkerDisable << 5) | (1u << 9) | (v->RoundingType << 10) |
                                    (v->IntraDcVlcThr << 11) | (v->TopFieldFirst << 14) |
                                    (v->AlternateVerticalScan << 15));
    pp.video_object_layer_verid = (UCHAR)m_parser.verid;
    pp.vop_width = (USHORT)pic->width;
    pp.vop_height = (USHORT)pic->height;
    pp.wSpriteBitFields = (USHORT)(m_parser.sprite_enable | (m_parser.warping_points << 2) |
                                   (m_parser.warping_accuracy << 8));
    pp.wFcodeBitFields = (UCHAR)(v->FcodeForward | (v->FcodeBackward << 3));
    pp.StatusReportFeedbackNumber = (USHORT)++m_feedback;
    if (v->ShortVideoHeader)   /* baseline H.263 / FLV1: the sunxi extension (sunxi_dxva_mpeg4.h) */
        pp.Reserved16BitsA = (USHORT)((v->H263Umv ? SUNXI_DXVA_MPEG4_EXT_H263_UMV : 0u) |
                                      (v->H263Pmv ? SUNXI_DXVA_MPEG4_EXT_H263_PMV : 0u) |
                                      (v->SorensonEscape ? SUNXI_DXVA_MPEG4_EXT_SORENSON_ESC : 0u));
    DXVA_QmatrixData qm;
    memset(&qm, 0, sizeof(qm));
    qm.bNewQmatrix[0] = qm.bNewQmatrix[1] = 1;
    for (int i = 0; i < 64; ++i) {
        qm.Qmatrix[0][i] = m_parser.intra[i];
        qm.Qmatrix[1][i] = m_parser.nonintra[i];
    }
    for (unsigned k = 0; k < pic->packet_count; ++k) {
        const sunxi_mpeg4_packet *pk = &pic->packets[k];
        DXVA_SliceInfo &s = m_slices[k];
        memset(&s, 0, sizeof(s));
        s.wHorizontalPosition = (WORD)(pk->first_mb % v->WidthInMbs);
        s.wVerticalPosition = (WORD)(pk->first_mb / v->WidthInMbs);
        s.dwSliceDataLocation = pk->start_bit / 8u;
        s.wMBbitOffset = (WORD)(pk->start_bit % 8u);
        s.wNumberMBsInSlice = pk->mb_count;
        s.wQuantizerScaleCode = pk->quantizer;
        s.dwSliceBitsInBuffer = pic->bytes * 8u - pk->start_bit;
    }
    /* The matrices change only with a VOL: sent with the first picture after each (the back end
     * keeps them), and always for quant_type 1, where they matter. */
    const bool sendQm = !m_sentQm || v->QuantType;
    const Buf bufs[] = {
        { D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &pp, sizeof(pp) },
        { D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, sendQm ? &qm : nullptr, sizeof(qm) },
        { D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, m_slices, (UINT)(pic->packet_count * sizeof(DXVA_SliceInfo)) },
        { D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, vop, pic->bytes },
    };
    hr = Execute(cur, bufs, ARRAYSIZE(bufs));
    if (FAILED(hr)) {
        Log("picture %u (type %u, %u bytes, %u packets): decode failed 0x%08lx", index,
            (unsigned)v->VopCodingType, pic->bytes, pic->packet_count, (unsigned long)hr);
        return S_OK;   /* dropped; the stream goes on */
    }
    m_sentQm = true;
    m_nextSlot = (unsigned)cur + 1;
    if (isB || !pic->reference) {
        Queue(cur);
        return S_OK;
    }
    m_refs[0] = m_refs[1];
    m_refs[1] = cur;
    if (LowDelay()) {
        Queue(cur);
    } else {
        if (m_held >= 0) Queue(m_held);
        m_held = cur;
    }
    return S_OK;
}
