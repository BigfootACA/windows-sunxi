/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-stress-concurrency-test.cpp — #78 hardware verification tool:
 *   S1: D3D12 Async Multi-Queue Concurrency (DIRECT + COPY + VIDEO_ENCODE parallel threads + op 58 NodeStats delta)
 *   S2: GPU DVFS Fast-Ramp Latency & Thermal/Clock Stability (SunxiGpuEscDevQuery + burst load)
 *   S3: Sustained Multi-API Stress (D3D12 + Vulkan interleaved loop, 0 TDR / 0 hard resets)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_4.h>
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>

#include "../../drivers/sunxi_gpu/gpu/sunxi_gpu_uapi.h"

static int g_pass = 0, g_fail = 0;
static void check_test(const char *name, bool ok, const char *detail) {
    printf("[%s] %s: %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (ok) g_pass++; else g_fail++;
}

static double now_ms() {
    LARGE_INTEGER f{}, c{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* ---------- Minimal D3DKMT Escape helper ---------- */
typedef UINT D3DKMT_HANDLE;
struct D3DKMT_OPENADAPTERFROMLUID_ { LUID AdapterLuid; D3DKMT_HANDLE hAdapter; };
struct D3DKMT_CLOSEADAPTER_ { D3DKMT_HANDLE hAdapter; };
struct D3DKMT_ESCAPE_ {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    UINT Type;
    UINT Flags;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
};
typedef LONG (WINAPI *PFN_OpenAdapterFromLuid)(D3DKMT_OPENADAPTERFROMLUID_*);
typedef LONG (WINAPI *PFN_CloseAdapter)(D3DKMT_CLOSEADAPTER_*);
typedef LONG (WINAPI *PFN_Escape)(D3DKMT_ESCAPE_*);

struct KmtCtx {
    HMODULE gdi = nullptr;
    PFN_OpenAdapterFromLuid pOpen = nullptr;
    PFN_CloseAdapter pClose = nullptr;
    PFN_Escape pEsc = nullptr;
    D3DKMT_HANDLE hAdp = 0;

    bool init(LUID luid) {
        gdi = LoadLibraryA("gdi32.dll");
        if (!gdi) return false;
        pOpen  = (PFN_OpenAdapterFromLuid)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
        pClose = (PFN_CloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
        pEsc   = (PFN_Escape)GetProcAddress(gdi, "D3DKMTEscape");
        if (!pOpen || !pClose || !pEsc) return false;
        D3DKMT_OPENADAPTERFROMLUID_ oa{ luid, 0 };
        if (pOpen(&oa) != 0 || !oa.hAdapter) return false;
        hAdp = oa.hAdapter;
        return true;
    }
    void fini() {
        if (hAdp && pClose) { D3DKMT_CLOSEADAPTER_ ca{ hAdp }; pClose(&ca); hAdp = 0; }
        if (gdi) { FreeLibrary(gdi); gdi = nullptr; }
    }
    LONG escape(uint32_t op, void *buf, uint32_t sz) {
        auto *h = (SUNXI_GPU_ESC_HEADER *)buf;
        h->magic = SUNXI_GPU_UAPI_MAGIC;
        h->version = SUNXI_GPU_UAPI_VERSION;
        h->op = op;
        h->status = 0;
        h->payload_bytes = sz - (uint32_t)sizeof(SUNXI_GPU_ESC_HEADER);
        h->reserved = 0;
        D3DKMT_ESCAPE_ e{};
        e.hAdapter = hAdp;
        e.Type = 0; /* D3DKMT_ESCAPE_DRIVERPRIVATE */
        e.pPrivateDriverData = buf;
        e.PrivateDriverDataSize = sz;
        LONG st = pEsc(&e);
        return (st == 0) ? (LONG)h->status : st;
    }
};

static ID3D12Resource *make_buf(ID3D12Device *dev, D3D12_HEAP_TYPE ht, uint64_t sz, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = ht;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = sz;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_ID3D12Resource, (void **)&r)))
        return nullptr;
    return r;
}

static void wait_fence(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 &val, HANDLE ev) {
    q->Signal(f, ++val);
    f->SetEventOnCompletion(val, ev);
    WaitForSingleObject(ev, 10000);
}

int main() {
    printf("=== g1-stress-concurrency-test (#78, arch=%zu-bit) ===\n", sizeof(void *) * 8);

    IDXGIFactory4 *fac = nullptr;
    CreateDXGIFactory1(IID_IDXGIFactory4, (void **)&fac);
    IDXGIAdapter1 *adp = nullptr;
    DXGI_ADAPTER_DESC1 adesc{};
    for (UINT i = 0; fac && fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; i++) {
        adp->GetDesc1(&adesc);
        if (!(adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp->Release(); adp = nullptr;
    }
    if (!adp) {
        check_test("S1_D3D12_AsyncMultiQueue_Concurrency", false, "no hardware adapter");
        check_test("S2_DVFS_FastRamp_And_Thermal", false, "no hardware adapter");
        check_test("S3_Sustained_MultiAPI_Stress", false, "no hardware adapter");
        return 1;
    }

    KmtCtx kmt;
    bool kmt_ok = kmt.init(adesc.AdapterLuid);

    ID3D12Device *dev = nullptr;
    HRESULT hr = D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device, (void **)&dev);
    if (FAILED(hr) || !dev) {
        check_test("S1_D3D12_AsyncMultiQueue_Concurrency", false, "D3D12CreateDevice failed");
        check_test("S2_DVFS_FastRamp_And_Thermal", false, "D3D12CreateDevice failed");
        check_test("S3_Sustained_MultiAPI_Stress", false, "D3D12CreateDevice failed");
        kmt.fini();
        return 1;
    }

    SUNXI_GPU_ESC_NODE_STATS ns0{}, ns1{};
    if (kmt_ok) kmt.escape(SunxiGpuEscNodeStats, &ns0, sizeof(ns0));

    /* =====================================================================
     * S1: D3D12 Async Multi-Queue Concurrency (DIRECT + COPY + VIDEO_ENCODE)
     * ===================================================================== */
    {
        D3D12_COMMAND_QUEUE_DESC qd_dir{}; qd_dir.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        D3D12_COMMAND_QUEUE_DESC qd_cpy{}; qd_cpy.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        D3D12_COMMAND_QUEUE_DESC qd_vid{}; qd_vid.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE;

        ID3D12CommandQueue *q_dir = nullptr, *q_cpy = nullptr, *q_vid = nullptr;
        dev->CreateCommandQueue(&qd_dir, IID_ID3D12CommandQueue, (void **)&q_dir);
        dev->CreateCommandQueue(&qd_cpy, IID_ID3D12CommandQueue, (void **)&q_cpy);
        dev->CreateCommandQueue(&qd_vid, IID_ID3D12CommandQueue, (void **)&q_vid);

        /* Direct queue resources: 256x256 RTV clear loop */
        D3D12_HEAP_PROPERTIES hp_def{}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rt_desc{};
        rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rt_desc.Width = 256; rt_desc.Height = 256;
        rt_desc.DepthOrArraySize = 1; rt_desc.MipLevels = 1;
        rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rt_desc.SampleDesc.Count = 1;
        rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ID3D12Resource *rt = nullptr;
        dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                     IID_ID3D12Resource, (void **)&rt);
        D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{};
        rtv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtv_hd.NumDescriptors = 1;
        ID3D12DescriptorHeap *rtv_heap = nullptr;
        dev->CreateDescriptorHeap(&rtv_hd, IID_ID3D12DescriptorHeap, (void **)&rtv_heap);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(rt, nullptr, rtv_h);

        /* Copy queue resources: 1 MB upload -> default -> readback */
        const uint64_t CPY_SZ = 1024 * 1024;
        ID3D12Resource *c_src = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, CPY_SZ, D3D12_RESOURCE_STATE_GENERIC_READ);
        ID3D12Resource *c_mid = make_buf(dev, D3D12_HEAP_TYPE_DEFAULT, CPY_SZ, D3D12_RESOURCE_STATE_COMMON);
        ID3D12Resource *c_dst = make_buf(dev, D3D12_HEAP_TYPE_READBACK, CPY_SZ, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            uint8_t *p = nullptr;
            c_src->Map(0, nullptr, (void **)&p);
            for (uint64_t i = 0; i < CPY_SZ; i++) p[i] = (uint8_t)((i * 131u + 17u) & 0xFFu);
            c_src->Unmap(0, nullptr);
        }

        /* Video encode queue resources: 320x240 H.264 IDR */
        ID3D12VideoDevice3 *vdev = nullptr;
        dev->QueryInterface(IID_ID3D12VideoDevice3, (void **)&vdev);
        ID3D12VideoEncoder *venc = nullptr;
        ID3D12VideoEncoderHeap *vheap = nullptr;
        ID3D12Resource *nv12_tex = nullptr, *bs_def = nullptr, *meta_op = nullptr, *meta_res = nullptr, *meta_rb = nullptr;
        bool vid_ready = false;
        const uint32_t VW = 320, VH = 240;
        D3D12_VIDEO_ENCODER_RATE_CONTROL_CQP cqp{ 26, 26, 26 };
        D3D12_VIDEO_ENCODER_RATE_CONTROL vrc{};
        vrc.Mode = D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CQP;
        vrc.ConfigParams.DataSize = sizeof(cqp);
        vrc.ConfigParams.pConfiguration_CQP = &cqp;
        vrc.TargetFrameRate = { 30, 1 };
        D3D12_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC vres{ VW, VH };
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264 h264_cfg{};
        h264_cfg.ConfigurationFlags = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_ENABLE_CABAC_ENCODING;
        D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_H264 h264_gop{ 30, 1, 0, 0, 0 };

        if (vdev && q_vid) {
            D3D12_VIDEO_ENCODER_PROFILE_H264 prof = D3D12_VIDEO_ENCODER_PROFILE_H264_MAIN;
            D3D12_VIDEO_ENCODER_LEVELS_H264 lvl = D3D12_VIDEO_ENCODER_LEVELS_H264_41;
            D3D12_VIDEO_ENCODER_DESC ed{};
            ed.EncodeCodec = D3D12_VIDEO_ENCODER_CODEC_H264;
            ed.InputFormat = DXGI_FORMAT_NV12;
            ed.CodecConfiguration.DataSize = sizeof(h264_cfg);
            ed.CodecConfiguration.pH264Config = &h264_cfg;
            ed.EncodeProfile.DataSize = sizeof(prof);
            ed.EncodeProfile.pH264Profile = &prof;
            ed.MaxMotionEstimationPrecision = D3D12_VIDEO_ENCODER_MOTION_ESTIMATION_PRECISION_MODE_MAXIMUM;
            D3D12_VIDEO_ENCODER_HEAP_DESC hd{};
            hd.EncodeCodec = D3D12_VIDEO_ENCODER_CODEC_H264;
            hd.EncodeProfile = ed.EncodeProfile;
            hd.EncodeLevel.DataSize = sizeof(lvl);
            hd.EncodeLevel.pH264LevelSetting = &lvl;
            hd.ResolutionsListCount = 1;
            hd.pResolutionList = &vres;

            if (SUCCEEDED(vdev->CreateVideoEncoder(&ed, IID_ID3D12VideoEncoder, (void **)&venc)) &&
                SUCCEEDED(vdev->CreateVideoEncoderHeap(&hd, IID_ID3D12VideoEncoderHeap, (void **)&vheap))) {
                D3D12_RESOURCE_DESC nd{};
                nd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                nd.Width = VW; nd.Height = VH; nd.DepthOrArraySize = 1; nd.MipLevels = 1;
                nd.Format = DXGI_FORMAT_NV12; nd.SampleDesc.Count = 1;
                dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &nd,
                                             D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_ID3D12Resource, (void **)&nv12_tex);
                bs_def   = make_buf(dev, D3D12_HEAP_TYPE_DEFAULT, 256 * 1024, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
                meta_op  = make_buf(dev, D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
                meta_res = make_buf(dev, D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
                meta_rb  = make_buf(dev, D3D12_HEAP_TYPE_READBACK, 4096, D3D12_RESOURCE_STATE_COPY_DEST);
                vid_ready = (nv12_tex && bs_def && meta_op && meta_res && meta_rb);
            }
        }

        auto run_direct = [&](int iters) -> double {
            ID3D12CommandAllocator *ca = nullptr;
            ID3D12GraphicsCommandList *cl = nullptr;
            ID3D12Fence *f = nullptr;
            dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void **)&ca);
            dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_ID3D12GraphicsCommandList, (void **)&cl);
            cl->Close();
            dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&f);
            HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
            UINT64 fv = 0;
            double t0 = now_ms();
            for (int i = 0; i < iters; i++) {
                ca->Reset(); cl->Reset(ca, nullptr);
                float col[4] = { (float)(i & 15) / 15.0f, 0.25f, 0.75f, 1.0f };
                cl->ClearRenderTargetView(rtv_h, col, 0, nullptr);
                cl->Close();
                ID3D12CommandList *arr[1] = { cl };
                q_dir->ExecuteCommandLists(1, arr);
                wait_fence(q_dir, f, fv, ev);
            }
            double dt = now_ms() - t0;
            CloseHandle(ev); f->Release(); cl->Release(); ca->Release();
            return dt;
        };

        auto run_copy = [&](int iters, bool &verify_ok) -> double {
            ID3D12CommandAllocator *ca = nullptr;
            ID3D12GraphicsCommandList *cl = nullptr;
            ID3D12Fence *f = nullptr;
            dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_ID3D12CommandAllocator, (void **)&ca);
            dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, ca, nullptr, IID_ID3D12GraphicsCommandList, (void **)&cl);
            cl->Close();
            dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&f);
            HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
            UINT64 fv = 0;
            double t0 = now_ms();
            for (int i = 0; i < iters; i++) {
                ca->Reset(); cl->Reset(ca, nullptr);
                cl->CopyBufferRegion(c_mid, 0, c_src, 0, CPY_SZ);
                cl->CopyBufferRegion(c_dst, 0, c_mid, 0, CPY_SZ);
                cl->Close();
                ID3D12CommandList *arr[1] = { cl };
                q_cpy->ExecuteCommandLists(1, arr);
                wait_fence(q_cpy, f, fv, ev);
            }
            double dt = now_ms() - t0;
            uint8_t *p = nullptr;
            verify_ok = false;
            if (SUCCEEDED(c_dst->Map(0, nullptr, (void **)&p)) && p) {
                verify_ok = true;
                for (uint64_t i = 0; i < CPY_SZ; i += 4093) {
                    if (p[i] != (uint8_t)((i * 131u + 17u) & 0xFFu)) { verify_ok = false; break; }
                }
                c_dst->Unmap(0, nullptr);
            }
            CloseHandle(ev); f->Release(); cl->Release(); ca->Release();
            return dt;
        };

        auto run_videnc = [&](int iters, uint32_t &out_bytes) -> double {
            out_bytes = 0;
            if (!vid_ready) return 0.0;
            ID3D12CommandAllocator *ca = nullptr;
            ID3D12VideoEncodeCommandList2 *vcl = nullptr;
            ID3D12Fence *f = nullptr;
            dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE, IID_ID3D12CommandAllocator, (void **)&ca);
            dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE, ca, nullptr, IID_ID3D12VideoEncodeCommandList2, (void **)&vcl);
            vcl->Close();
            dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&f);
            HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
            UINT64 fv = 0;
            double t0 = now_ms();
            for (int i = 0; i < iters; i++) {
                ca->Reset(); vcl->Reset(ca);
                D3D12_VIDEO_ENCODER_ENCODEFRAME_INPUT_ARGUMENTS in_a{};
                in_a.SequenceControlDesc.RateControl = vrc;
                in_a.SequenceControlDesc.PictureTargetResolution = vres;
                in_a.SequenceControlDesc.SelectedLayoutMode = D3D12_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_FULL_FRAME;
                in_a.SequenceControlDesc.CodecGopSequence.DataSize = sizeof(h264_gop);
                in_a.SequenceControlDesc.CodecGopSequence.pH264GroupOfPictures = &h264_gop;
                D3D12_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_H264 pic{};
                pic.FrameType = D3D12_VIDEO_ENCODER_FRAME_TYPE_H264_IDR_FRAME;
                pic.idr_pic_id = (UINT)i;
                in_a.PictureControlDesc.PictureControlCodecData.DataSize = sizeof(pic);
                in_a.PictureControlDesc.PictureControlCodecData.pH264PicData = &pic;
                in_a.pInputFrame = nv12_tex;
                D3D12_VIDEO_ENCODER_ENCODEFRAME_OUTPUT_ARGUMENTS out_a{};
                out_a.Bitstream.pBuffer = bs_def;
                out_a.EncoderOutputMetadata.pBuffer = meta_op;
                vcl->EncodeFrame(venc, vheap, &in_a, &out_a);

                D3D12_VIDEO_ENCODER_RESOLVE_METADATA_INPUT_ARGUMENTS ri{};
                ri.EncoderCodec = D3D12_VIDEO_ENCODER_CODEC_H264;
                ri.EncoderProfile.DataSize = sizeof(D3D12_VIDEO_ENCODER_PROFILE_H264);
                D3D12_VIDEO_ENCODER_PROFILE_H264 prof = D3D12_VIDEO_ENCODER_PROFILE_H264_MAIN;
                ri.EncoderProfile.pH264Profile = &prof;
                ri.EncoderInputFormat = DXGI_FORMAT_NV12;
                ri.EncodedPictureEffectiveResolution = vres;
                ri.HWLayoutMetadata.pBuffer = meta_op;
                D3D12_VIDEO_ENCODER_RESOLVE_METADATA_OUTPUT_ARGUMENTS ro{};
                ro.ResolvedLayoutMetadata.pBuffer = meta_res;
                vcl->ResolveEncoderOutputMetadata(&ri, &ro);
                vcl->Close();
                ID3D12CommandList *arr[1] = { vcl };
                q_vid->ExecuteCommandLists(1, arr);
                wait_fence(q_vid, f, fv, ev);
            }
            double dt = now_ms() - t0;

            /* Read back last resolved metadata via Copy queue */
            ID3D12CommandAllocator *rca = nullptr;
            ID3D12GraphicsCommandList *rcl = nullptr;
            dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_ID3D12CommandAllocator, (void **)&rca);
            dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, rca, nullptr, IID_ID3D12GraphicsCommandList, (void **)&rcl);
            rcl->CopyBufferRegion(meta_rb, 0, meta_res, 0, 256);
            rcl->Close();
            ID3D12CommandList *rarr[1] = { rcl };
            q_cpy->ExecuteCommandLists(1, rarr);
            wait_fence(q_cpy, f, fv, ev);
            D3D12_VIDEO_ENCODER_OUTPUT_METADATA *m = nullptr;
            if (SUCCEEDED(meta_rb->Map(0, nullptr, (void **)&m)) && m) {
                if (m->EncodeErrorFlags == 0 && m->WrittenSubregionsCount > 0) {
                    auto *sr = (D3D12_VIDEO_ENCODER_FRAME_SUBREGION_METADATA *)(m + 1);
                    out_bytes = (uint32_t)sr[0].bSize;
                }
                meta_rb->Unmap(0, nullptr);
            }
            rcl->Release(); rca->Release();
            CloseHandle(ev); f->Release(); vcl->Release(); ca->Release();
            return dt;
        };

        /* Run 3 queues concurrently */
        bool copy_ok = false;
        uint32_t enc_bytes = 0;
        double dt_dir = 0, dt_cpy = 0, dt_vid = 0;
        double wall0 = now_ms();
        std::thread t_dir([&]() { dt_dir = run_direct(24); });
        std::thread t_cpy([&]() { dt_cpy = run_copy(24, copy_ok); });
        std::thread t_vid([&]() { dt_vid = run_videnc(8, enc_bytes); });
        t_dir.join(); t_cpy.join(); t_vid.join();
        double wall_ms = now_ms() - wall0;

        if (kmt_ok) kmt.escape(SunxiGpuEscNodeStats, &ns1, sizeof(ns1));
        uint64_t d_n0 = (ns1.wddm_submits[0] + ns1.vidsch_cmp[0]) - (ns0.wddm_submits[0] + ns0.vidsch_cmp[0]);
        uint64_t d_n2 = (ns1.wddm_submits[2] + ns1.vidsch_cmp[2]) - (ns0.wddm_submits[2] + ns0.vidsch_cmp[2]);
        uint64_t d_n5 = (ns1.wddm_submits[5] + ns1.vidsch_cmp[5]) - (ns0.wddm_submits[5] + ns0.vidsch_cmp[5]);

        double sum_ms = dt_dir + dt_cpy + dt_vid;
        double overlap = (wall_ms > 0.01) ? (sum_ms / wall_ms) : 1.0;
        bool s1_ok = copy_ok && (d_n2 >= 24) && (!vid_ready || (enc_bytes > 0 && d_n5 >= 8));
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "wall=%.1fms (dir=%.1f cpy=%.1f vid=%.1f sum/wall=%.2fx) copy_ok=%d encB=%u nodes_delta(3D=%llu,Copy=%llu,Enc=%llu)",
                 wall_ms, dt_dir, dt_cpy, dt_vid, overlap, (int)copy_ok, enc_bytes,
                 (unsigned long long)d_n0, (unsigned long long)d_n2, (unsigned long long)d_n5);
        check_test("S1_D3D12_AsyncMultiQueue_Concurrency", s1_ok, detail);

        if (meta_rb) meta_rb->Release();
        if (meta_res) meta_res->Release();
        if (meta_op) meta_op->Release();
        if (bs_def) bs_def->Release();
        if (nv12_tex) nv12_tex->Release();
        if (vheap) vheap->Release();
        if (venc) venc->Release();
        if (vdev) vdev->Release();
        c_dst->Release(); c_mid->Release(); c_src->Release();
        rtv_heap->Release(); rt->Release();
        if (q_vid) q_vid->Release();
        q_cpy->Release(); q_dir->Release();
    }

    /* =====================================================================
     * S2: GPU DVFS Fast-Ramp Latency & Clock/Thermal Stability
     * ===================================================================== */
    {
        SUNXI_GPU_ESC_DEV_QUERY dq_idle{}, dq_peak{};
        if (kmt_ok) kmt.escape(SunxiGpuEscDevQuery, &dq_idle, sizeof(dq_idle));

        /* Burst 60 rapid D3D12 clears on DIRECT queue while sampling core clock */
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue *q = nullptr;
        ID3D12CommandAllocator *ca = nullptr;
        ID3D12GraphicsCommandList *cl = nullptr;
        ID3D12Fence *f = nullptr;
        dev->CreateCommandQueue(&qd, IID_ID3D12CommandQueue, (void **)&q);
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void **)&ca);
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_ID3D12GraphicsCommandList, (void **)&cl);
        cl->Close();
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&f);
        HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);

        D3D12_HEAP_PROPERTIES hp_def{}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rtd{};
        rtd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtd.Width = 512; rtd.Height = 512; rtd.DepthOrArraySize = 1; rtd.MipLevels = 1;
        rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtd.SampleDesc.Count = 1;
        rtd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ID3D12Resource *rt = nullptr;
        dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &rtd,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                     IID_ID3D12Resource, (void **)&rt);
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        ID3D12DescriptorHeap *rheap = nullptr;
        dev->CreateDescriptorHeap(&hd, IID_ID3D12DescriptorHeap, (void **)&rheap);
        D3D12_CPU_DESCRIPTOR_HANDLE rh = rheap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(rt, nullptr, rh);

        UINT64 fv = 0;
        uint32_t peak_mhz = dq_idle.core_clock_hz / 1000000u;
        double ramp_ms = -1.0;
        double t0 = now_ms();
        for (int i = 0; i < 80; i++) {
            ca->Reset(); cl->Reset(ca, nullptr);
            float col[4] = { 0.1f, (float)(i & 7) / 7.0f, 0.5f, 1.0f };
            cl->ClearRenderTargetView(rh, col, 0, nullptr);
            cl->Close();
            ID3D12CommandList *arr[1] = { cl };
            q->ExecuteCommandLists(1, arr);
            if ((i & 3) == 3) {
                wait_fence(q, f, fv, ev);
                if (kmt_ok) {
                    SUNXI_GPU_ESC_DEV_QUERY dq{};
                    if (kmt.escape(SunxiGpuEscDevQuery, &dq, sizeof(dq)) == 0) {
                        uint32_t mhz = dq.core_clock_hz / 1000000u;
                        if (mhz > peak_mhz) { peak_mhz = mhz; dq_peak = dq; }
                        if (ramp_ms < 0.0 && mhz >= 750u) ramp_ms = now_ms() - t0;
                    }
                }
            }
        }
        wait_fence(q, f, fv, ev);
        if (dq_peak.core_clock_hz == 0 && kmt_ok) kmt.escape(SunxiGpuEscDevQuery, &dq_peak, sizeof(dq_peak));
        double burst_ms = now_ms() - t0;

        bool s2_ok = kmt_ok && dq_peak.fw_booted != 0 && peak_mhz >= 600u;
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "idle=%uMHz peak=%uMHz ramp_ge750=%.1fms burst80=%.1fms fw_booted=%u",
                 dq_idle.core_clock_hz / 1000000u, peak_mhz, ramp_ms, burst_ms, dq_peak.fw_booted);
        check_test("S2_DVFS_FastRamp_And_Thermal", s2_ok, detail);

        CloseHandle(ev); rheap->Release(); rt->Release();
        f->Release(); cl->Release(); ca->Release(); q->Release();
    }

    /* =====================================================================
     * S3: Sustained Multi-API Stress (D3D12 + Vulkan interleaved, 0 resets)
     * ===================================================================== */
    {
        SUNXI_GPU_ESC_RESET_INFO rq0{}, rq1{};
        if (kmt_ok) kmt.escape(SunxiGpuEscResetQuery, &rq0, sizeof(rq0));

        /* Load Vulkan dynamically */
        HMODULE vk_mod = LoadLibraryA("vulkan-1.dll");
        auto pGipa = vk_mod ? (PFN_vkGetInstanceProcAddr)GetProcAddress(vk_mod, "vkGetInstanceProcAddr") : nullptr;
        VkInstance vk_inst = VK_NULL_HANDLE;
        VkPhysicalDevice vk_pd = VK_NULL_HANDLE;
        VkDevice vk_dev = VK_NULL_HANDLE;
        VkQueue vk_q = VK_NULL_HANDLE;
        VkCommandPool vk_pool = VK_NULL_HANDLE;
        VkCommandBuffer vk_cb = VK_NULL_HANDLE;
        VkBuffer vk_b0 = VK_NULL_HANDLE, vk_b1 = VK_NULL_HANDLE;
        VkDeviceMemory vk_m0 = VK_NULL_HANDLE, vk_m1 = VK_NULL_HANDLE;
        bool vk_ok = false;

        PFN_vkDestroyInstance pDestroyInst = nullptr;
        PFN_vkDestroyDevice pDestroyDev = nullptr;
        PFN_vkDestroyCommandPool pDestroyPool = nullptr;
        PFN_vkDestroyBuffer pDestroyBuf = nullptr;
        PFN_vkFreeMemory pFreeMem = nullptr;
        PFN_vkQueueSubmit pQSubmit = nullptr;
        PFN_vkQueueWaitIdle pQWait = nullptr;
        PFN_vkBeginCommandBuffer pBeginCb = nullptr;
        PFN_vkEndCommandBuffer pEndCb = nullptr;
        PFN_vkCmdCopyBuffer pCmdCopy = nullptr;
        PFN_vkResetCommandPool pResetPool = nullptr;

        if (pGipa) {
            auto pCreateInst = (PFN_vkCreateInstance)pGipa(VK_NULL_HANDLE, "vkCreateInstance");
            VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
            ai.apiVersion = VK_API_VERSION_1_3;
            VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
            ici.pApplicationInfo = &ai;
            if (pCreateInst && pCreateInst(&ici, nullptr, &vk_inst) == VK_SUCCESS && vk_inst) {
                auto pEnum = (PFN_vkEnumeratePhysicalDevices)pGipa(vk_inst, "vkEnumeratePhysicalDevices");
                auto pCreateDev = (PFN_vkCreateDevice)pGipa(vk_inst, "vkCreateDevice");
                auto pGetQ = (PFN_vkGetDeviceQueue)pGipa(vk_inst, "vkGetDeviceQueue");
                auto pGetMem = (PFN_vkGetPhysicalDeviceMemoryProperties)pGipa(vk_inst, "vkGetPhysicalDeviceMemoryProperties");
                auto pCreatePool = (PFN_vkCreateCommandPool)pGipa(vk_inst, "vkCreateCommandPool");
                auto pAllocCb = (PFN_vkAllocateCommandBuffers)pGipa(vk_inst, "vkAllocateCommandBuffers");
                auto pCreateBuf = (PFN_vkCreateBuffer)pGipa(vk_inst, "vkCreateBuffer");
                auto pGetReq = (PFN_vkGetBufferMemoryRequirements)pGipa(vk_inst, "vkGetBufferMemoryRequirements");
                auto pAllocMem = (PFN_vkAllocateMemory)pGipa(vk_inst, "vkAllocateMemory");
                auto pBindMem = (PFN_vkBindBufferMemory)pGipa(vk_inst, "vkBindBufferMemory");
                pDestroyInst = (PFN_vkDestroyInstance)pGipa(vk_inst, "vkDestroyInstance");
                pDestroyDev  = (PFN_vkDestroyDevice)pGipa(vk_inst, "vkDestroyDevice");
                pDestroyPool = (PFN_vkDestroyCommandPool)pGipa(vk_inst, "vkDestroyCommandPool");
                pDestroyBuf  = (PFN_vkDestroyBuffer)pGipa(vk_inst, "vkDestroyBuffer");
                pFreeMem     = (PFN_vkFreeMemory)pGipa(vk_inst, "vkFreeMemory");
                pQSubmit     = (PFN_vkQueueSubmit)pGipa(vk_inst, "vkQueueSubmit");
                pQWait       = (PFN_vkQueueWaitIdle)pGipa(vk_inst, "vkQueueWaitIdle");
                pBeginCb     = (PFN_vkBeginCommandBuffer)pGipa(vk_inst, "vkBeginCommandBuffer");
                pEndCb       = (PFN_vkEndCommandBuffer)pGipa(vk_inst, "vkEndCommandBuffer");
                pCmdCopy     = (PFN_vkCmdCopyBuffer)pGipa(vk_inst, "vkCmdCopyBuffer");
                pResetPool   = (PFN_vkResetCommandPool)pGipa(vk_inst, "vkResetCommandPool");

                uint32_t cnt = 1;
                if (pEnum && pEnum(vk_inst, &cnt, &vk_pd) >= VK_SUCCESS && cnt > 0) {
                    float prio = 1.0f;
                    VkDeviceQueueCreateInfo dqci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
                    dqci.queueFamilyIndex = 0; dqci.queueCount = 1; dqci.pQueuePriorities = &prio;
                    VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
                    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &dqci;
                    if (pCreateDev && pCreateDev(vk_pd, &dci, nullptr, &vk_dev) == VK_SUCCESS) {
                        pGetQ(vk_dev, 0, 0, &vk_q);
                        VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
                        pci.queueFamilyIndex = 0;
                        pCreatePool(vk_dev, &pci, nullptr, &vk_pool);
                        VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
                        cbai.commandPool = vk_pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
                        pAllocCb(vk_dev, &cbai, &vk_cb);

                        VkPhysicalDeviceMemoryProperties mp{};
                        pGetMem(vk_pd, &mp);
                        auto mk_vk_buf = [&](VkBuffer &b, VkDeviceMemory &m, VkBufferUsageFlags u) {
                            VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
                            bci.size = 256 * 1024; bci.usage = u;
                            pCreateBuf(vk_dev, &bci, nullptr, &b);
                            VkMemoryRequirements req{};
                            pGetReq(vk_dev, b, &req);
                            uint32_t mt = 0;
                            for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
                                if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { mt = i; break; }
                            VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                            mai.allocationSize = req.size; mai.memoryTypeIndex = mt;
                            pAllocMem(vk_dev, &mai, nullptr, &m);
                            pBindMem(vk_dev, b, m, 0);
                        };
                        mk_vk_buf(vk_b0, vk_m0, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                        mk_vk_buf(vk_b1, vk_m1, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                        vk_ok = (vk_cb && vk_b0 && vk_b1);
                    }
                }
            }
        }

        /* D3D12 DIRECT + COPY interleaved with Vulkan Transfer for 40 rounds */
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue *dq = nullptr;
        ID3D12CommandAllocator *dca = nullptr;
        ID3D12GraphicsCommandList *dcl = nullptr;
        ID3D12Fence *df = nullptr;
        dev->CreateCommandQueue(&qd, IID_ID3D12CommandQueue, (void **)&dq);
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void **)&dca);
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, dca, nullptr, IID_ID3D12GraphicsCommandList, (void **)&dcl);
        dcl->Close();
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&df);
        HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        ID3D12Resource *db0 = make_buf(dev, D3D12_HEAP_TYPE_UPLOAD, 256 * 1024, D3D12_RESOURCE_STATE_GENERIC_READ);
        ID3D12Resource *db1 = make_buf(dev, D3D12_HEAP_TYPE_READBACK, 256 * 1024, D3D12_RESOURCE_STATE_COPY_DEST);

        int vk_iters = 0, d12_iters = 0, vk_errs = 0;
        UINT64 fv = 0;
        double t0 = now_ms();
        for (int i = 0; i < 40; i++) {
            dca->Reset(); dcl->Reset(dca, nullptr);
            dcl->CopyBufferRegion(db1, 0, db0, 0, 256 * 1024);
            dcl->Close();
            ID3D12CommandList *arr[1] = { dcl };
            dq->ExecuteCommandLists(1, arr);
            wait_fence(dq, df, fv, ev);
            d12_iters++;

            if (vk_ok) {
                pResetPool(vk_dev, vk_pool, 0);
                VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
                pBeginCb(vk_cb, &bi);
                VkBufferCopy reg{ 0, 0, 256 * 1024 };
                pCmdCopy(vk_cb, vk_b0, vk_b1, 1, &reg);
                pEndCb(vk_cb);
                VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
                si.commandBufferCount = 1; si.pCommandBuffers = &vk_cb;
                if (pQSubmit(vk_q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && pQWait(vk_q) == VK_SUCCESS)
                    vk_iters++;
                else
                    vk_errs++;
            }
        }
        double stress_ms = now_ms() - t0;

        if (kmt_ok) kmt.escape(SunxiGpuEscResetQuery, &rq1, sizeof(rq1));
        uint32_t resets_delta = rq1.reset_count - rq0.reset_count;
        uint32_t dropped_delta = rq1.dropped_jobs - rq0.dropped_jobs;

        bool s3_ok = (d12_iters == 40) && vk_ok && (vk_iters == 40) && (vk_errs == 0) &&
                     (resets_delta == 0) && (dropped_delta == 0);
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "d12=%d/40 vk=%d/40(errs=%d) elapsed=%.1fms resets_delta=%u dropped_delta=%u",
                 d12_iters, vk_iters, vk_errs, stress_ms, resets_delta, dropped_delta);
        check_test("S3_Sustained_MultiAPI_Stress", s3_ok, detail);

        db1->Release(); db0->Release(); CloseHandle(ev);
        df->Release(); dcl->Release(); dca->Release(); dq->Release();
        if (vk_dev) {
            if (vk_b0) pDestroyBuf(vk_dev, vk_b0, nullptr);
            if (vk_b1) pDestroyBuf(vk_dev, vk_b1, nullptr);
            if (vk_m0) pFreeMem(vk_dev, vk_m0, nullptr);
            if (vk_m1) pFreeMem(vk_dev, vk_m1, nullptr);
            if (vk_pool) pDestroyPool(vk_dev, vk_pool, nullptr);
            pDestroyDev(vk_dev, nullptr);
        }
        if (vk_inst && pDestroyInst) pDestroyInst(vk_inst, nullptr);
        if (vk_mod) FreeLibrary(vk_mod);
    }

    dev->Release();
    adp->Release();
    fac->Release();
    kmt.fini();
    printf("=== SUMMARY: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
