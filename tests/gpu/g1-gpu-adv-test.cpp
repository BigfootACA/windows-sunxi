/* SPDX-License-Identifier: MIT */
/*
 * g1-gpu-adv-test.cpp — CM-A7 hardware verification for:
 *   T1/T2: DE352 AWonder 1.1 (Deband, Sharp LTI/PEAK, SNR, CDC 17x17x17 3D LUT, FCM)
 *          MMIO programming, readback, RTWB health, and clean RESET_BYPASS
 *   T3:    D3D12 Shader Model 6.5 + DoubleOps + Int64Ops + 16-bit MinPrecision
 *   T4:    D3D12 Native Video Decode (ID3D12VideoDevice, 8 Cedar VE profiles,
 *          VideoDecoder/Heap, VIDEO_DECODE CommandQueue Node 3 + DecodeFrame)
 *   T5:    D3D12 Native Video Process (ID3D12VideoProcessor, VIDEO_PROCESS Queue
 *          Node 4, NV12 -> BGRA8 BT.709 2x scale pixel-exact verification)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxva.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <vector>

#include "sunxi_gpu_uapi.h"
#include "sm65_adv_cs.h"
#include "sm65_wave_16bit_cs.h"

#ifdef __MINGW32__   // Its d3d12video.h has the feature numbers but not these two structures.
struct D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT { UINT NodeIndex; UINT ProfileCount; };
struct D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILES { UINT NodeIndex; UINT ProfileCount; GUID *pProfiles; };
#endif

using Microsoft::WRL::ComPtr;

typedef UINT D3DKMT_HANDLE;
typedef struct _D3DKMT_OPENADAPTERFROMLUID { LUID AdapterLuid; D3DKMT_HANDLE hAdapter; } D3DKMT_OPENADAPTERFROMLUID;
typedef struct _D3DKMT_CLOSEADAPTER { D3DKMT_HANDLE hAdapter; } D3DKMT_CLOSEADAPTER;
typedef enum _D3DKMT_ESCAPETYPE { D3DKMT_ESCAPE_DRIVERPRIVATE = 0 } D3DKMT_ESCAPETYPE;
typedef struct _D3DDDI_ESCAPEFLAGS { UINT Value; } D3DDDI_ESCAPEFLAGS;
typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    D3DKMT_ESCAPETYPE Type;
    D3DDDI_ESCAPEFLAGS Flags;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
} D3DKMT_ESCAPE;

typedef LONG (WINAPI *PFN_OpenAdapterFromLuid)(D3DKMT_OPENADAPTERFROMLUID *);
typedef LONG (WINAPI *PFN_CloseAdapter)(const D3DKMT_CLOSEADAPTER *);
typedef LONG (WINAPI *PFN_Escape)(const D3DKMT_ESCAPE *);

static PFN_OpenAdapterFromLuid pOpenAdapterFromLuid = nullptr;
static PFN_CloseAdapter pCloseAdapter = nullptr;
static PFN_Escape pEscape = nullptr;

static int g_pass = 0, g_fail = 0;
#define CHECK(name, cond, fmt, ...) do { \
    if (cond) { g_pass++; printf("PASS: %s -- " fmt "\n", name, ##__VA_ARGS__); } \
    else      { g_fail++; printf("FAIL: %s -- " fmt "\n", name, ##__VA_ARGS__); } \
} while (0)

static void InitHdr(SUNXI_GPU_ESC_HEADER *h, uint32_t op, uint32_t totalBytes)
{
    memset(h, 0, sizeof(*h));
    h->magic = SUNXI_GPU_UAPI_MAGIC;
    h->version = SUNXI_GPU_UAPI_VERSION;
    h->op = op;
    h->payload_bytes = totalBytes - sizeof(SUNXI_GPU_ESC_HEADER);
}

static LONG RunEsc(D3DKMT_HANDLE hAdp, void *buf, UINT sz)
{
    D3DKMT_ESCAPE e = {};
    e.hAdapter = hAdp;
    e.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    e.pPrivateDriverData = buf;
    e.PrivateDriverDataSize = sz;
    return pEscape(&e);
}

static bool OpenSunxiAdapter(ComPtr<IDXGIAdapter1> &outAdp, D3DKMT_HANDLE &outKmt)
{
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    pOpenAdapterFromLuid = reinterpret_cast<PFN_OpenAdapterFromLuid>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
    pCloseAdapter        = reinterpret_cast<PFN_CloseAdapter>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
    pEscape              = reinterpret_cast<PFN_Escape>(GetProcAddress(gdi, "D3DKMTEscape"));
    if (!pOpenAdapterFromLuid || !pCloseAdapter || !pEscape) return false;

    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc = {};
        a->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        D3DKMT_OPENADAPTERFROMLUID o = {};
        o.AdapterLuid = desc.AdapterLuid;
        if (pOpenAdapterFromLuid(&o) == 0 && o.hAdapter) {
            SUNXI_GPU_ESC_DEV_QUERY dq = {};
            InitHdr(&dq.hdr, SunxiGpuEscDevQuery, sizeof(dq));
            if (RunEsc(o.hAdapter, &dq, sizeof(dq)) == 0 && dq.hdr.status == 0) {
                outAdp = a;
                outKmt = o.hAdapter;
                return true;
            }
            D3DKMT_CLOSEADAPTER ca = { o.hAdapter };
            pCloseAdapter(&ca);
        }
    }
    return false;
}

static void WaitQueue(ID3D12CommandQueue *q, ID3D12Fence *fence, UINT64 &val, HANDLE ev)
{
    val++;
    q->Signal(fence, val);
    if (fence->GetCompletedValue() < val) {
        fence->SetEventOnCompletion(val, ev);
        WaitForSingleObject(ev, 5000);
    }
}

int main()
{
    printf("=== g1-gpu-adv-test (DE352 AWonder 1.1 + D3D12 SM 6.5 + D3D12 Video Decode/Process) ===\n");
    ComPtr<IDXGIAdapter1> dxgiAdp;
    D3DKMT_HANDLE hAdp = 0;
    if (!OpenSunxiAdapter(dxgiAdp, hAdp)) {
        printf("FAIL: could not open Sunxi PowerVR adapter\n");
        return 1;
    }

    /* T1: DEV_QUERY AWonder cap */
    SUNXI_GPU_ESC_DEV_QUERY dq = {};
    InitHdr(&dq.hdr, SunxiGpuEscDevQuery, sizeof(dq));
    LONG st = RunEsc(hAdp, &dq, sizeof(dq));
    const bool hasAwonderCap = (st == 0 && dq.hdr.status == 0 && (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_DISPLAY_AWONDER) != 0);
    CHECK("T1_DevQuery_AwonderCap", hasAwonderCap,
          "st=0x%lx caps=0x%08x (AWONDER=%u)", (unsigned long)st, dq.hdr.reserved,
          (dq.hdr.reserved & SUNXI_GPU_DEV_CAP_DISPLAY_AWONDER) ? 1u : 0u);

    /* T2: DE352 AWonder 1.1 live MMIO apply + readback + RTWB + reset bypass */
    {
        SUNXI_GPU_ESC_DISPLAY_AWONDER aw = {};
        InitHdr(&aw.hdr, SunxiGpuEscDisplayAwonder, sizeof(aw));
        aw.disp_index = 0u;
        aw.flags = SUNXI_GPU_AWONDER_FLAG_APPLY;
        aw.enable_mask = 0x1Fu; /* Deband | Sharp | SNR | CDC 17^3 LUT | FCM */
        aw.deband_output_bits = 8u;
        aw.deband_color_space = 0u;
        aw.deband_step_th = 16u;
        aw.deband_edge_th = 16u;
        aw.deband_dither_en = 1u;
        aw.sharp_lti_level = 6u;   /* {16, 16, 16} -> 0x101010 */
        aw.sharp_peak_level = 5u;  /* {16, 16, 16} -> 0x101010 */
        aw.snr_strength_y = 12u;
        aw.snr_strength_u = 8u;
        aw.snr_strength_v = 8u;
        aw.snr_line_th_hor = 16u;
        aw.snr_line_th_ver = 16u;
        aw.cdc_lut_preset = 2u;    /* WARM: gainR=282, gainG=256, gainB=218 */
        aw.cdc_target_ui0 = 2u;    /* Both VI0 & UI0 */
        aw.cdc_gtm_en = 1u;
        LONG stApply = RunEsc(hAdp, &aw, sizeof(aw));

        const uint32_t midR = (aw.hw_cdc_lut0_mid >> 20) & 0x3FFu;
        const uint32_t midG = (aw.hw_cdc_lut0_mid >> 10) & 0x3FFu;
        const uint32_t midB = aw.hw_cdc_lut0_mid & 0x3FFu;

        /* Verify RTWB still captures cleanly with AWonder active */
        std::vector<uint32_t> wbBuf(320 * 180, 0);
        SUNXI_GPU_ESC_DISPLAY_WRITEBACK wb = {};
        InitHdr(&wb.hdr, SunxiGpuEscDisplayWriteback, sizeof(wb));
        wb.format = 4u; /* ARGB8888 */
        wb.out_width = 320u;
        wb.out_height = 180u;
        wb.user_dst_va = reinterpret_cast<uint64_t>(wbBuf.data());
        wb.user_dst_bytes = static_cast<uint32_t>(wbBuf.size() * sizeof(uint32_t));
        LONG stWb = RunEsc(hAdp, &wb, sizeof(wb));

        /* Reset cleanly back to bypass */
        SUNXI_GPU_ESC_DISPLAY_AWONDER rst = {};
        InitHdr(&rst.hdr, SunxiGpuEscDisplayAwonder, sizeof(rst));
        rst.disp_index = 0u;
        rst.flags = SUNXI_GPU_AWONDER_FLAG_RESET_BYPASS;
        LONG stRst = RunEsc(hAdp, &rst, sizeof(rst));

        const bool mmioOk = (stApply == 0 && aw.hdr.status == 0 &&
                             aw.hw_deband_ctl == 0x1111u &&
                             aw.hw_sharp_ctl == 1u && aw.hw_sharp_strengths == 0x00101010u &&
                             aw.hw_snr_ctl == 1u &&
                             aw.hw_cdc_vi0_ctl == 0x11u && aw.hw_cdc_ui0_ctl == 0x1u &&
                             aw.hw_fcm_ctl == 1u);
        const bool rstOk = (stRst == 0 && rst.hdr.status == 0 &&
                            rst.hw_deband_ctl == 0u && rst.hw_sharp_ctl == 0u &&
                            rst.hw_snr_ctl == 0u && rst.hw_cdc_vi0_ctl == 0u &&
                            rst.hw_cdc_ui0_ctl == 0u && rst.hw_fcm_ctl == 0u);
        /* STATUS_ACCESS_DENIED: the driver takes these requests only with its debug escapes switched on. */
        if (static_cast<ULONG>(stApply) == 0xC0000022u || static_cast<ULONG>(aw.hdr.status) == 0xC0000022u) {
            printf("SKIP: T2_De352Awonder_All5Engines_MmioRtwbReset -- debug escapes are off\n");
        } else
        CHECK("T2_De352Awonder_All5Engines_MmioRtwbReset", mmioOk && rstOk && stWb == 0 && wb.hdr.status == 0,
              "apply=0x%lx reset=0x%lx wb=0x%lx db=0x%x sh=0x%x(0x%x) snr=0x%x cdc=0x%x/0x%x mid=(%u,%u,%u) fcm=0x%x wb=0x%x rst=(%u,%u,%u,%u,%u)",
              (unsigned long)stApply, (unsigned long)stRst, (unsigned long)stWb,
              aw.hw_deband_ctl, aw.hw_sharp_ctl, aw.hw_sharp_strengths, aw.hw_snr_ctl,
              aw.hw_cdc_vi0_ctl, aw.hw_cdc_ui0_ctl, midR, midG, midB, aw.hw_fcm_ctl, wb.wb_raw_status,
              rst.hw_deband_ctl, rst.hw_sharp_ctl, rst.hw_snr_ctl, rst.hw_cdc_vi0_ctl, rst.hw_fcm_ctl);
    }

    /* Create D3D12 device */
    ComPtr<ID3D12Device> dev;
    HRESULT hr = D3D12CreateDevice(dxgiAdp.Get(), D3D_FEATURE_LEVEL_11_1, IID_PPV_ARGS(&dev));
    if (FAILED(hr)) {
        CHECK("T3_D3D12CreateDevice", false, "hr=0x%08lx", (unsigned long)hr);
        D3DKMT_CLOSEADAPTER ca = { hAdp };
        pCloseAdapter(&ca);
        return 1;
    }

    /* T3: D3D12 Shader Model 6.5 + DoubleOps + Int64Ops + 16-bit MinPrecision */
    {
        D3D12_FEATURE_DATA_SHADER_MODEL sm = { D3D_SHADER_MODEL_6_5 };
        HRESULT hrSm = dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
        HRESULT hrO0 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts));
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1 = {};
        HRESULT hrO1 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1));
        const bool ok = SUCCEEDED(hrSm) && sm.HighestShaderModel >= D3D_SHADER_MODEL_6_5 &&
                        SUCCEEDED(hrO0) && opts.DoublePrecisionFloatShaderOps &&
                        (opts.MinPrecisionSupport & D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT) &&
                        SUCCEEDED(hrO1) && opts1.Int64ShaderOps;
        CHECK("T3_D3D12_ShaderModel65_Fp64_Int64_Min16", ok,
              "sm=0x%x fp64=%d minPrec=0x%x int64=%d wave=%u..%u total=%u",
              (unsigned)sm.HighestShaderModel, (int)opts.DoublePrecisionFloatShaderOps,
              (unsigned)opts.MinPrecisionSupport, (int)opts1.Int64ShaderOps,
              opts1.WaveLaneCountMin, opts1.WaveLaneCountMax, opts1.TotalLaneCount);
    }

    /* T4: D3D12 Native Video Decode (ID3D12VideoDevice + Node 3 Queue + DecodeFrame) */
    ComPtr<ID3D12VideoDevice> vdev;
    hr = dev.As(&vdev);
    {
        bool ok = false;
        UINT profCount = 0;
        D3D12_VIDEO_DECODE_SUPPORT_FLAGS supFlags = D3D12_VIDEO_DECODE_SUPPORT_FLAG_NONE;
        HRESULT hrDec = E_FAIL, hrHeap = E_FAIL, hrQ = E_FAIL, hrCl = E_FAIL;
        if (SUCCEEDED(hr) && vdev) {
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT pc = {};
            if (SUCCEEDED(vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT, &pc, sizeof(pc)))) {
                profCount = pc.ProfileCount;
            }
            std::vector<GUID> profs(profCount);
            if (profCount > 0) {
                D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILES pd = { 0u, profCount, profs.data() };
                vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_PROFILES, &pd, sizeof(pd));
            }
            D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT ds = {};
            ds.Configuration.DecodeProfile = D3D12_VIDEO_DECODE_PROFILE_H264;
            ds.Configuration.BitstreamEncryption = D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
            ds.Configuration.InterlaceType = D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
            ds.Width = 1920u;
            ds.Height = 1080u;
            ds.DecodeFormat = DXGI_FORMAT_NV12;
            ds.FrameRate = { 30u, 1u };
            vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &ds, sizeof(ds));
            supFlags = ds.SupportFlags;

            D3D12_VIDEO_DECODER_DESC decDesc = {};
            decDesc.Configuration = ds.Configuration;
            ComPtr<ID3D12VideoDecoder> dec;
            hrDec = vdev->CreateVideoDecoder(&decDesc, IID_PPV_ARGS(&dec));

            D3D12_VIDEO_DECODER_HEAP_DESC heapDesc = {};
            heapDesc.Configuration = ds.Configuration;
            heapDesc.DecodeWidth = 256u;
            heapDesc.DecodeHeight = 256u;
            heapDesc.Format = DXGI_FORMAT_NV12;
            heapDesc.FrameRate = { 30u, 1u };
            heapDesc.MaxDecodePictureBufferCount = 4u;
            ComPtr<ID3D12VideoDecoderHeap> vheap;
            hrHeap = vdev->CreateVideoDecoderHeap(&heapDesc, IID_PPV_ARGS(&vheap));

            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE;
            ComPtr<ID3D12CommandQueue> vq;
            hrQ = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&vq));

            ComPtr<ID3D12CommandAllocator> va;
            ComPtr<ID3D12VideoDecodeCommandList> vcl;
            if (SUCCEEDED(hrQ) && SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, IID_PPV_ARGS(&va)))) {
                hrCl = dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, va.Get(), nullptr, IID_PPV_ARGS(&vcl));
            }
            if (SUCCEEDED(hrDec) && SUCCEEDED(hrHeap) && SUCCEEDED(hrQ) && SUCCEEDED(hrCl)) {
                /* Allocate NV12 output texture on DEFAULT (COMMON) + bitstream on UPLOAD (GENERIC_READ) */
                D3D12_HEAP_PROPERTIES hpDef = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_HEAP_PROPERTIES hpUp  = { D3D12_HEAP_TYPE_UPLOAD };
                D3D12_RESOURCE_DESC rdTex = {};
                rdTex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rdTex.Width = 256u;
                rdTex.Height = 256u;
                rdTex.DepthOrArraySize = 1u;
                rdTex.MipLevels = 1u;
                rdTex.Format = DXGI_FORMAT_NV12;
                rdTex.SampleDesc.Count = 1u;
                ComPtr<ID3D12Resource> nv12Tex;
                HRESULT hrT = dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rdTex,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&nv12Tex));

                D3D12_RESOURCE_DESC rdBs = {};
                rdBs.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rdBs.Width = 4096u;
                rdBs.Height = 1u;
                rdBs.DepthOrArraySize = 1u;
                rdBs.MipLevels = 1u;
                rdBs.SampleDesc.Count = 1u;
                rdBs.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ComPtr<ID3D12Resource> bsBuf;
                HRESULT hrB = dev->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &rdBs,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&bsBuf));

                if (SUCCEEDED(hrT) && SUCCEEDED(hrB)) {
                    D3D12_RESOURCE_BARRIER bar = {};
                    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    bar.Transition.pResource = nv12Tex.Get();
                    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE;
                    vcl->ResourceBarrier(1u, &bar);

                    DXVA_PicParams_H264 picParams = {};
                    picParams.wFrameWidthInMbsMinus1 = 15u;  /* 16 * 16 = 256 */
                    picParams.wFrameHeightInMbsMinus1 = 15u; /* 16 * 16 = 256 */
                    picParams.CurrPic.Index7Bits = 0u;
                    picParams.num_ref_frames = 0u;
                    picParams.frame_mbs_only_flag = 1u;
                    picParams.IntraPicFlag = 1u;
                    picParams.bit_depth_luma_minus8 = 0u;
                    picParams.bit_depth_chroma_minus8 = 0u;
                    for (int ri = 0; ri < 16; ++ri) picParams.RefFrameList[ri].bPicEntry = 0xFFu;
                    DXVA_Qmatrix_H264 qMatrix = {};
                    memset(&qMatrix, 16, sizeof(qMatrix));
                    DXVA_Slice_H264_Short sliceCtrl = {};
                    sliceCtrl.BSNALunitDataLocation = 0u;
                    sliceCtrl.SliceBytesInBuffer = 256u;
                    sliceCtrl.wBadSliceChopping = 0u;

                    D3D12_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS outArgs = {};
                    outArgs.pOutputTexture2D = nv12Tex.Get();
                    outArgs.OutputSubresource = 0u;
                    D3D12_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS inArgs = {};
                    inArgs.NumFrameArguments = 3u;
                    inArgs.FrameArguments[0].Type = D3D12_VIDEO_DECODE_ARGUMENT_TYPE_PICTURE_PARAMETERS;
                    inArgs.FrameArguments[0].Size = sizeof(picParams);
                    inArgs.FrameArguments[0].pData = &picParams;
                    inArgs.FrameArguments[1].Type = D3D12_VIDEO_DECODE_ARGUMENT_TYPE_INVERSE_QUANTIZATION_MATRIX;
                    inArgs.FrameArguments[1].Size = sizeof(qMatrix);
                    inArgs.FrameArguments[1].pData = &qMatrix;
                    inArgs.FrameArguments[2].Type = D3D12_VIDEO_DECODE_ARGUMENT_TYPE_SLICE_CONTROL;
                    inArgs.FrameArguments[2].Size = sizeof(sliceCtrl);
                    inArgs.FrameArguments[2].pData = &sliceCtrl;
                    inArgs.CompressedBitstream.pBuffer = bsBuf.Get();
                    inArgs.CompressedBitstream.Size = 256u;
                    inArgs.pHeap = vheap.Get();

                    vcl->DecodeFrame(dec.Get(), &outArgs, &inArgs);
                    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE;
                    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    vcl->ResourceBarrier(1u, &bar);
                    HRESULT hrClose = vcl->Close();
                    HRESULT hrRemAfter = dev->GetDeviceRemovedReason();
                    if (SUCCEEDED(hrClose)) {
                        ComPtr<ID3D12Fence> fence;
                        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        UINT64 fval = 0;
                        ID3D12CommandList *lists[] = { vcl.Get() };
                        vq->ExecuteCommandLists(1, lists);
                        WaitQueue(vq.Get(), fence.Get(), fval, ev);
                        hrRemAfter = dev->GetDeviceRemovedReason();
                        CloseHandle(ev);
                    } else {
                        printf("  [T4 diag] hrT=0x%08lx hrB=0x%08lx hrClose=0x%08lx rem=0x%08lx\n",
                               (unsigned long)hrT, (unsigned long)hrB, (unsigned long)hrClose, (unsigned long)hrRemAfter);
                    }
                    ok = SUCCEEDED(hrClose) && SUCCEEDED(hrRemAfter) && profCount == 8u &&
                         (supFlags & D3D12_VIDEO_DECODE_SUPPORT_FLAG_SUPPORTED) != 0;
                }
            }
        }
        CHECK("T4_D3D12_VideoDecode_DeviceQueueDecodeFrame", ok,
              "qi=0x%08lx profiles=%u sup=0x%x dec=0x%08lx heap=0x%08lx q=0x%08lx cl=0x%08lx",
              (unsigned long)hr, profCount, (unsigned)supFlags,
              (unsigned long)hrDec, (unsigned long)hrHeap, (unsigned long)hrQ, (unsigned long)hrCl);
    }

    /* T5: D3D12 Native Video Process (NV12 -> BGRA8 BT.709 2x scale pixel verification) */
    {
        bool ok = false;
        int gotR = -1, gotG = -1, gotB = -1;
        HRESULT hrVp = E_FAIL, hrQ = E_FAIL, hrCl = E_FAIL;
        if (vdev) {
            D3D12_VIDEO_PROCESS_OUTPUT_STREAM_DESC outDesc = {};
            outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            outDesc.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            outDesc.AlphaFillMode = D3D12_VIDEO_PROCESS_ALPHA_FILL_MODE_OPAQUE;
            outDesc.FrameRate = { 30u, 1u };
            D3D12_VIDEO_PROCESS_INPUT_STREAM_DESC inDesc = {};
            inDesc.Format = DXGI_FORMAT_NV12;
            inDesc.ColorSpace = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
            inDesc.SourceAspectRatio = { 1u, 1u };
            inDesc.DestinationAspectRatio = { 1u, 1u };
            inDesc.FrameRate = { 30u, 1u };
            inDesc.SourceSizeRange = { 4096u, 2304u, 16u, 16u };
            inDesc.DestinationSizeRange = { 4096u, 2304u, 16u, 16u };
            ComPtr<ID3D12VideoProcessor> vp;
            hrVp = vdev->CreateVideoProcessor(0u, &outDesc, 1u, &inDesc, IID_PPV_ARGS(&vp));

            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS;
            ComPtr<ID3D12CommandQueue> vpQ;
            hrQ = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&vpQ));

            ComPtr<ID3D12CommandAllocator> vpA;
            ComPtr<ID3D12VideoProcessCommandList> vpCl;
            if (SUCCEEDED(hrQ) && SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS, IID_PPV_ARGS(&vpA)))) {
                hrCl = dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS, vpA.Get(), nullptr, IID_PPV_ARGS(&vpCl));
            }
            if (SUCCEEDED(hrVp) && SUCCEEDED(hrQ) && SUCCEEDED(hrCl)) {
                /* DEFAULT heap textures for D3D12 Video Process + UPLOAD/READBACK staging copies */
                D3D12_HEAP_PROPERTIES hpDef = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_HEAP_PROPERTIES hpUp = { D3D12_HEAP_TYPE_UPLOAD };
                D3D12_HEAP_PROPERTIES hpRb = { D3D12_HEAP_TYPE_READBACK };

                D3D12_RESOURCE_DESC rdSrc = {};
                rdSrc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rdSrc.Width = 64u; rdSrc.Height = 64u; rdSrc.DepthOrArraySize = 1u; rdSrc.MipLevels = 1u;
                rdSrc.Format = DXGI_FORMAT_NV12; rdSrc.SampleDesc.Count = 1u;
                ComPtr<ID3D12Resource> srcTex;
                HRESULT hrS = dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rdSrc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&srcTex));

                D3D12_RESOURCE_DESC rdDst = {};
                rdDst.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rdDst.Width = 128u; rdDst.Height = 128u; rdDst.DepthOrArraySize = 1u; rdDst.MipLevels = 1u;
                rdDst.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rdDst.SampleDesc.Count = 1u;
                ComPtr<ID3D12Resource> dstTex;
                HRESULT hrD = dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rdDst,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dstTex));

                D3D12_RESOURCE_DESC rdBuf = {};
                rdBuf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rdBuf.Width = 65536u; rdBuf.Height = 1u; rdBuf.DepthOrArraySize = 1u; rdBuf.MipLevels = 1u;
                rdBuf.SampleDesc.Count = 1u; rdBuf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ComPtr<ID3D12Resource> upBuf, rbBuf;
                HRESULT hrU = dev->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &rdBuf,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf));
                HRESULT hrB2 = dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &rdBuf,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf));

                D3D12_COMMAND_QUEUE_DESC cqd = {};
                cqd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
                ComPtr<ID3D12CommandQueue> copyQ;
                ComPtr<ID3D12CommandAllocator> copyA;
                ComPtr<ID3D12GraphicsCommandList> copyCl;
                HRESULT hrCq = dev->CreateCommandQueue(&cqd, IID_PPV_ARGS(&copyQ));
                if (SUCCEEDED(hrCq) && SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&copyA)))) {
                    hrCq = dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COPY, copyA.Get(), nullptr, IID_PPV_ARGS(&copyCl));
                }

                if (SUCCEEDED(hrS) && SUCCEEDED(hrD) && SUCCEEDED(hrU) && SUCCEEDED(hrB2) && SUCCEEDED(hrCq)) {
                    /* Fill NV12 upload buffer with BT.709 (200,100,50) -> Y=117, U=96, V=174 */
                    uint8_t *upPtr = nullptr;
                    D3D12_RANGE noRead = { 0, 0 };
                    upBuf->Map(0, &noRead, reinterpret_cast<void **>(&upPtr));
                    const UINT yPitch = 256u;
                    for (UINT y = 0; y < 64u; ++y) memset(upPtr + y * yPitch, 117, 64u);
                    const UINT uvOff = yPitch * 64u;
                    for (UINT y = 0; y < 32u; ++y) {
                        uint8_t *row = upPtr + uvOff + y * yPitch;
                        for (UINT x = 0; x < 64u; x += 2u) { row[x] = 96u; row[x + 1u] = 174u; }
                    }
                    upBuf->Unmap(0, nullptr);

                    D3D12_TEXTURE_COPY_LOCATION srcLoc = {}, dstLoc = {};
                    dstLoc.pResource = srcTex.Get(); dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstLoc.SubresourceIndex = 0u;
                    srcLoc.pResource = upBuf.Get(); srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    srcLoc.PlacedFootprint.Offset = 0u;
                    srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8_UNORM, 64u, 64u, 1u, yPitch };
                    copyCl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

                    dstLoc.SubresourceIndex = 1u;
                    srcLoc.PlacedFootprint.Offset = uvOff;
                    srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8_UNORM, 32u, 32u, 1u, yPitch };
                    copyCl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                    copyCl->Close();

                    ComPtr<ID3D12Fence> fence;
                    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    UINT64 fval = 0;
                    ID3D12CommandList *cLists[] = { copyCl.Get() };
                    copyQ->ExecuteCommandLists(1, cLists);
                    WaitQueue(copyQ.Get(), fence.Get(), fval, ev);

                    /* Run Video Process on Node 4 queue */
                    D3D12_RESOURCE_BARRIER vpBars[2] = {};
                    vpBars[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    vpBars[0].Transition.pResource = srcTex.Get(); vpBars[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    vpBars[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; vpBars[0].Transition.StateAfter = D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ;
                    vpBars[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    vpBars[1].Transition.pResource = dstTex.Get(); vpBars[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    vpBars[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; vpBars[1].Transition.StateAfter = D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE;
                    vpCl->ResourceBarrier(2u, vpBars);

                    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS outA = {};
                    outA.OutputStream[0].pTexture2D = dstTex.Get();
                    outA.TargetRectangle = { 0, 0, 128, 128 };
                    D3D12_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS inA = {};
                    inA.InputStream[0].pTexture2D = srcTex.Get();
                    inA.Transform.SourceRectangle = { 0, 0, 64, 64 };
                    inA.Transform.DestinationRectangle = { 0, 0, 128, 128 };

                    vpCl->ProcessFrames(vp.Get(), &outA, 1u, &inA);
                    HRESULT hrClose5 = vpCl->Close();
                    if (SUCCEEDED(hrClose5)) {
                        ID3D12CommandList *lists[] = { vpCl.Get() };
                        vpQ->ExecuteCommandLists(1, lists);
                        WaitQueue(vpQ.Get(), fence.Get(), fval, ev);

                        /* Readback 128x128 BGRA8 via Copy queue */
                        copyA->Reset();
                        copyCl->Reset(copyA.Get(), nullptr);
                        D3D12_TEXTURE_COPY_LOCATION rbSrc = {}, rbDst = {};
                        rbSrc.pResource = dstTex.Get(); rbSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; rbSrc.SubresourceIndex = 0u;
                        rbDst.pResource = rbBuf.Get(); rbDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        rbDst.PlacedFootprint.Offset = 0u;
                        rbDst.PlacedFootprint.Footprint = { DXGI_FORMAT_B8G8R8A8_UNORM, 128u, 128u, 1u, 512u };
                        copyCl->CopyTextureRegion(&rbDst, 0, 0, 0, &rbSrc, nullptr);
                        copyCl->Close();
                        copyQ->ExecuteCommandLists(1, cLists);
                        WaitQueue(copyQ.Get(), fence.Get(), fval, ev);

                        uint8_t *rbPtr = nullptr;
                        if (SUCCEEDED(rbBuf->Map(0, nullptr, reinterpret_cast<void **>(&rbPtr))) && rbPtr) {
                            const size_t mid = 64u * 512u + 64u * 4u;
                            gotB = rbPtr[mid + 0];
                            gotG = rbPtr[mid + 1];
                            gotR = rbPtr[mid + 2];
                            rbBuf->Unmap(0, &noRead);
                            ok = (abs(gotR - 200) <= 3 && abs(gotG - 100) <= 3 && abs(gotB - 50) <= 3);
                        }
                    }
                    CloseHandle(ev);
                }
            }
        }
        CHECK("T5_D3D12_VideoProcess_Nv12ToBgra709_2xScale", ok,
              "vp=0x%08lx q=0x%08lx cl=0x%08lx rgb=(%d,%d,%d) exp=(200,100,50)",
              (unsigned long)hrVp, (unsigned long)hrQ, (unsigned long)hrCl, gotR, gotG, gotB);
    }

    /* T6: D3D12 SM 6.5 DXIL Compute Execution (int64_t + FP64 double + min16float + WaveGetLaneCount) */
    {
        bool ok = false;
        HRESULT hrRs = E_FAIL, hrPso = E_FAIL, hrExec = E_FAIL;
        int64_t gotI64 = 0, expI64 = 0;
        double gotD = 0.0, expD = 0.0;
        float gotH = 0.0f, expH = 0.0f;
        uint32_t gotLanes = 0u, gotMagic = 0u;
        uint32_t badCount = 0u;

        D3D12_ROOT_PARAMETER rp = {};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor.ShaderRegister = 0u;
        rp.Descriptor.RegisterSpace = 0u;
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rsd.NumParameters = 1u;
        rsd.pParameters = &rp;
        ComPtr<ID3DBlob> rsBlob, rsErr;
        ComPtr<ID3D12RootSignature> rs;
        hrRs = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
        if (SUCCEEDED(hrRs))
            hrRs = dev->CreateRootSignature(0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs));

        ComPtr<ID3D12PipelineState> pso;
        if (SUCCEEDED(hrRs)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
            pd.pRootSignature = rs.Get();
            pd.CS = { g_sm65AdvCs, sizeof(g_sm65AdvCs) };
            hrPso = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
        }

        if (SUCCEEDED(hrPso)) {
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ComPtr<ID3D12CommandQueue> q;
            ComPtr<ID3D12CommandAllocator> ca;
            ComPtr<ID3D12GraphicsCommandList> cl;
            if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) &&
                SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) &&
                SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), pso.Get(), IID_PPV_ARGS(&cl)))) {
                D3D12_HEAP_PROPERTIES hpDef = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_HEAP_PROPERTIES hpRb  = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = 32u * 32u;
                rd.Height = 1u;
                rd.DepthOrArraySize = 1u;
                rd.MipLevels = 1u;
                rd.SampleDesc.Count = 1u;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ComPtr<ID3D12Resource> uavBuf, rbBuf;
                HRESULT hrU = dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf));
                rd.Flags = D3D12_RESOURCE_FLAG_NONE;
                HRESULT hrR = dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf));
                if (SUCCEEDED(hrU) && SUCCEEDED(hrR)) {
                    cl->SetComputeRootSignature(rs.Get());
                    cl->SetComputeRootUnorderedAccessView(0u, uavBuf->GetGPUVirtualAddress());
                    cl->Dispatch(1u, 1u, 1u);
                    D3D12_RESOURCE_BARRIER b = {};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = uavBuf.Get();
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    cl->ResourceBarrier(1u, &b);
                    cl->CopyResource(rbBuf.Get(), uavBuf.Get());
                    hrExec = cl->Close();
                    if (SUCCEEDED(hrExec)) {
                        ComPtr<ID3D12Fence> fence;
                        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        UINT64 fval = 0;
                        ID3D12CommandList *lists[] = { cl.Get() };
                        q->ExecuteCommandLists(1u, lists);
                        WaitQueue(q.Get(), fence.Get(), fval, ev);
                        CloseHandle(ev);

                        const uint32_t *out = nullptr;
                        if (SUCCEEDED(rbBuf->Map(0u, nullptr, reinterpret_cast<void **>(const_cast<uint32_t **>(&out)))) && out) {
                            ok = true;
                            for (uint32_t idx = 0u; idx < 32u; ++idx) {
                                const uint32_t *row = out + idx * 8u;
                                const int64_t ri64 = static_cast<int64_t>(
                                    static_cast<uint64_t>(row[0]) | (static_cast<uint64_t>(row[1]) << 32));
                                float rdval = 0.0f;
                                memcpy(&rdval, &row[2], sizeof(rdval));
                                float rhval = 0.0f;
                                memcpy(&rhval, &row[3], sizeof(rhval));

                                const int64_t ei64 = static_cast<int64_t>(idx + 1000000u) * 3000000007LL + 123456789LL;
                                const double edval = static_cast<double>(idx + 1u) * 0.25;
                                const float ehval = static_cast<float>(idx + 2u) * 0.5f + 1.25f;

                                if (idx == 7u) {
                                    gotI64 = ri64; expI64 = ei64;
                                    gotD = rdval; expD = edval;
                                    gotH = rhval; expH = ehval;
                                    gotLanes = row[4];
                                    gotMagic = row[5];
                                }
                                if (ri64 != ei64 || fabs(static_cast<double>(rdval) - edval) > 1e-4 || fabs(rhval - ehval) > 1e-3f ||
                                    row[4] != idx || row[5] != 0x534D3635u) {
                                    badCount++;
                                    ok = false;
                                }
                            }
                            D3D12_RANGE noWrite = { 0, 0 };
                            rbBuf->Unmap(0u, &noWrite);
                        }
                    }
                }
            }
        }
        CHECK("T6_D3D12_Sm65Dxil_Compute_Fp64_Int64_Min16_Wave", ok,
              "rs=0x%08lx pso=0x%08lx exec=0x%08lx bad=%u/32 i64=%lld(exp %lld) d=%.6f(exp %.6f) h=%.3f(exp %.3f) lanes=%u magic=0x%x",
              (unsigned long)hrRs, (unsigned long)hrPso, (unsigned long)hrExec, badCount,
              (long long)gotI64, (long long)expI64, gotD, expD, gotH, expH, gotLanes, gotMagic);
    }

    /* T7: D3D12 SM 6.5 WaveOps + Native 16-bit (float16_t/uint16_t/int16_t) + TypedUAVLoadAdditionalFormats */
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS o0 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {};
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o0, sizeof(o0));
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1));
        dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4));

        bool ok = false;
        HRESULT hrRs = E_FAIL, hrPso = E_FAIL, hrExec = E_FAIL;
        uint32_t badWave = 0u, bad16 = 0u, badTex = 0u;
        uint32_t sampleWCount = 0u, sampleWSum = 0u, sampleWPre = 0u, sampleU16 = 0u;
        float sampleF16 = 0.0f;
        int32_t sampleS16 = 0;
        uint32_t samplePx[4] = {};

        D3D12_DESCRIPTOR_RANGE rng = {};
        rng.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        rng.NumDescriptors = 1u;
        rng.BaseShaderRegister = 1u;
        rng.OffsetInDescriptorsFromTableStart = 0u;

        D3D12_ROOT_PARAMETER rps[2] = {};
        rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rps[0].Descriptor.ShaderRegister = 0u;
        rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rps[1].DescriptorTable.NumDescriptorRanges = 1u;
        rps[1].DescriptorTable.pDescriptorRanges = &rng;
        rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd = {};
        rsd.NumParameters = 2u;
        rsd.pParameters = rps;
        ComPtr<ID3DBlob> rsBlob, rsErr;
        ComPtr<ID3D12RootSignature> rs;
        hrRs = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
        if (SUCCEEDED(hrRs))
            hrRs = dev->CreateRootSignature(0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs));

        ComPtr<ID3D12PipelineState> pso;
        if (SUCCEEDED(hrRs)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
            pd.pRootSignature = rs.Get();
            pd.CS = { g_sm65Wave16Cs, sizeof(g_sm65Wave16Cs) };
            hrPso = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
        }

        if (SUCCEEDED(hrPso)) {
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ComPtr<ID3D12CommandQueue> q;
            ComPtr<ID3D12CommandAllocator> ca;
            ComPtr<ID3D12GraphicsCommandList> cl;
            ComPtr<ID3D12DescriptorHeap> heap;
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 1u;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) &&
                SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) &&
                SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), pso.Get(), IID_PPV_ARGS(&cl))) &&
                SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
                D3D12_HEAP_PROPERTIES hpDef = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_HEAP_PROPERTIES hpUp  = { D3D12_HEAP_TYPE_UPLOAD };
                D3D12_HEAP_PROPERTIES hpRb  = { D3D12_HEAP_TYPE_READBACK };

                D3D12_RESOURCE_DESC rdBuf = {};
                rdBuf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rdBuf.Width = 32u * 48u;
                rdBuf.Height = 1u; rdBuf.DepthOrArraySize = 1u; rdBuf.MipLevels = 1u;
                rdBuf.SampleDesc.Count = 1u; rdBuf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                rdBuf.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ComPtr<ID3D12Resource> uavBuf, rbBuf;
                dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rdBuf,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf));
                rdBuf.Flags = D3D12_RESOURCE_FLAG_NONE;
                dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &rdBuf,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf));

                D3D12_RESOURCE_DESC rdTex = {};
                rdTex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rdTex.Width = 16u; rdTex.Height = 4u; rdTex.DepthOrArraySize = 1u; rdTex.MipLevels = 1u;
                rdTex.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rdTex.SampleDesc.Count = 1u;
                rdTex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ComPtr<ID3D12Resource> uavTex;
                dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rdTex,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&uavTex));

                D3D12_RESOURCE_DESC rdStg = rdBuf;
                rdStg.Width = 256u * 4u;
                ComPtr<ID3D12Resource> upTex, rbTex;
                dev->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &rdStg,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upTex));
                dev->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &rdStg,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbTex));

                if (uavBuf && rbBuf && uavTex && upTex && rbTex) {
                    /* Seed texture with RGBA=(64, 128, 192, 255) = (0.251, 0.502, 0.753, 1.0) */
                    uint8_t *up = nullptr;
                    if (SUCCEEDED(upTex->Map(0u, nullptr, reinterpret_cast<void **>(&up))) && up) {
                        for (uint32_t y = 0; y < 4u; ++y) {
                            for (uint32_t x = 0; x < 16u; ++x) {
                                uint8_t *p = up + y * 256u + x * 4u;
                                p[0] = 64u; p[1] = 128u; p[2] = 192u; p[3] = 255u;
                            }
                        }
                        upTex->Unmap(0u, nullptr);
                    }
                    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
                    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    dev->CreateUnorderedAccessView(uavTex.Get(), nullptr, &ud, heap->GetCPUDescriptorHandleForHeapStart());

                    D3D12_TEXTURE_COPY_LOCATION srcL = {}, dstL = {};
                    srcL.pResource = upTex.Get(); srcL.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    srcL.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 16u, 4u, 1u, 256u };
                    dstL.pResource = uavTex.Get(); dstL.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    cl->CopyTextureRegion(&dstL, 0, 0, 0, &srcL, nullptr);

                    D3D12_RESOURCE_BARRIER b = {};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = uavTex.Get();
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    cl->ResourceBarrier(1u, &b);

                    ID3D12DescriptorHeap *heaps[] = { heap.Get() };
                    cl->SetDescriptorHeaps(1u, heaps);
                    cl->SetComputeRootSignature(rs.Get());
                    cl->SetComputeRootUnorderedAccessView(0u, uavBuf->GetGPUVirtualAddress());
                    cl->SetComputeRootDescriptorTable(1u, heap->GetGPUDescriptorHandleForHeapStart());
                    cl->Dispatch(1u, 1u, 1u);

                    D3D12_RESOURCE_BARRIER b2[2] = {};
                    b2[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b2[0].Transition = { uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
                    b2[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b2[1].Transition = { uavTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
                    cl->ResourceBarrier(2u, b2);
                    cl->CopyResource(rbBuf.Get(), uavBuf.Get());

                    D3D12_TEXTURE_COPY_LOCATION rSrc = {}, rDst = {};
                    rSrc.pResource = uavTex.Get(); rSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    rDst.pResource = rbTex.Get(); rDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    rDst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 16u, 4u, 1u, 256u };
                    cl->CopyTextureRegion(&rDst, 0, 0, 0, &rSrc, nullptr);
                    hrExec = cl->Close();

                    if (SUCCEEDED(hrExec)) {
                        ComPtr<ID3D12Fence> fence;
                        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        UINT64 fval = 0;
                        ID3D12CommandList *lists[] = { cl.Get() };
                        q->ExecuteCommandLists(1u, lists);
                        WaitQueue(q.Get(), fence.Get(), fval, ev);
                        CloseHandle(ev);

                        const uint32_t *out = nullptr;
                        if (SUCCEEDED(rbBuf->Map(0u, nullptr, reinterpret_cast<void **>(const_cast<uint32_t **>(&out)))) && out) {
                            for (uint32_t idx = 0u; idx < 32u; ++idx) {
                                const uint32_t *r = out + idx * 12u;
                                const uint32_t wCount = r[0], wIdx = r[1], wFirst = r[2], wSum = r[3];
                                const uint32_t wPre = r[4], wAll = r[5], wBal = r[6], wRead0 = r[7];
                                float rf16 = 0.0f; memcpy(&rf16, &r[8], 4);
                                const uint32_t ru16 = r[9];
                                const int32_t  rs16 = static_cast<int32_t>(r[10]);
                                const uint32_t magic = r[11];

                                const float ef16 = (static_cast<float>(idx) * 0.5f + 1.25f) * 2.0f - 0.5f;
                                const uint32_t eu16 = idx * 100u + 7u;
                                const int32_t  es16 = static_cast<int32_t>(idx) * -3 + 50;

                                if (idx == 6u) {
                                    sampleWCount = wCount; sampleWSum = wSum; sampleWPre = wPre;
                                    sampleF16 = rf16; sampleU16 = ru16; sampleS16 = rs16;
                                }
                                if (wCount != 1u || wIdx != 0u || wFirst != 1u || wSum != idx + 1u ||
                                    wPre != 0u || wAll != 1u || wBal != (((idx & 1u) == 0u) ? 1u : 0u) ||
                                    wRead0 != idx + 10u || magic != 0x57415645u) {
                                    badWave++;
                                }
                                if (fabs(rf16 - ef16) > 1e-2f || ru16 != eu16 || rs16 != es16) {
                                    bad16++;
                                }
                            }
                            D3D12_RANGE noWrite = { 0, 0 };
                            rbBuf->Unmap(0u, &noWrite);
                        }
                        const uint8_t *tp = nullptr;
                        if (SUCCEEDED(rbTex->Map(0u, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&tp)))) && tp) {
                            samplePx[0] = tp[0]; samplePx[1] = tp[1]; samplePx[2] = tp[2]; samplePx[3] = tp[3];
                            for (uint32_t x = 0; x < 16u; ++x) {
                                const uint8_t *p = tp + x * 4u;
                                /* Expected: (64+64=128, 128, 192-64=128, 255) +/- 2 */
                                if (abs((int)p[0] - 128) > 2 || abs((int)p[1] - 128) > 2 ||
                                    abs((int)p[2] - 128) > 2 || abs((int)p[3] - 255) > 2)
                                    badTex++;
                            }
                            D3D12_RANGE noWrite = { 0, 0 };
                            rbTex->Unmap(0u, &noWrite);
                        }
                        ok = (o0.TypedUAVLoadAdditionalFormats && o4.Native16BitShaderOpsSupported &&
                              badWave == 0u && bad16 == 0u && badTex == 0u);
                    }
                }
            }
        }
        CHECK("T7_D3D12_Native16Bit_TypedUavLoad", ok,
              "caps(typedUav=%d wave=%d(%u..%u) nat16=%d) rs=0x%08lx pso=0x%08lx exec=0x%08lx bad(w=%u,16=%u,tex=%u) w=(%u,%u,%u) 16=(%.2f,%u,%d) px=(%u,%u,%u,%u)",
              (int)o0.TypedUAVLoadAdditionalFormats, (int)o1.WaveOps, o1.WaveLaneCountMin, o1.WaveLaneCountMax,
              (int)o4.Native16BitShaderOpsSupported, (unsigned long)hrRs, (unsigned long)hrPso, (unsigned long)hrExec,
              badWave, bad16, badTex, sampleWCount, sampleWSum, sampleWPre, sampleF16, sampleU16, sampleS16,
              samplePx[0], samplePx[1], samplePx[2], samplePx[3]);
    }

    /* T8: D3D12 Feature Level 12_0 + Tiled Resources Tier 2 end-to-end verification */
    {
        ComPtr<ID3D12Device> dev12;
        HRESULT hr12 = D3D12CreateDevice(dxgiAdp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev12));
        D3D_FEATURE_LEVEL maxFl = D3D_FEATURE_LEVEL_11_0;
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts12 = {};
        UINT numTiles = 0u;
        D3D12_PACKED_MIP_INFO packed = {};
        D3D12_TILE_SHAPE tileShape = {};
        UINT subCount = 1u;
        D3D12_SUBRESOURCE_TILING subTiling = {};
        HRESULT hrRes = E_FAIL, hrHeap = E_FAIL, hrExec = E_FAIL;
        uint32_t badPass1 = 0u, badPass2 = 0u;
        uint8_t p00[4] = {}, p10[4] = {}, p11[4] = {}, p01_2[4] = {}, p00_2[4] = {};
        bool ok = false;

        if (SUCCEEDED(hr12) && dev12) {
            D3D_FEATURE_LEVEL req[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1 };
            D3D12_FEATURE_DATA_FEATURE_LEVELS fl = { _countof(req), req, D3D_FEATURE_LEVEL_11_0 };
            if (SUCCEEDED(dev12->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
                maxFl = fl.MaxSupportedFeatureLevel;
            dev12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts12, sizeof(opts12));

            /* Create 256x256 R8G8B8A8_UNORM Reserved Resource (2x2 = 4 tiles of 128x128) */
            D3D12_RESOURCE_DESC rdesc = {};
            rdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rdesc.Width = 256u;
            rdesc.Height = 256u;
            rdesc.DepthOrArraySize = 1u;
            rdesc.MipLevels = 1u;
            rdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rdesc.SampleDesc.Count = 1u;
            rdesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
            ComPtr<ID3D12Resource> resTex;
            hrRes = dev12->CreateReservedResource(&rdesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resTex));

            D3D12_HEAP_DESC hdesc = {};
            hdesc.SizeInBytes = 2u * 65536u;
            hdesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            hdesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            hdesc.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
            ComPtr<ID3D12Heap> tileHeap;
            hrHeap = dev12->CreateHeap(&hdesc, IID_PPV_ARGS(&tileHeap));

            if (SUCCEEDED(hrRes) && resTex && SUCCEEDED(hrHeap) && tileHeap) {
                dev12->GetResourceTiling(resTex.Get(), &numTiles, &packed, &tileShape, &subCount, 0u, &subTiling);

                D3D12_COMMAND_QUEUE_DESC qd = {};
                qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                ComPtr<ID3D12CommandQueue> q;
                ComPtr<ID3D12CommandAllocator> ca;
                ComPtr<ID3D12GraphicsCommandList> cl;
                ComPtr<ID3D12Fence> fence;
                if (SUCCEEDED(dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) &&
                    SUCCEEDED(dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) &&
                    SUCCEEDED(dev12->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr, IID_PPV_ARGS(&cl))) &&
                    SUCCEEDED(dev12->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
                    D3D12_HEAP_PROPERTIES hpUp = { D3D12_HEAP_TYPE_UPLOAD };
                    D3D12_HEAP_PROPERTIES hpRb = { D3D12_HEAP_TYPE_READBACK };
                    D3D12_RESOURCE_DESC bd = {};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Height = 1u; bd.DepthOrArraySize = 1u; bd.MipLevels = 1u;
                    bd.SampleDesc.Count = 1u; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    bd.Width = 3u * 65536u;
                    ComPtr<ID3D12Resource> upBuf, rbBuf;
                    dev12->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf));
                    bd.Width = 256u * 256u * 4u;
                    dev12->CreateCommittedResource(&hpRb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf));

                    if (upBuf && rbBuf) {
                        uint8_t *up = nullptr;
                        if (SUCCEEDED(upBuf->Map(0u, nullptr, reinterpret_cast<void **>(&up))) && up) {
                            /* Tile 0: (0x11,0x22,0x33,0xFF), Tile 1: (0xAA,0xBB,0xCC,0xFF), Tile 2 (for NULL test): (0xEE,0xEE,0xEE,0xFF) */
                            for (uint32_t i = 0; i < 128u * 128u; ++i) {
                                up[i * 4u + 0u] = 0x11u; up[i * 4u + 1u] = 0x22u; up[i * 4u + 2u] = 0x33u; up[i * 4u + 3u] = 0xFFu;
                                up[65536u + i * 4u + 0u] = 0xAAu; up[65536u + i * 4u + 1u] = 0xBBu; up[65536u + i * 4u + 2u] = 0xCCu; up[65536u + i * 4u + 3u] = 0xFFu;
                                up[131072u + i * 4u + 0u] = 0xEEu; up[131072u + i * 4u + 1u] = 0xEEu; up[131072u + i * 4u + 2u] = 0xEEu; up[131072u + i * 4u + 3u] = 0xFFu;
                            }
                            upBuf->Unmap(0u, nullptr);
                        }

                        /* Pass 1: Map tile (0,0)->heap[0], (1,1)->heap[1]; (1,0) & (0,1) stay NULL */
                        D3D12_TILED_RESOURCE_COORDINATE coords1[2] = { { 0u, 0u, 0u, 0u }, { 1u, 1u, 0u, 0u } };
                        D3D12_TILE_REGION_SIZE sizes1[2] = { { 1u, FALSE, 0u, 0u, 0u }, { 1u, FALSE, 0u, 0u, 0u } };
                        D3D12_TILE_RANGE_FLAGS rflags1[2] = { D3D12_TILE_RANGE_FLAG_NONE, D3D12_TILE_RANGE_FLAG_NONE };
                        UINT hoffs1[2] = { 0u, 1u };
                        UINT rcnts1[2] = { 1u, 1u };
                        q->UpdateTileMappings(resTex.Get(), 2u, coords1, sizes1, tileHeap.Get(), 2u, rflags1, hoffs1, rcnts1, D3D12_TILE_MAPPING_FLAG_NONE);

                        D3D12_TILED_RESOURCE_COORDINATE c00 = { 0u, 0u, 0u, 0u };
                        D3D12_TILED_RESOURCE_COORDINATE c11 = { 1u, 1u, 0u, 0u };
                        D3D12_TILED_RESOURCE_COORDINATE c10 = { 1u, 0u, 0u, 0u };
                        D3D12_TILE_REGION_SIZE oneTile = { 1u, TRUE, 1u, 1u, 1u };
                        cl->CopyTiles(resTex.Get(), &c00, &oneTile, upBuf.Get(), 0u, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
                        cl->CopyTiles(resTex.Get(), &c11, &oneTile, upBuf.Get(), 65536u, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
                        cl->CopyTiles(resTex.Get(), &c10, &oneTile, upBuf.Get(), 131072u, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

                        D3D12_RESOURCE_BARRIER b = {};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition = { resTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
                        cl->ResourceBarrier(1u, &b);

                        D3D12_TEXTURE_COPY_LOCATION srcL = {}, dstL = {};
                        srcL.pResource = resTex.Get(); srcL.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        dstL.pResource = rbBuf.Get(); dstL.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        dstL.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 256u, 256u, 1u, 256u * 4u };
                        cl->CopyTextureRegion(&dstL, 0u, 0u, 0u, &srcL, nullptr);
                        hrExec = cl->Close();

                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        UINT64 fval = 0u;
                        if (SUCCEEDED(hrExec)) {
                            ID3D12CommandList *lists[] = { cl.Get() };
                            q->ExecuteCommandLists(1u, lists);
                            WaitQueue(q.Get(), fence.Get(), fval, ev);

                            const uint8_t *rb = nullptr;
                            if (SUCCEEDED(rbBuf->Map(0u, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&rb)))) && rb) {
                                const uint32_t pitch = 256u * 4u;
                                memcpy(p00, rb + 10u * pitch + 10u * 4u, 4u);
                                memcpy(p10, rb + 10u * pitch + 140u * 4u, 4u);
                                memcpy(p11, rb + 140u * pitch + 140u * 4u, 4u);
                                if (p00[0] != 0x11u || p00[1] != 0x22u || p00[2] != 0x33u || p00[3] != 0xFFu) badPass1++;
                                if (p11[0] != 0xAAu || p11[1] != 0xBBu || p11[2] != 0xCCu || p11[3] != 0xFFu) badPass1++;
                                if (p10[0] != 0u || p10[1] != 0u || p10[2] != 0u || p10[3] != 0u) badPass1++;
                                const uint8_t *p01 = rb + 140u * pitch + 10u * 4u;
                                if (p01[0] != 0u || p01[1] != 0u || p01[2] != 0u || p01[3] != 0u) badPass1++;
                                D3D12_RANGE nr = { 0, 0 };
                                rbBuf->Unmap(0u, &nr);
                            }

                            /* Pass 2: Unmap (0,0)->NULL and remap (0,1)->heap[0] (verifies heap persistence & NULL zeroing) */
                            D3D12_TILED_RESOURCE_COORDINATE coords2[2] = { { 0u, 0u, 0u, 0u }, { 0u, 1u, 0u, 0u } };
                            D3D12_TILE_REGION_SIZE sizes2[2] = { { 1u, FALSE, 0u, 0u, 0u }, { 1u, FALSE, 0u, 0u, 0u } };
                            D3D12_TILE_RANGE_FLAGS rflags2[2] = { D3D12_TILE_RANGE_FLAG_NULL, D3D12_TILE_RANGE_FLAG_NONE };
                            UINT hoffs2[2] = { 0u, 0u };
                            UINT rcnts2[2] = { 1u, 1u };
                            q->UpdateTileMappings(resTex.Get(), 2u, coords2, sizes2, tileHeap.Get(), 2u, rflags2, hoffs2, rcnts2, D3D12_TILE_MAPPING_FLAG_NONE);

                            ca->Reset();
                            cl->Reset(ca.Get(), nullptr);
                            cl->CopyTextureRegion(&dstL, 0u, 0u, 0u, &srcL, nullptr);
                            cl->Close();
                            q->ExecuteCommandLists(1u, lists);
                            WaitQueue(q.Get(), fence.Get(), fval, ev);

                            if (SUCCEEDED(rbBuf->Map(0u, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&rb)))) && rb) {
                                const uint32_t pitch = 256u * 4u;
                                memcpy(p00_2, rb + 10u * pitch + 10u * 4u, 4u);
                                memcpy(p01_2, rb + 140u * pitch + 10u * 4u, 4u);
                                if (p00_2[0] != 0u || p00_2[1] != 0u || p00_2[2] != 0u || p00_2[3] != 0u) badPass2++;
                                if (p01_2[0] != 0x11u || p01_2[1] != 0x22u || p01_2[2] != 0x33u || p01_2[3] != 0xFFu) badPass2++;
                                D3D12_RANGE nr = { 0, 0 };
                                rbBuf->Unmap(0u, &nr);
                            }

                            ok = (maxFl >= D3D_FEATURE_LEVEL_12_0 &&
                                  opts12.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2 &&
                                  numTiles == 4u && tileShape.WidthInTexels == 128u && tileShape.HeightInTexels == 128u &&
                                  subTiling.WidthInTiles == 2u && subTiling.HeightInTiles == 2u &&
                                  badPass1 == 0u && badPass2 == 0u);
                        }
                        CloseHandle(ev);
                    }
                }
            }
        }
        CHECK("T8_D3D12_FeatureLevel12_0_TiledTier2", ok,
              "hr=0x%08lx maxFl=0x%x tier=%d res=0x%08lx heap=0x%08lx exec=0x%08lx tiles=%u(%ux%u,%ux%u) bad=(%u,%u) p00=(%02x%02x%02x) p10=(%02x%02x%02x) p11=(%02x%02x%02x) remap01=(%02x%02x%02x) null00=(%02x%02x%02x)",
              (unsigned long)hr12, (unsigned)maxFl, (int)opts12.TiledResourcesTier,
              (unsigned long)hrRes, (unsigned long)hrHeap, (unsigned long)hrExec,
              numTiles, tileShape.WidthInTexels, tileShape.HeightInTexels,
              subTiling.WidthInTiles, subTiling.HeightInTiles, badPass1, badPass2,
              p00[0], p00[1], p00[2], p10[0], p10[1], p10[2], p11[0], p11[1], p11[2],
              p01_2[0], p01_2[1], p01_2[2], p00_2[0], p00_2[1], p00_2[2]);
    }

    /* T9: D3D12 Native TBDR Render Passes (RenderPassesTier == 2, Clear/Preserve/ZS-Discard/MSAA-Resolve) */
    {
        bool ok = false;
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5 = {};
        ComPtr<ID3D12Device> dev;
        HRESULT hrDev = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
        HRESULT hrOpt5 = E_FAIL;
        uint8_t px1[4] = {}, px2[4] = {}, pxRes[4] = {};
        if (SUCCEEDED(hrDev) && dev) {
            hrOpt5 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5));
            ComPtr<ID3D12CommandQueue> q;
            ComPtr<ID3D12CommandAllocator> ca;
            ComPtr<ID3D12GraphicsCommandList> clBase;
            ComPtr<ID3D12GraphicsCommandList4> cl4;
            ComPtr<ID3D12Fence> fence;
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) &&
                SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) &&
                SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr, IID_PPV_ARGS(&clBase))) &&
                SUCCEEDED(clBase.As(&cl4)) &&
                SUCCEEDED(dev->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
                D3D12_DESCRIPTOR_HEAP_DESC rtvHd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u };
                D3D12_DESCRIPTOR_HEAP_DESC dsvHd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u };
                ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
                dev->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap));
                dev->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap));
                UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

                D3D12_HEAP_PROPERTIES defHp = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_HEAP_PROPERTIES rbHp  = { D3D12_HEAP_TYPE_READBACK };

                D3D12_RESOURCE_DESC rtDesc = {};
                rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rtDesc.Width = 64u; rtDesc.Height = 64u; rtDesc.DepthOrArraySize = 1u; rtDesc.MipLevels = 1u;
                rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtDesc.SampleDesc = { 1u, 0u };
                rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

                D3D12_RESOURCE_DESC msaaDesc = rtDesc;
                msaaDesc.SampleDesc = { 4u, 0u };

                D3D12_RESOURCE_DESC dsvDesc = rtDesc;
                dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
                dsvDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

                D3D12_RESOURCE_DESC rbDesc = {};
                rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rbDesc.Width = 256u * 64u; rbDesc.Height = 1u; rbDesc.DepthOrArraySize = 1u; rbDesc.MipLevels = 1u;
                rbDesc.SampleDesc = { 1u, 0u }; rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

                ComPtr<ID3D12Resource> rtTex, msaaTex, dstTex, dsvTex, rbBuf;
                if (rtvHeap && dsvHeap &&
                    SUCCEEDED(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex))) &&
                    SUCCEEDED(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &msaaDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&msaaTex))) &&
                    SUCCEEDED(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&dstTex))) &&
                    SUCCEEDED(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &dsvDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&dsvTex))) &&
                    SUCCEEDED(dev->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)))) {

                    D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_CPU_DESCRIPTOR_HANDLE rtv1 = { rtv0.ptr + rtvInc };
                    D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();
                    dev->CreateRenderTargetView(rtTex.Get(), nullptr, rtv0);
                    dev->CreateRenderTargetView(msaaTex.Get(), nullptr, rtv1);
                    dev->CreateDepthStencilView(dsvTex.Get(), nullptr, dsv0);

                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    UINT64 fval = 0u;
                    auto readbackPx = [&](ID3D12Resource *srcTex, D3D12_RESOURCE_STATES fromState, uint8_t outPx[4]) {
                        D3D12_RESOURCE_BARRIER b = {};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition = { srcTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, fromState, D3D12_RESOURCE_STATE_COPY_SOURCE };
                        cl4->ResourceBarrier(1u, &b);
                        D3D12_TEXTURE_COPY_LOCATION srcL = {}, dstL = {};
                        srcL.pResource = srcTex; srcL.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        dstL.pResource = rbBuf.Get(); dstL.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        dstL.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 64u, 64u, 1u, 256u };
                        cl4->CopyTextureRegion(&dstL, 0u, 0u, 0u, &srcL, nullptr);
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        b.Transition.StateAfter = fromState;
                        cl4->ResourceBarrier(1u, &b);
                        cl4->Close();
                        ID3D12CommandList *lists[] = { cl4.Get() };
                        q->ExecuteCommandLists(1u, lists);
                        WaitQueue(q.Get(), fence.Get(), fval, ev);
                        const uint8_t *rb = nullptr;
                        if (SUCCEEDED(rbBuf->Map(0u, nullptr, reinterpret_cast<void **>(const_cast<uint8_t **>(&rb)))) && rb) {
                            memcpy(outPx, rb + 16u * 256u + 16u * 4u, 4u);
                            D3D12_RANGE nr = { 0, 0 };
                            rbBuf->Unmap(0u, &nr);
                        }
                    };

                    /* Pass 1: Clear RTV + Clear DSV -> End Preserve RTV + Discard DSV (TBDR ZS store omit) */
                    D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt1 = {};
                    rpRt1.cpuDescriptor = rtv0;
                    rpRt1.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
                    rpRt1.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    rpRt1.BeginningAccess.Clear.ClearValue.Color[0] = 64.0f / 255.0f;
                    rpRt1.BeginningAccess.Clear.ClearValue.Color[1] = 128.0f / 255.0f;
                    rpRt1.BeginningAccess.Clear.ClearValue.Color[2] = 191.0f / 255.0f;
                    rpRt1.BeginningAccess.Clear.ClearValue.Color[3] = 1.0f;
                    rpRt1.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

                    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC rpDs1 = {};
                    rpDs1.cpuDescriptor = dsv0;
                    rpDs1.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
                    rpDs1.DepthBeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_D32_FLOAT;
                    rpDs1.DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth = 1.0f;
                    rpDs1.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
                    rpDs1.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD;
                    rpDs1.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;

                    cl4->BeginRenderPass(1u, &rpRt1, &rpDs1, D3D12_RENDER_PASS_FLAG_NONE);
                    cl4->EndRenderPass();
                    readbackPx(rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, px1);

                    /* Pass 2: Preserve RTV + Discard DSV -> verify Pass 1 color survives */
                    ca->Reset();
                    cl4->Reset(ca.Get(), nullptr);
                    D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt2 = {};
                    rpRt2.cpuDescriptor = rtv0;
                    rpRt2.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
                    rpRt2.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
                    cl4->BeginRenderPass(1u, &rpRt2, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
                    cl4->EndRenderPass();
                    readbackPx(rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, px2);

                    /* Pass 3: 4x MSAA Clear -> EndingAccess RESOLVE to 1x dstTex (PreserveResolveSource=FALSE) */
                    ca->Reset();
                    cl4->Reset(ca.Get(), nullptr);
                    D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS rsub = {};
                    rsub.SrcSubresource = 0u; rsub.DstSubresource = 0u;
                    D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt3 = {};
                    rpRt3.cpuDescriptor = rtv1;
                    rpRt3.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
                    rpRt3.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    rpRt3.BeginningAccess.Clear.ClearValue.Color[0] = 0.0f;
                    rpRt3.BeginningAccess.Clear.ClearValue.Color[1] = 1.0f;
                    rpRt3.BeginningAccess.Clear.ClearValue.Color[2] = 0.0f;
                    rpRt3.BeginningAccess.Clear.ClearValue.Color[3] = 1.0f;
                    rpRt3.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE;
                    rpRt3.EndingAccess.Resolve.pSrcResource = msaaTex.Get();
                    rpRt3.EndingAccess.Resolve.pDstResource = dstTex.Get();
                    rpRt3.EndingAccess.Resolve.SubresourceCount = 1u;
                    rpRt3.EndingAccess.Resolve.pSubresourceParameters = &rsub;
                    rpRt3.EndingAccess.Resolve.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    rpRt3.EndingAccess.Resolve.ResolveMode = D3D12_RESOLVE_MODE_AVERAGE;
                    rpRt3.EndingAccess.Resolve.PreserveResolveSource = FALSE;
                    cl4->BeginRenderPass(1u, &rpRt3, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
                    cl4->EndRenderPass();
                    readbackPx(dstTex.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, pxRes);

                    CloseHandle(ev);

                    auto nearByte = [](uint8_t a, uint8_t b) { return (a >= b ? a - b : b - a) <= 1u; };
                    ok = (SUCCEEDED(hrOpt5) &&
                          opts5.RenderPassesTier == D3D12_RENDER_PASS_TIER_2 &&
                          nearByte(px1[0], 64u) && nearByte(px1[1], 128u) && nearByte(px1[2], 191u) && px1[3] == 255u &&
                          nearByte(px2[0], 64u) && nearByte(px2[1], 128u) && nearByte(px2[2], 191u) && px2[3] == 255u &&
                          pxRes[0] == 0u && pxRes[1] == 255u && pxRes[2] == 0u && pxRes[3] == 255u);
                }
            }
        }
        CHECK("T9_D3D12_RenderPass_Tier2", ok,
              "hr=0x%08lx opt5=0x%08lx tier=%d px1=(%u,%u,%u,%u) px2=(%u,%u,%u,%u) msaaRes=(%u,%u,%u,%u)",
              (unsigned long)hrDev, (unsigned long)hrOpt5, (int)opts5.RenderPassesTier,
              px1[0], px1[1], px1[2], px1[3], px2[0], px2[1], px2[2], px2[3],
              pxRes[0], pxRes[1], pxRes[2], pxRes[3]);
    }

    D3DKMT_CLOSEADAPTER ca = { hAdp };
    pCloseAdapter(&ca);
    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
