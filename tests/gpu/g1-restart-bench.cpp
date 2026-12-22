// SPDX-License-Identifier: MIT
// CM-A7 issue 10. Run from the active desktop, once per device generation.
// cl /W4 /O2 /EHsc /MT g1-restart-bench.cpp /link d3d11.lib dxgi.lib user32.lib psapi.lib pdh.lib
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
static FILE *out;
static bool flip;
static void Check(HRESULT hr, const char *name)
{
    if (FAILED(hr)) {
        std::fprintf(out,"ERROR %s hr=%08lx\n",name,static_cast<unsigned long>(hr));
        throw hr;
    }
}
#define TRY(x) Check((x),#x)
static constexpr UINT W = 800, H = 600;
static double Clock()
{
    LARGE_INTEGER now, hz;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&hz);
    return static_cast<double>(now.QuadPart)/static_cast<double>(hz.QuadPart);
}

struct CpuCounters {
    PDH_HQUERY query{};
    PDH_HCOUNTER dpc{}, intr{};
    CpuCounters()
    {
        TRY(PdhOpenQueryW(nullptr,0,&query));
        TRY(PdhAddEnglishCounterW(query,L"\\Processor(_Total)\\% DPC Time",0,&dpc));
        TRY(PdhAddEnglishCounterW(query,L"\\Processor(_Total)\\% Interrupt Time",0,&intr));
    }
    ~CpuCounters() { if (query) PdhCloseQuery(query); }
    void Collect() { TRY(PdhCollectQueryData(query)); }
    double Read(PDH_HCOUNTER c)
    {
        PDH_FMT_COUNTERVALUE v{};
        TRY(PdhGetFormattedCounterValue(c,PDH_FMT_DOUBLE,nullptr,&v));
        TRY(v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA ? S_OK : E_FAIL);
        return v.doubleValue;
    }
};

static void Perf(const char *when)
{
    PERFORMANCE_INFORMATION info{};
    TRY(GetPerformanceInfo(&info,sizeof(info)) ? S_OK : E_FAIL);
    std::fprintf(out,"%s handles=%lu procs=%lu threads=%lu nonpaged=%zu paged=%zu available=%zu commit=%zu limit=%zu\n",
                 when,info.HandleCount,info.ProcessCount,info.ThreadCount,
                 info.KernelNonpaged*info.PageSize,info.KernelPaged*info.PageSize,
                 info.PhysicalAvailable*info.PageSize, info.CommitTotal*info.PageSize,
                 info.CommitLimit*info.PageSize);
}

static void Run(ID3D11Device *dev, ID3D11DeviceContext *ctx, IDXGIFactory2 *factory, HWND hwnd)
{
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11Texture2D> target, readback;
    D3D11_TEXTURE2D_DESC td{};
    td.Width=W; td.Height=H; td.MipLevels=td.ArraySize=1;
    td.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count=1;
    td.BindFlags=D3D11_BIND_RENDER_TARGET;
    if (hwnd) {
        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Width=W; sc.Height=H; sc.BufferCount=2;
        sc.Format=td.Format; sc.SampleDesc.Count=1;
        sc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.SwapEffect=flip ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
        TRY(factory->CreateSwapChainForHwnd(dev,hwnd,&sc,nullptr,nullptr,&swap));
        TRY(swap->GetBuffer(0,IID_PPV_ARGS(&target)));
    } else {
        TRY(dev->CreateTexture2D(&td,nullptr,&target));
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    TRY(dev->CreateRenderTargetView(target.Get(),nullptr,&rtv));
    td.Width=td.Height=1; td.Usage=D3D11_USAGE_STAGING;
    td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    TRY(dev->CreateTexture2D(&td,nullptr,&readback));
    CpuCounters cpu;
    for (int trial=0; trial!=2; ++trial) {
        unsigned n=0, checks=0;
        cpu.Collect();
        const double begin=Clock();
        double elapsed=0;
        do {
            MSG msg;
            while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
                TranslateMessage(&msg); DispatchMessageW(&msg);
            }
            const float color[4] = {float(n % 128) / 255.f,0.25f,0.375f,1.f};
            ctx->ClearRenderTargetView(rtv.Get(),color);
            if (!(n%16)) {
                // Force actual completion in both paths, including offscreen.
                D3D11_BOX box={0,0,0,1,1,1};
                ctx->CopySubresourceRegion(readback.Get(),0,0,0,0,target.Get(),0,&box);
                D3D11_MAPPED_SUBRESOURCE map{};
                TRY(ctx->Map(readback.Get(),0,D3D11_MAP_READ,0,&map));
                auto p=static_cast<const unsigned char *>(map.pData);
                const bool ok = p[2]==n%128 && p[1]==64 && p[0]==96 && p[3]==255;
                ctx->Unmap(readback.Get(),0);
                TRY(ok ? S_OK : E_FAIL);
                ++checks;
            }
            if (swap) {
                const HRESULT s=swap->Present(0,0);
                if (FAILED(s)) std::fprintf(out,"Present frame=%u reason=%08lx\n",n,
                    static_cast<unsigned long>(dev->GetDeviceRemovedReason()));
                TRY(s == DXGI_STATUS_OCCLUDED ? E_ABORT : s);
            }
            ++n;
            elapsed=Clock()-begin;
        } while (elapsed < (trial ? 3.0 : 0.65) || n%16!=1);
        cpu.Collect();
        TRY(dev->GetDeviceRemovedReason());
        if (trial) std::fprintf(out,"%s frames=%u elapsed=%.6f fps=%.3f checks=%u dpc=%.5f isr=%.5f\n",
            hwnd ? "window" : "offscreen",n,elapsed,n/elapsed,checks,cpu.Read(cpu.dpc),cpu.Read(cpu.intr));
    }
    ctx->ClearState();
    ctx->Flush();
}

