/* SPDX-License-Identifier: GPL-2.0-or-later */
// Shared tensor layouts, inputs and independent numeric references.
// The Windows probe uses committed resources on the selected DXCore LUID.
#include "dml_probe_case.h"
#ifdef SUNXI_DML_DEVICE_TEST
#include "vip_matrix.h"
#include <algorithm>
#include <cmath>
#define DML_VALIDATE(e) do { if (!(e)) throw __LINE__; } while (0)
#else
#define DML_VALIDATE(e) assert(e)
#endif
namespace mapped {
constexpr auto fp = DML_TENSOR_DATA_TYPE_FLOAT32;
constexpr auto halfType = DML_TENSOR_DATA_TYPE_FLOAT16;
constexpr auto u8 = DML_TENSOR_DATA_TYPE_UINT8;
constexpr auto s8 = DML_TENSOR_DATA_TYPE_INT8;
static unsigned cases;
static size_t valuesChecked;

#ifdef SUNXI_DML_DEVICE_TEST
static ID3D12Device *device;
static SUNXI_NPU_EP_HANDLE session;
static uint64_t completed()
{
    SUNXI_NPU_EP_DEVICE_INFO state = {};
    DML_VALIDATE(!SunxiNpuEpQueryDeviceInfo(session,&state));
    return state.JobsCompleted;
}
#else
static const auto session = &simulated;
static uint64_t completed() { return calls.load(); }
#endif

struct TensorBuffer {
    UINT dims[4], steps[4];
    DML_BUFFER_TENSOR_DESC b = {};
    DML_TENSOR_DESC tensor = {};
    DML_BUFFER_BINDING view = {};
#ifdef SUNXI_DML_DEVICE_TEST
    ComPtr<ID3D12Resource> res;
    ~TensorBuffer() { if (data) res->Unmap(0,nullptr); }
#else
    ID3D12Resource res;
#endif
    uint8_t *data = nullptr;
    unsigned item = 0;
    void init(DML_TENSOR_DATA_TYPE type, UINT n = 1, UINT c = 1, UINT rows = 1, UINT cols = 1,
              unsigned broadcast = 0, unsigned gap = 0) {
        dims[0] = n; dims[1] = c; dims[2] = rows; dims[3] = cols;
        item = (type == fp || type == DML_TENSOR_DATA_TYPE_INT32) ? 4 : type == halfType ? 2 : 1;
        unsigned span = 1;
        for (int axis = 3; axis >= 0; --axis) {
            if (axis == 2) span += gap;
            const bool shared = (broadcast & (1u << axis)) != 0;
            steps[axis] = shared ? 0 : span;
            if (!shared) span *= dims[axis];
        }
        b.DataType = type;
        b.DimensionCount = 4;
        b.Sizes = dims;
        b.Strides = steps;
        b.TotalTensorSizeInBytes = (span*item+3u) & ~3u;
        tensor = {DML_TENSOR_TYPE_BUFFER,&b};
#ifdef SUNXI_DML_DEVICE_TEST
        DML_VALIDATE(SUCCEEDED(MakeBuffer(device,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ,
                                          &res,b.TotalTensorSizeInBytes+32)));
        view = {res.Get(),16,b.TotalTensorSizeInBytes};
        const D3D12_RANGE none = {};
        void *base = nullptr;
        DML_VALIDATE(SUCCEEDED(res->Map(0,&none,&base)) && base);
        std::memset(base,0xdd,view.SizeInBytes+32);
        data = static_cast<uint8_t *>(base)+16;
#else
        view = {&res,16,b.TotalTensorSizeInBytes};
        res.data.assign(view.SizeInBytes+32, 0xdd);
        data = res.data.data()+16;
#endif
    }
    DML_BINDING_DESC bind() { return {DML_BINDING_TYPE_BUFFER,&view}; }
    void put(size_t index, float value) {
        if (item == 4) std::memcpy(data+4*index,&value,4);
        else {
            const auto bits = sunxi::ToHalf(value);
            std::memcpy(data+2*index,&bits,2);
        }
    }
    unsigned offset(unsigned plane, unsigned row, unsigned col) const {
        return plane / dims[1]*steps[0] + plane % dims[1]*steps[1] + row*steps[2] + col*steps[3];
    }
    void intact() const {
#ifdef SUNXI_DML_DEVICE_TEST
        for (unsigned i = 0; i < 16; ++i) {
            DML_VALIDATE((data-16)[i] == 0xdd && data[view.SizeInBytes+i] == 0xdd);
        }
#else
        DML_VALIDATE(!res.mapped);
        for (unsigned i = 0; i < 16; ++i) {
            DML_VALIDATE(res.data[i] == 0xdd && res.data[res.data.size()-1-i] == 0xdd);
        }
#endif
    }
};

static void Floating(bool half, bool ta, bool tb, bool zero)
{
    const auto type = half ? halfType : fp;
    constexpr unsigned n = 2, c = 2, rows = 65, cols = 3, k = 13;
    TensorBuffer a,b,bias,y;
    a.init(type,n,c,ta?k:rows,ta?rows:k,0,2);
    b.init(type,n,c,tb?cols:k,tb?k:cols,3);
    bias.init(type,n,c,rows,cols,7);
    y.init(type,n,c,rows,cols);
    auto left = [zero](unsigned p, unsigned i, unsigned t) {
        return zero ? 0.f : float(int((i+3*p+2*t)%11)-5)*0.25f;
    };
    auto right = [](unsigned t, unsigned j) { return float(int((3*t+j)%7)-3)*0.5f; };
    for (unsigned p = 0; p < n*c; ++p)
        for (unsigned i = 0; i < rows; ++i)
            for (unsigned t = 0; t < k; ++t)
                a.put(a.offset(p,ta?t:i,ta?i:t),left(p,i,t));
    for (unsigned j = 0; j < cols; ++j) {
        for (unsigned t = 0; t < k; ++t) b.put(b.offset(0,tb?j:t,tb?t:j),right(t,j));
        bias.put(j,float(j)-1);
    }
    DML_ACTIVATION_RELU_OPERATOR_DESC activation = {};
    DML_OPERATOR_DESC relu = {DML_OPERATOR_ACTIVATION_RELU,&activation};
    DML_GEMM_OPERATOR_DESC desc = {&a.tensor,&b.tensor,zero?nullptr:&bias.tensor,&y.tensor,
        ta?DML_MATRIX_TRANSFORM_TRANSPOSE:DML_MATRIX_TRANSFORM_NONE,
        tb?DML_MATRIX_TRANSFORM_TRANSPOSE:DML_MATRIX_TRANSFORM_NONE,1.5f,-0.5f,tb?&relu:nullptr};
    const DML_OPERATOR_DESC op = {DML_OPERATOR_GEMM,&desc};
    DML_BINDING_DESC input[] = {a.bind(),b.bind(),zero?DML_BINDING_DESC{DML_BINDING_TYPE_NONE,nullptr}:bias.bind()};
    auto output = y.bind();
    uint32_t seq = 0;
    auto run = [&]() { return SunxiNpuRunDirectML(session,&op,3,input,&output,&seq); };
    const auto before = completed();
#ifndef SUNXI_DML_DEVICE_TEST
    const auto initial = y.res.data;
    --y.view.SizeInBytes;
    DML_VALIDATE(run() == E_INVALIDARG && !seq && calls == before);
    ++y.view.SizeInBytes;
    const unsigned stride = a.steps[0];
    a.steps[0] = UINT32_MAX;
    DML_VALIDATE(run() == E_INVALIDARG && !seq && calls == before);
    a.steps[0] = stride;
    a.put(0,INFINITY);
    DML_VALIDATE(run() == E_INVALIDARG && !seq && calls == before);
    a.put(0,left(0,0,0));
    InjectOfflineFault(CorruptTail);
    DML_VALIDATE(run() == E_FAIL && !seq && calls == before+1 && y.res.data == initial);
    DML_VALIDATE(run() == S_OK && seq && calls > before+1);
#else
    DML_VALIDATE(run() == S_OK && seq && completed() > before);
#endif
    for (unsigned p = 0; p < n*c; ++p) for (unsigned i = 0; i < rows; ++i)
        for (unsigned j = 0; j < cols; ++j) {
            double sum = 0;
            for (unsigned t = 0; t < k; ++t) sum += left(p,i,t)*right(t,j);
            const double value = sum*1.5 + (zero ? 0 : -0.5*(double(j)-1));
            const float expected = float(tb && value < 0 ? 0 : value);
            const float got = sunxi::FloatValue(y.data,y.offset(p,i,j),half);
            DML_VALIDATE(got == expected);
            ++valuesChecked;
        }
    for (auto *tensor : {&a,&b,&bias,&y}) tensor->intact();
    ++cases;
}

static void Quantized(unsigned flags, unsigned depth, bool expanded)
{
    const auto at = flags&1 ? s8 : u8, bt = flags&2 ? s8 : u8, yt = flags&4 ? s8 : u8;
    constexpr unsigned rows = 9, cols = 4;
    const int az = at == s8 ? -11 : 104, bz = expanded ? 0 : bt == s8 ? -9 : 123;
    const int yz = yt == s8 ? -13 : 109;
    TensorBuffer a, b, y, xs, xz, ws, wz, ys, oz;
    a.init(at,2,1,rows,depth,0,3);
    b.init(bt,2,1,depth,cols,1);
    y.init(yt,2,1,rows,cols);
    xs.init(fp); xs.put(0,0.25f);
    ws.init(fp); ws.put(0,0.25f);
    ys.init(fp); ys.put(0,1.f);
    xz.init(at); xz.data[0] = uint8_t(az);
    wz.init(bt); wz.data[0] = uint8_t(bz);
    oz.init(yt); oz.data[0] = uint8_t(yz);
    auto x = [](unsigned p, unsigned r, unsigned k) { return int((p+r+3*k)%13)-6; };
    auto w = [expanded](unsigned k,unsigned j) {
        if (!j) return 0;
        if (expanded) return j == 3 ? 255 : j == 2 ? 128 : 1;
        return int((k+7*j)%13)-6;
    };
    for (unsigned p = 0; p < 2; ++p) for (unsigned r = 0; r < rows; ++r)
        for (unsigned k = 0; k < depth; ++k) a.data[a.offset(p,r,k)] = uint8_t(x(p,r,k)+az);
    for (unsigned k = 0; k < depth; ++k) for (unsigned j = 0; j < cols; ++j)
        b.data[b.offset(0,k,j)] = uint8_t(w(k,j)+bz);
    DML_QUANTIZED_LINEAR_MATRIX_MULTIPLY_OPERATOR_DESC desc = {
        &a.tensor,&xs.tensor,&xz.tensor,&b.tensor,&ws.tensor,expanded?nullptr:&wz.tensor,
        &ys.tensor,&oz.tensor,&y.tensor};
    const DML_OPERATOR_DESC op = {DML_OPERATOR_QUANTIZED_LINEAR_MATRIX_MULTIPLY,&desc};
    DML_BINDING_DESC inputs[] = {a.bind(),xs.bind(),xz.bind(),b.bind(),ws.bind(),wz.bind(),ys.bind(),oz.bind()};
    if (expanded) inputs[5] = {DML_BINDING_TYPE_NONE,nullptr};
    auto output = y.bind();
    uint32_t sequence = 72;
    auto run = [&]() { return SunxiNpuRunDirectML(session,&op,8,inputs,&output,&sequence); };
    const auto before = completed();
#ifndef SUNXI_DML_DEVICE_TEST
    const auto original = y.res.data;
    if (expanded && depth > SUNXI_WIDE_WEIGHTS/3) {
        DML_VALIDATE(run() == DXGI_ERROR_UNSUPPORTED && !sequence && calls == before && y.res.data == original);
        return;
    }
    ws.put(0,0);
    DML_VALIDATE(run() == E_INVALIDARG && !sequence && calls == before);
    ws.put(0,0.25f);
    InjectOfflineFault(Timeout);
    DML_VALIDATE(run() == E_FAIL && !sequence && calls == before+1 && y.res.data == original);
    DML_VALIDATE(run() == S_OK && sequence && calls > before+1);
#else
    if (expanded && depth > SUNXI_WIDE_WEIGHTS/3) {
        DML_VALIDATE(run() == DXGI_ERROR_UNSUPPORTED && !sequence && completed() == before);
        return;
    }
    DML_VALIDATE(run() == S_OK && sequence && completed() > before);
#endif
    for (unsigned p = 0; p < 2; ++p) for (unsigned r = 0; r < rows; ++r)
        for (unsigned j = 0; j < cols; ++j) {
            int sum = 0;
            for (unsigned k = 0; k < depth; ++k) sum += x(p,r,k)*w(k,j);
            const int value = int(std::nearbyint(sum / 16.0)) + yz;
            const int expected = yt == s8 ? std::clamp(value,-128,127) : std::clamp(value,0,255);
            DML_VALIDATE(y.data[y.offset(p,r,j)] == uint8_t(expected));
            ++valuesChecked;
        }
    for (auto *tensor : {&a,&b,&y,&xs,&xz,&ws,&wz,&ys,&oz}) tensor->intact();
    ++cases;
}

static size_t Convolution(unsigned flags, bool point)
{
    const auto xt = flags&1 ? s8 : u8, wt = flags&2 ? s8 : u8, yt = flags&4 ? s8 : u8;
    constexpr unsigned images = 2, groups = 2, filters = 4;
    const unsigned depth = point ? 17u : 3u, channels = depth*groups;
    const unsigned h = point ? 9u : 35u, w = point ? 13u : 65u;
    const unsigned side = point ? 1u : 3u, taps = depth*side*side;
    const UINT strides[] = {point ? 2u : 1u, 2}, dilation[] = {1,point ? 1u : 2u};
    const UINT start[] = {point ? 0u : 1u, point ? 0u : 2u}, end[] = {0,point ? 0u : 1u};
    const unsigned oh = (h + start[0] + end[0] - side)/strides[0] + 1;
    const unsigned ow = (w + start[1] + end[1] - 1 - (side-1)*dilation[1])/strides[1]+1;
    TensorBuffer x, xs, xz, weight, ws, wz, bias, ys, yz, y;
    x.init(xt,images,channels,h,w);
    weight.init(wt,filters,depth,side,side);
    y.init(yt,images,filters,oh,ow);
    const int az = xt == s8 ? -9 : 97, oz = yt == s8 ? -15 : 111;
    xs.init(fp); xs.put(0,0.5f); ys.init(fp); ys.put(0,1.f);
    xz.init(xt); xz.data[0] = uint8_t(az); yz.init(yt); yz.data[0] = uint8_t(oz);
    ws.init(fp,1,filters);
    wz.init(wt,1,filters);
    bias.init(DML_TENSOR_DATA_TYPE_INT32,1,filters);
    auto sample = [](unsigned i) { return int((i*17+i/23)%51)-25; };
    auto coeff = [](unsigned i) { return int((i*5+i/7)%11)-5; };
    const float scales[] = {0.125f,0.25f,0.5f,1.f};
    const bool omitted = wt == s8 && point;
    for (unsigned f = 0; f < filters; ++f) {
        ws.put(f,scales[f]);
        const int32_t offset = int(f)*11-15;
        std::memcpy(bias.data+4*f,&offset,4);
        const int center = omitted ? 0 : (wt == s8 ? -11 : 124)+int(f);
        wz.data[f] = uint8_t(center);
        for (unsigned i = 0; i < taps; ++i) weight.data[f*taps+i] = uint8_t(center+coeff(f*taps+i));
    }
    for (unsigned i = 0; i < images*channels*h*w; ++i) x.data[i] = uint8_t(az+sample(i));
    DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC desc = {
        &x.tensor,&xs.tensor,&xz.tensor,&weight.tensor,&ws.tensor,omitted?nullptr:&wz.tensor,
        &bias.tensor,&ys.tensor,&yz.tensor,&y.tensor,2,strides,dilation,start,end,groups};
    DML_OPERATOR_DESC op = {DML_OPERATOR_QUANTIZED_LINEAR_CONVOLUTION,&desc};
    DML_BINDING_DESC inputs[] = {x.bind(),xs.bind(),xz.bind(),weight.bind(),ws.bind(),wz.bind(),
                                  bias.bind(),ys.bind(),yz.bind()};
    if (omitted) inputs[5] = {DML_BINDING_TYPE_NONE,nullptr};
    auto output = y.bind();
    uint32_t seq = 41;
    auto run = [&] { return SunxiNpuRunDirectML(session,&op,9,inputs,&output,&seq); };
    const auto before = completed();
#ifndef SUNXI_DML_DEVICE_TEST
    const auto initial = y.res.data;
    ws.put(3,NAN);
    DML_VALIDATE(run() == E_INVALIDARG && !seq && before == calls && y.res.data == initial);
    ws.put(3,scales[3]);
    if (!omitted) {
        const uint8_t saved = weight.data[filters*taps-1];
        weight.data[filters*taps-1] = wt == s8 ? 127 : 255;
        DML_VALIDATE(run() == DXGI_ERROR_UNSUPPORTED && !seq && before == calls && y.res.data == initial);
        weight.data[filters*taps-1] = saved;
    }
    ID3D12Device5 gpu;
    ID3D12GraphicsCommandList4 list;
    ID3D12MetaCommand *cmd = nullptr;
    DML_VALIDATE(SunxiNpuRecordDirectML(&gpu,&list,&op,9,inputs,&output,&cmd) == DXGI_ERROR_UNSUPPORTED);
    DML_VALIDATE(!list.recorded && !cmd);
#endif
    DML_VALIDATE(run() == S_OK && completed() > before && seq);
    for (unsigned n = 0; n < images; ++n) for (unsigned f = 0; f < filters; ++f)
        for (unsigned r = 0; r < oh; ++r) for (unsigned col = 0; col < ow; ++col) {
            int value = int(f)*11-15;
            for (unsigned z = 0; z < depth; ++z) for (unsigned i = 0; i < side; ++i)
                for (unsigned j = 0; j < side; ++j) {
                    const unsigned row = r*strides[0]+i*dilation[0]-start[0];
                    const unsigned ix = col*strides[1]+j*dilation[1]-start[1];
                    if (row >= h || ix >= w) continue;
                    const unsigned c = f/(filters/groups)*depth + z;
                    value += sample(((n*channels+c)*h+row)*w+ix)*coeff(((f*depth+z)*side+i)*side+j);
                }
            const int result = int(std::nearbyint(double(value)*scales[f]*0.5)) + oz;
            const int expected = yt == s8 ? std::clamp(result,-128,127) : std::clamp(result,0,255);
            DML_VALIDATE(y.data[((n*filters+f)*oh+r)*ow+col] == uint8_t(expected));
        }
    y.intact();
    return images*filters*oh*ow;
}

static void Test()
{
    size_t convValues = 0;
    for (unsigned mode = 0; mode < 8; ++mode)
        convValues += Convolution(mode, true) + Convolution(mode, false);
    std::printf("PASS mapped DML signed, grouped and per-channel convolution, 16 graphs, %zu values\n",convValues);
#ifndef SUNXI_DML_DEVICE_TEST
    DmlGemmSample probe;
    ID3D12Resource resource;
    resource.data.resize(probe.Total);
    probe.fill(resource.data.data());
    uint32_t seq = 0;
    DML_VALIDATE(probe.mapped(&simulated,&resource,&seq) == S_OK && seq);
    DML_VALIDATE(probe.check(resource.data.data()+probe.Y));
    puts("PASS mapped DML board probe data and independent 4-value reference");
#endif
    for (unsigned mode = 0; mode < 8; ++mode) {
        Floating((mode&1)!=0,(mode&2)!=0,(mode&4)!=0,false);
        Quantized(mode,19,false);
    }
    Floating(true,false,false,true);
    Floating(false,true,true,true);
    Quantized(0,480,true);
    Quantized(0,481,true);
    Quantized(7,1440,false);
    std::printf("PASS mapped DML GEMM and quantized matrices, %u graphs, %zu values, expanded tap limit\n",
                cases,valuesChecked);
}
} // namespace mapped
#undef DML_VALIDATE
