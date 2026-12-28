// SPDX-License-Identifier: MIT
// A7Z Media Player regression. Decode into all ten layers before reading any
// back. A single-layer WDDM allocation or OpenResource losing ArraySize must
// fail even if a decoder can read its own copy of the first picture.
// Build with C++17 and -ld3d11 -ldxguid. Generate the specific IDRs below:
// ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30 -frames:v 10 -c:v libx264 -preset ultrafast -profile:v baseline -qp 20 -x264-params keyint=1:threads=1:ref=1 -f h264 ten.h264
// ffmpeg -i ten.h264 -pix_fmt nv12 -f rawvideo ten.nv12
// d3d11-shared-nv12.exe ten.h264 ten.nv12
#include <windows.h>
#include <d3d11.h>
#include <dxva.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;
using Bytes = std::vector<BYTE>;
constexpr UINT width = 1280, height = 720, layers = 10, rows = height * 3 / 2;
#define HR(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    std::printf("FAIL line %d %s: 0x%08lx\n", __LINE__, #call, (unsigned long)hr); return false; } } while (0)

static bool submit(ID3D11VideoContext *vc, ID3D11VideoDecoder *decoder,
                   ID3D11VideoDecoderOutputView *view, UINT index, const Bytes &idr)
{
    // Baseline, one I slice per frame. SPS/PPS fields match the command above.
    DXVA_PicParams_H264 pic{};
    pic.wFrameWidthInMbsMinus1 = width / 16 - 1;
    pic.wFrameHeightInMbsMinus1 = height / 16 - 1;
    pic.CurrPic.Index7Bits = (BYTE)index;
    pic.chroma_format_idc = 1;
    pic.frame_mbs_only_flag = pic.direct_8x8_inference_flag = 1;
    pic.IntraPicFlag = pic.RefPicFlag = 1;
    pic.Reserved16Bits = 3;
    pic.StatusReportFeedbackNumber = index + 1;
    for (auto &ref : pic.RefFrameList) ref.bPicEntry = 0xff;
    pic.ContinuationFlag = 1;
    pic.pic_init_qp_minus26 = -6;
    pic.pic_order_cnt_type = 2;
    pic.deblocking_filter_control_present_flag = 1;
    DXVA_Qmatrix_H264 qm;
    std::memset(&qm, 16, sizeof(qm));
    DXVA_Slice_H264_Short sl{};
    sl.SliceBytesInBuffer = (UINT)idr.size();
    D3D11_VIDEO_DECODER_BUFFER_DESC buffers[4]{};
    auto put = [&](UINT n, D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void *src, UINT bytes) {
        UINT cap = 0;
        void *dst = nullptr;
        HR(vc->GetDecoderBuffer(decoder, type, &cap, &dst));
        if (cap >= bytes) std::memcpy(dst, src, bytes);
        HR(vc->ReleaseDecoderBuffer(decoder, type));
        buffers[n].BufferType = type;
        buffers[n].DataSize = bytes;
        if (cap < bytes) std::printf("buffer %u needs %u, got %u\n", n, bytes, cap);
        return cap >= bytes;
    };
    HR(vc->DecoderBeginFrame(decoder, view, 0, nullptr));
    const bool filled =
        put(0, D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &pic, sizeof(pic)) &&
        put(1, D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, &qm, sizeof(qm)) &&
        put(2, D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, &sl, sizeof(sl)) &&
        put(3, D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, idr.data(), (UINT)idr.size());
    const HRESULT submitted = filled ? vc->SubmitDecoderBuffers(decoder, 4, buffers) : E_FAIL;
    const HRESULT ended = vc->DecoderEndFrame(decoder);
    HR(submitted);
    HR(ended);
    return true;
}

static bool check(ID3D11Device *device, ID3D11DeviceContext *ctx, ID3D11Texture2D *array,
                  const Bytes &reference, const char *name)
{
    D3D11_TEXTURE2D_DESC td{};
    array->GetDesc(&td);
    if (td.Width != width || td.Height != height || td.ArraySize != layers ||
        td.Format != DXGI_FORMAT_NV12 || td.MipLevels != 1) {
        std::printf("%s got %ux%u array %u format %u\n", name, td.Width, td.Height, td.ArraySize, td.Format);
        return false;
    }
    td.ArraySize = 1;
    td.BindFlags = td.MiscFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> dst;
    HR(device->CreateTexture2D(&td, nullptr, &dst));
    for (UINT i = 0; i < layers; ++i) {
        ctx->CopySubresourceRegion(dst.Get(), 0, 0, 0, 0, array, i, nullptr);
        D3D11_MAPPED_SUBRESOURCE map{};
        HR(ctx->Map(dst.Get(), 0, D3D11_MAP_READ, 0, &map));
        UINT y = 0;
        if (map.RowPitch >= width) {
            for (; y < rows; ++y) {
                auto actual = (const BYTE *)map.pData + size_t(y) * map.RowPitch;
                auto expected = reference.data() + (i * rows + y) * width;
                if (std::memcmp(actual, expected, width)) break;
            }
        }
        ctx->Unmap(dst.Get(), 0);
        if (y != rows) {
            std::printf("FAIL %s layer %u row %u pitch %u\n", name, i, y, map.RowPitch);
            return false;
        }
    }
    std::printf("PASS %s %u NV12 layers, %zu bytes\n", name, layers, reference.size());
    return true;
}