static void Benchmark()
{
    DWORD session=0;
    ProcessIdToSessionId(GetCurrentProcessId(),&session);
    TRY(session && session==WTSGetActiveConsoleSessionId() ? S_OK : E_ACCESSDENIED);
    Perf("start");
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    TRY(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,
                          D3D11_SDK_VERSION,&dev,&fl,&ctx));
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIAdapter> base;
    ComPtr<IDXGIFactory2> factory;
    TRY(dev.As(&dxgi));
    TRY(dxgi->GetAdapter(&base));
    TRY(base.As(&adapter));
    TRY(adapter->GetParent(IID_PPV_ARGS(&factory)));
    DXGI_ADAPTER_DESC1 desc{};
    TRY(adapter->GetDesc1(&desc));
    std::fprintf(out,"adapter=%ls vendor=%04x device=%04x level=%04x session=%lu\n",
                 desc.Description,desc.VendorId,desc.DeviceId,static_cast<unsigned>(fl),session);
    TRY(!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
        !(desc.VendorId==0x1414 && desc.DeviceId==0x008c) &&
        wcsstr(desc.Description,L"PowerVR") != nullptr ? S_OK : E_FAIL);
    Run(dev.Get(),ctx.Get(),factory.Get(),nullptr);
    HWND hwnd=CreateWindowExW(0,L"STATIC",L"GPU restart test",WS_POPUP|WS_VISIBLE,
                              48,48,W,H,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    TRY(hwnd ? S_OK : E_FAIL);
    Run(dev.Get(),ctx.Get(),factory.Get(),hwnd);
    DestroyWindow(hwnd);
}

int main(int argc, char **argv)
{
    if (argc==2 && strcmp(argv[1],"--commit")==0) {
        PERFORMANCE_INFORMATION info{};
        if (!GetPerformanceInfo(&info,sizeof(info)) || info.CommitLimit < info.CommitTotal)
            return 1;
        std::printf("%zu\n",(info.CommitLimit-info.CommitTotal)*info.PageSize);
        return 0;
    }
    flip = argc==3 && strcmp(argv[2],"flip")==0;
    if ((!flip && argc!=2) || fopen_s(&out,argv[1],"w")!=0) return 2;
    std::setvbuf(out,nullptr,_IONBF,0);
    std::fprintf(out,"mode=%s\n",flip ? "flip" : "blt");
    int rc=0;
    try {
        Benchmark();
        Perf("finish");
        std::fprintf(out,"PASS\n");
    } catch (HRESULT) { rc=1; }
    std::fclose(out);
    return rc;
}
