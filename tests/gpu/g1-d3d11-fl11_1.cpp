/* SPDX-License-Identifier: MIT */
/* Direct3D 11 Feature Level 11_1 hardware verification probe for sunxi_gpu. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>

static int g_pass = 0, g_fail = 0;

static void Check(const char *name, bool ok, const char *detail = "")
{
    if (ok) {
        ++g_pass;
        printf("[PASS] %s%s%s\n", name, detail[0] ? ": " : "", detail);
    } else {
        ++g_fail;
        printf("[FAIL] %s%s%s\n", name, detail[0] ? ": " : "", detail);
    }
    fflush(stdout);
}

static bool ReadPixel(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                      UINT x, UINT y, uint8_t rgba[4])
{
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ID3D11Texture2D *stg = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &stg))) return false;
    ctx->CopyResource(stg, tex);
    D3D11_MAPPED_SUBRESOURCE map = {};
    if (FAILED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &map))) { stg->Release(); return false; }
    const uint8_t *row = (const uint8_t *)map.pData + y * map.RowPitch;
    memcpy(rgba, row + x * 4, 4);
    ctx->Unmap(stg, 0);
    stg->Release();
    return true;
}

int main(int argc, char **argv)
{
    bool useWarp = (argc > 1 && strcmp(argv[1], "warp") == 0);
    IDXGIFactory1 *fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        printf("CreateDXGIFactory1 failed\n");
        return 1;
    }
    IDXGIAdapter1 *adapter = nullptr;
    if (!useWarp) {
        IDXGIAdapter1 *cand = nullptr;
        for (UINT i = 0; fac->EnumAdapters1(i, &cand) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d = {};
            cand->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { adapter = cand; break; }
            cand->Release();
        }
    }
    fac->Release();

    const D3D_FEATURE_LEVEL req[] = { D3D_FEATURE_LEVEL_11_1 };
    D3D_FEATURE_LEVEL got = (D3D_FEATURE_LEVEL)0;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    HRESULT hr = D3D11CreateDevice(
        useWarp ? nullptr : adapter,
        useWarp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN,
        nullptr, 0, req, 1, D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (adapter) adapter->Release();

    char buf[256];
    snprintf(buf, sizeof(buf), "hr=0x%08lx fl=0x%x", (unsigned long)hr, (unsigned)got);
    Check("D3D11CreateDevice(FL_11_1)", SUCCEEDED(hr) && got == D3D_FEATURE_LEVEL_11_1, buf);
    if (FAILED(hr) || !dev) return 1;

    ID3D11Device1 *dev1 = nullptr;
    ID3D11DeviceContext1 *ctx1 = nullptr;
    Check("QI ID3D11Device1+Context1",
          SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev1))) &&
          SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1))));

    /* 1. D3D11_FEATURE_D3D11_OPTIONS */
    D3D11_FEATURE_DATA_D3D11_OPTIONS opts = {};
    hr = dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts));
    snprintf(buf, sizeof(buf), "LogicOp=%d CBOffset=%d CBPartial=%d ClearView=%d Discard=%d CopyFlags=%d MapNoOv=%d",
             opts.OutputMergerLogicOp, opts.ConstantBufferOffsetting, opts.ConstantBufferPartialUpdate,
             opts.ClearView, opts.DiscardAPIsSeenByDriver, opts.FlagsForUpdateAndCopySeenByDriver,
             opts.MapNoOverwriteOnDynamicConstantBuffer);
    Check("D3D11_OPTIONS", SUCCEEDED(hr) && opts.OutputMergerLogicOp && opts.ConstantBufferOffsetting && opts.ClearView, buf);

    /* 2. Compile shaders: VS fullscreen tri + PS reading CB[0] */
    const char *vsSrc =
        "struct VOut { float4 pos : SV_POSITION; };\n"
        "VOut main(uint id : SV_VertexID) {\n"
        "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
        "  VOut o; o.pos = float4(p, 0.0, 1.0); return o;\n"
        "}\n";
    const char *psSrc =
        "cbuffer C : register(b0) { float4 col; };\n"
        "float4 main() : SV_TARGET { return col; }\n";
    const char *psMinSrc =
        "cbuffer C : register(b0) { min16float4 col; };\n"
        "min16float4 main() : SV_TARGET { return col * min16float(0.5); }\n";

    ID3DBlob *vsb = nullptr, *psb = nullptr, *psMinb = nullptr, *err = nullptr;
    D3DCompile(vsSrc, strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsb, &err);
    if (err) { err->Release(); err = nullptr; }
    D3DCompile(psSrc, strlen(psSrc), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psb, &err);
    if (err) { err->Release(); err = nullptr; }
    D3DCompile(psMinSrc, strlen(psMinSrc), "psmin", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psMinb, &err);
    if (err) { err->Release(); err = nullptr; }

    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr, *psMin = nullptr;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    dev->CreatePixelShader(psMinb->GetBufferPointer(), psMinb->GetBufferSize(), nullptr, &psMin);
    Check("Shaders(VS+PS+min16float)", vs && ps && psMin);

    /* Create 64x64 R8G8B8A8_UNORM RT */
    D3D11_TEXTURE2D_DESC rtd = {};
    rtd.Width = 64; rtd.Height = 64; rtd.MipLevels = 1; rtd.ArraySize = 1;
    rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtd.SampleDesc.Count = 1;
    rtd.Usage = D3D11_USAGE_DEFAULT; rtd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *rt = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    dev->CreateTexture2D(&rtd, nullptr, &rt);
    dev->CreateRenderTargetView(rt, nullptr, &rtv);

    /* Create 512-byte CB (32 float4 constants): slot 0 = (0xF0,0xF0,0x0F,0x0F)/255, slot 16 = (0x40,0x80,0xC0,0xFF)/255 */
    float cbData[32 * 4] = {};
    cbData[0] = 0xF0 / 255.0f; cbData[1] = 0xF0 / 255.0f; cbData[2] = 0x0F / 255.0f; cbData[3] = 0x0F / 255.0f;
    cbData[16 * 4 + 0] = 0x40 / 255.0f; cbData[16 * 4 + 1] = 0x80 / 255.0f;
    cbData[16 * 4 + 2] = 0xC0 / 255.0f; cbData[16 * 4 + 3] = 0xFF / 255.0f;
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = sizeof(cbData);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbi = { cbData, 0, 0 };
    ID3D11Buffer *cb = nullptr;
    dev->CreateBuffer(&cbd, &cbi, &cb);

    D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    /* 3. OutputMergerLogicOp tests: XOR, AND, OR, INVERT */
    struct { const char *name; D3D11_LOGIC_OP op; uint8_t exp[4]; } logicCases[] = {
        { "LogicOp_XOR",    D3D11_LOGIC_OP_XOR,    { 0x55 ^ 0xF0, 0xAA ^ 0xF0, 0x00 ^ 0x0F, 0xFF ^ 0x0F } },
        { "LogicOp_AND",    D3D11_LOGIC_OP_AND,    { 0x55 & 0xF0, 0xAA & 0xF0, 0x00 & 0x0F, 0xFF & 0x0F } },
        { "LogicOp_OR",     D3D11_LOGIC_OP_OR,     { 0x55 | 0xF0, 0xAA | 0xF0, 0x00 | 0x0F, 0xFF | 0x0F } },
        { "LogicOp_INVERT", D3D11_LOGIC_OP_INVERT, { (uint8_t)~0x55, (uint8_t)~0xAA, (uint8_t)~0x00, (uint8_t)~0xFF } },
    };
    const float bg[4] = { 0x55 / 255.0f, 0xAA / 255.0f, 0x00 / 255.0f, 0xFF / 255.0f };
    for (auto &tc : logicCases) {
        D3D11_BLEND_DESC1 bd = {};
        bd.RenderTarget[0].LogicOpEnable = TRUE;
        bd.RenderTarget[0].LogicOp = tc.op;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ID3D11BlendState1 *bs = nullptr;
        hr = dev1->CreateBlendState1(&bd, &bs);
        ctx->ClearRenderTargetView(rtv, bg);
        if (SUCCEEDED(hr) && bs) {
            const float bf[4] = { 0, 0, 0, 0 };
            ctx->OMSetBlendState(bs, bf, 0xffffffff);
            ctx->Draw(3, 0);
            ctx->OMSetBlendState(nullptr, bf, 0xffffffff);
            bs->Release();
        }
        uint8_t px[4] = {};
        ReadPixel(dev, ctx, rt, 32, 32, px);
        bool match = SUCCEEDED(hr) && memcmp(px, tc.exp, 4) == 0;
        snprintf(buf, sizeof(buf), "hr=0x%08lx got=(%02x,%02x,%02x,%02x) exp=(%02x,%02x,%02x,%02x)",
                 (unsigned long)hr, px[0], px[1], px[2], px[3],
                 tc.exp[0], tc.exp[1], tc.exp[2], tc.exp[3]);
        Check(tc.name, match, buf);
    }

    /* 4. PSSetConstantBuffers1 with FirstConstant=16, NumConstants=16 */
    const float zero[4] = { 0, 0, 0, 0 };
    ctx->ClearRenderTargetView(rtv, zero);
    UINT first = 16, num = 16;
    ctx1->PSSetConstantBuffers1(0, 1, &cb, &first, &num);
    ctx->Draw(3, 0);
    uint8_t px[4] = {};
    ReadPixel(dev, ctx, rt, 32, 32, px);
    snprintf(buf, sizeof(buf), "got=(%02x,%02x,%02x,%02x) exp=(40,80,c0,ff)", px[0], px[1], px[2], px[3]);
    Check("PSSetConstantBuffers1(offset=16)",
          abs((int)px[0] - 0x40) <= 1 && abs((int)px[1] - 0x80) <= 1 &&
          abs((int)px[2] - 0xC0) <= 1 && abs((int)px[3] - 0xFF) <= 1, buf);

    /* 5. min16float PS with offset CB */
    ctx->ClearRenderTargetView(rtv, zero);
    ctx->PSSetShader(psMin, nullptr, 0);
    ctx->Draw(3, 0);
    ReadPixel(dev, ctx, rt, 32, 32, px);
    snprintf(buf, sizeof(buf), "got=(%02x,%02x,%02x,%02x) exp=(20,40,60,80)", px[0], px[1], px[2], px[3]);
    Check("min16float_PS",
          abs((int)px[0] - 0x20) <= 2 && abs((int)px[1] - 0x40) <= 2 &&
          abs((int)px[2] - 0x60) <= 2 && abs((int)px[3] - 0x80) <= 2, buf);

    /* 6. ClearView sub-rect */
    const float red[4] = { 1, 0, 0, 1 };
    const float green[4] = { 0, 1, 0, 1 };
    ctx->ClearRenderTargetView(rtv, red);
    D3D11_RECT rect = { 16, 16, 48, 48 };
    ctx1->ClearView(rtv, green, &rect, 1);
    uint8_t pxIn[4] = {}, pxOut[4] = {};
    ReadPixel(dev, ctx, rt, 32, 32, pxIn);
    ReadPixel(dev, ctx, rt, 4, 4, pxOut);
    snprintf(buf, sizeof(buf), "in=(%u,%u,%u,%u) out=(%u,%u,%u,%u)",
             pxIn[0], pxIn[1], pxIn[2], pxIn[3], pxOut[0], pxOut[1], pxOut[2], pxOut[3]);
    Check("ClearView(subrect)", pxIn[1] == 255 && pxIn[0] == 0 && pxOut[0] == 255 && pxOut[1] == 0, buf);

    /* 7. CopySubresourceRegion1 + DiscardView */
    ID3D11Texture2D *rt2 = nullptr;
    dev->CreateTexture2D(&rtd, nullptr, &rt2);
    ctx1->CopySubresourceRegion1(rt2, 0, 0, 0, 0, rt, 0, nullptr, D3D11_COPY_DISCARD);
    ctx1->DiscardView(rtv);
    uint8_t px2[4] = {};
    ReadPixel(dev, ctx, rt2, 32, 32, px2);
    Check("CopySubresourceRegion1+DiscardView", px2[1] == 255 && px2[0] == 0);
    if (rt2) rt2->Release();

    /* 8. 16-bit FL 11_1 formats */
    UINT f565 = 0, f5551 = 0, f4444 = 0;
    dev->CheckFormatSupport(DXGI_FORMAT_B5G6R5_UNORM, &f565);
    dev->CheckFormatSupport(DXGI_FORMAT_B5G5R5A1_UNORM, &f5551);
    dev->CheckFormatSupport(DXGI_FORMAT_B4G4R4A4_UNORM, &f4444);
    snprintf(buf, sizeof(buf), "B5G6R5=0x%x B5G5R5A1=0x%x B4G4R4A4=0x%x", f565, f5551, f4444);
    Check("FL11_1_16bit_Formats", (f565 != 0) && (f5551 != 0) && (f4444 != 0), buf);

    printf("\nSUMMARY: %d/%d PASS, %d FAIL\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