static bool run(const std::vector<Bytes> &frames, const Bytes &reference)
{
    ComPtr<ID3D11Device> owner, reader;
    ComPtr<ID3D11DeviceContext> ctx, ctx2;
    HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                         nullptr, 0, D3D11_SDK_VERSION, &owner, nullptr, &ctx));
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> vc;
    HR(owner.As(&video));
    HR(ctx.As(&vc));
    D3D11_VIDEO_DECODER_DESC desc{D3D11_DECODER_PROFILE_H264_VLD_NOFGT, width, height, DXGI_FORMAT_NV12};
    D3D11_VIDEO_DECODER_CONFIG cfg{};
    UINT count = 0;
    HR(video->GetVideoDecoderConfigCount(&desc, &count));
    for (UINT i = 0; i < count; ++i) {
        HR(video->GetVideoDecoderConfig(&desc, i, &cfg));
        if (cfg.ConfigBitstreamRaw == 2) break;
    }
    if (cfg.ConfigBitstreamRaw != 2) {
        std::puts("FAIL H.264 short slice configuration unavailable");
        return false;
    }
    ComPtr<ID3D11VideoDecoder> decoder;
    HR(video->CreateVideoDecoder(&desc, &cfg, &decoder));
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.SampleDesc.Count = 1;
    td.ArraySize = layers;
    td.Format = DXGI_FORMAT_NV12;
    td.BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    ComPtr<ID3D11Texture2D> array;
    HR(owner->CreateTexture2D(&td, nullptr, &array));
    ComPtr<ID3D11VideoDecoderOutputView> views[layers];
    for (UINT i = 0; i < layers; ++i) {
        D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC v{};
        v.DecodeProfile = desc.Guid;
        v.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
        v.Texture2D.ArraySlice = i;
        HR(video->CreateVideoDecoderOutputView(array.Get(), &v, &views[i]));
        if (!submit(vc.Get(), decoder.Get(), views[i].Get(), i, frames[i])) return false;
    }
    ctx->Flush();
    if (!check(owner.Get(), ctx.Get(), array.Get(), reference, "owner")) return false;
    ComPtr<IDXGIResource> shared;
    HANDLE token = nullptr;
    HR(array.As(&shared));
    HR(shared->GetSharedHandle(&token));
    HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                         nullptr, 0, D3D11_SDK_VERSION, &reader, nullptr, &ctx2));
    ComPtr<ID3D11Texture2D> opened;
    HR(reader->OpenSharedResource(token, IID_PPV_ARGS(&opened)));
    return check(reader.Get(), ctx2.Get(), opened.Get(), reference, "reopened");
}

static bool readFile(const char *path, Bytes &data, size_t limit)
{
    FILE *file = std::fopen(path, "rb");
    if (!file) return false;
    data.resize(limit + 1);
    data.resize(std::fread(data.data(), 1, data.size(), file));
    const bool ok = !std::ferror(file) && data.size() <= limit;
    std::fclose(file);
    return ok;
}

int main(int argc, char **argv)
{
    Bytes stream, reference;
    constexpr size_t expected = layers * rows * width;
    if (argc != 3 || !readFile(argv[1], stream, 8u << 20) ||
        !readFile(argv[2], reference, expected) || reference.size() != expected) {
        std::puts("expected ten.h264 and ten.nv12 generated as in the source");
        return 2;
    }
    // The fixture has one IDR NAL per picture. DXVA wants a 3-byte prefix
    // and the final slice padded to a multiple of 128 bytes.
    std::vector<Bytes> frames;
    for (size_t pos = 0; pos + 3 < stream.size();) {
        if (std::memcmp(stream.data() + pos, "\0\0\1", 3)) { ++pos; continue; }
        size_t end = pos + 4;
        while (end + 3 <= stream.size() && std::memcmp(stream.data() + end, "\0\0\1", 3)) ++end;
        if (end + 3 > stream.size()) end = stream.size();
        if ((stream[pos+3] & 31) == 5) {
            if (frames.size() >= layers) return 2;
            auto &frame = frames.emplace_back(stream.begin() + pos, stream.begin() + end);
            frame.resize((frame.size() + 127u) & ~size_t(127u));
        }
        pos = end;
    }
    if (frames.size() != layers) {
        std::printf("expected %u IDRs, got %zu\n", layers, frames.size());
        return 2;
    }
    return run(frames, reference) ? 0 : 1;
}
