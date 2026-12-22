// SPDX-License-Identifier: MIT
// Direct DXVA regression for the FATE SA10091 (720x480) and SA20021
// (704x480) AP sequences. Link sunxi_vc1_parse.c and d3d11.
// Input .bin and .sizes as in sunxi_vc1_parse_test --ap, including 0x0d.
// Compare the tight output against ffmpeg -pix_fmt nv12 -fps_mode passthrough.
#include <windows.h>
#include <d3d11.h>
#include <dxva.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "sunxi_vc1_parse.h"

using Microsoft::WRL::ComPtr;
#define HR(expr) do { HRESULT hr = (expr); if (FAILED(hr)) { \
    std::printf("line %d: %s hr=%08lx\n", __LINE__, #expr, (unsigned long)hr); return false; } } while (0)

static bool Decode(FILE *src, FILE *sizes, FILE *out, UINT width, UINT gap)
{
    constexpr UINT height = 480;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                         nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> vc;
    HR(device.As(&video));
    HR(context.As(&vc));
    D3D11_VIDEO_DECODER_DESC desc = {D3D11_DECODER_PROFILE_VC1_VLD, width, height, DXGI_FORMAT_NV12};
    D3D11_VIDEO_DECODER_CONFIG cfg{};
    HR(video->GetVideoDecoderConfig(&desc, 0, &cfg));
    ComPtr<ID3D11VideoDecoder> decoder;
    HR(video->CreateVideoDecoder(&desc, &cfg, &decoder));
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.SampleDesc.Count = 1;
    td.ArraySize = 3;
    td.Format = desc.OutputFormat;
    td.BindFlags = D3D11_BIND_DECODER;
    ComPtr<ID3D11Texture2D> image, staging;
    HR(device->CreateTexture2D(&td, nullptr, &image));
    ComPtr<ID3D11VideoDecoderOutputView> views[3];
    for (UINT i = 0; i < 3; ++i) {
        D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC view{};
        view.DecodeProfile = desc.Guid;
        view.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
        view.Texture2D.ArraySlice = i;
        HR(video->CreateVideoDecoderOutputView(image.Get(), &view, &views[i]));
    }
    td.ArraySize = 1;
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HR(device->CreateTexture2D(&td, nullptr, &staging));

    // These two streams have the same entry point flags and only I/P/skip pictures.
    sunxi_vc1_seq seq{};
    seq.profile = SUNXI_VC1_PROFILE_ADVANCED;
    seq.pulldown = seq.refdist_flag = seq.loopfilter = seq.vstransform = seq.overlap = 1;
    sunxi_vc1_state state{};
    state.rnd = 1;
    std::vector<BYTE> planes(SUNXI_VC1_BITPLANE_BYTES), scratch(width / 16 * height / 16);
    UINT index = 0, units = 0, bytes;
    while (std::fscanf(sizes, "%u", &bytes) == 1) {
        if (bytes < 5 || bytes > (1u << 20))
            return false;
        std::vector<BYTE> frame(bytes), stream;
        if (std::fread(frame.data(), 1, bytes, src) != bytes)
            return false;
        sunxi_vc1_picture p{};
        if (sunxi_vc1_parse_picture(&seq, false, ~0u, width/16, height/16, frame.data(), bytes, &state,
                                    planes.data(), scratch.data(), &p))
            return false;
        const UINT cur = index % 3;
        DXVA_PictureParameters pp{};
        pp.wDecodedPictureIndex = cur;
        pp.wForwardRefPictureIndex = index ? (index-1) % 3 : 0xffff;
        pp.wBackwardRefPictureIndex = 0xffff;
        pp.wPicWidthInMBminus1 = width - 1;
        pp.wPicHeightInMBminus1 = height - 1;
        pp.bPicIntra = p.type == SUNXI_VC1_PTYPE_I;
        pp.bPicStructure = 3;
        pp.bPicExtrapolation = 1;
        pp.bBidirectionalAveragingMode = 8;
        pp.bPicSpatialResid8 = 0x61;
        pp.bPicDeblocked = pp.bPicDeblockConfined = 0x40;
        pp.bRcontrol = (p.pic_ctrl >> 17) & 1;
        std::vector<DXVA_SliceInfo> slices;
        for (UINT start = 0; start < bytes;) {
            UINT end = start + 4;
            while (end + 4 <= bytes && std::memcmp(&frame[end], "\0\0\1\x0b", 4))
                ++end;
            if (end + 4 > bytes)
                end = bytes;
            if (start + (start ? 6u : 5u) > end)
                return false;
            DXVA_SliceInfo s{};
            s.wVerticalPosition = start ? frame[start+4] * 2 + (frame[start+5] >> 7) : 0;
            s.dwSliceDataLocation = (DWORD)stream.size();
            s.dwSliceBitsInBuffer = (end-start) * 8;
            s.wMBbitOffset = start ? 42 + ((frame[start+5] & 0x40) ? p.ap_header_bits : 0)
                                   : p.type == SUNXI_VC1_PTYPE_SKIPPED ? 0xffff : p.mb_start_bit;
            if (!slices.empty())
                slices.back().wNumberMBsInSlice = (s.wVerticalPosition - slices.back().wVerticalPosition) * (width/16);
            slices.push_back(s);
            stream.insert(stream.end(), frame.begin()+start, frame.begin()+end);
            if (end != bytes)
                stream.insert(stream.end(), gap, 0xa5);
            start = end;
        }
        slices.back().wNumberMBsInSlice = (height/16 - slices.back().wVerticalPosition) * (width/16);
        units += (UINT)slices.size();
        stream.resize((stream.size()+127) & ~size_t(127));
        HR(vc->DecoderBeginFrame(decoder.Get(), views[cur].Get(), 0, nullptr));
        D3D11_VIDEO_DECODER_BUFFER_DESC buffers[3]{};
        auto fill = [&](UINT i, D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void *data, size_t n) {
            UINT capacity = 0;
            void *ptr = nullptr;
            HR(vc->GetDecoderBuffer(decoder.Get(), type, &capacity, &ptr));
            if (capacity >= n)
                std::memcpy(ptr, data, n);
            HR(vc->ReleaseDecoderBuffer(decoder.Get(), type));
            buffers[i].BufferType = type;
            buffers[i].DataSize = (UINT)n;
            return capacity >= n;
        };
        if (!fill(0, D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &pp, sizeof(pp)) ||
            !fill(1, D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, stream.data(), stream.size()) ||
            !fill(2, D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, slices.data(), slices.size()*sizeof(slices[0])))
            return false;
        HR(vc->SubmitDecoderBuffers(decoder.Get(), 3, buffers));
        HR(vc->DecoderEndFrame(decoder.Get()));
        context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, image.Get(), cur, nullptr);
        D3D11_MAPPED_SUBRESOURCE map{};
        HR(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map));
        bool ok = map.RowPitch >= width;
        for (UINT y = 0; ok && y < height*3/2; ++y)
            ok = std::fwrite((BYTE*)map.pData + y*map.RowPitch, 1, width, out) == width;
        context->Unmap(staging.Get(), 0);
        if (!ok)
            return false;
        ++index;
    }
    std::printf("%u frames, %u descriptors, gap %u\n", index, units, gap);
    return index == (width == 720 ? 30u : 60u) && std::feof(sizes) && std::fgetc(src) == EOF;
}

int main(int argc, char **argv)
{
    if (argc != 6 || (std::strcmp(argv[3], "704") && std::strcmp(argv[3], "720")) ||
        (std::strcmp(argv[4], "0") && std::strcmp(argv[4], "7"))) {
        std::printf("usage: %s input.bin input.sizes 704|720 0|7 output.nv12\n", argv[0]);
        return 2;
    }
    FILE *src = std::fopen(argv[1], "rb"), *sizes = std::fopen(argv[2], "r"), *out = std::fopen(argv[5], "wb");
    if (!src || !sizes || !out)
        return 2;
    bool ok = Decode(src, sizes, out, std::atoi(argv[3]), std::atoi(argv[4]));
    std::fclose(src);
    std::fclose(sizes);
    return std::fclose(out) == 0 && ok ? 0 : 1;
}
