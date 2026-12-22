/* SPDX-License-Identifier: GPL-2.0-or-later */
// Logical FP convolution. Preserve the node's input order even if the
// partition drops initializers or presents graph arguments in another order.
static bool LowerFloatConv(const OrtApi *api, const OrtNode *node, const OrtGraph *partition, Plan &op)
{
    const OrtValueInfo *args[3] = {}, *y = nullptr;
    const char *domain = nullptr;
    size_t count = 0, outputs = 0;
    if (!Ok(api,api->Node_GetDomain(node,&domain)) ||
        (domain && *domain && std::strcmp(domain,"ai.onnx")) ||
        !Ok(api,api->Node_GetNumInputs(node,&count)) || (count != 2 && count != 3) ||
        !Ok(api,api->Node_GetNumOutputs(node,&outputs)) || outputs != 1 ||
        !Ok(api,api->Node_GetInputs(node,args,count)) || !Ok(api,api->Node_GetOutputs(node,&y,1)))
        return false;
    std::unique_ptr<FloatBinding> binding(new (std::nothrow) FloatBinding{});
    if (!binding || !binding->y.load(api,y,true) || binding->y.rank != 4) return false;
    const auto type = binding->y.type;
    const bool half = type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
    if (!half && type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) return false;
    const unsigned width = half ? 2u : 4u;
    if (binding->y.count > sunxi::MaxTensorBytes/width) return false;
    for (unsigned i = 0; i < count; ++i) {
        auto &t = binding->in[i];
        if (!t.load(api,args[i],i == 0) || t.type != type ||
            t.rank != (i == 2 ? 1u : 4u) || t.count > sunxi::MaxTensorBytes/width) return false;
    }
    const auto &w = binding->in[1];
    const auto &x = binding->in[0];
    if (x.data || w.dims[0] < 1 || w.dims[0] > sunxi::MaxChannels ||
        w.dims[1] < 1 || w.dims[1] > sunxi::MaxChannels ||
        (w.dims[2] != 1 && w.dims[2] != 3 && w.dims[2] != 5 && w.dims[2] != 7) || w.dims[3] != w.dims[2] ||
        (count == 3 && binding->in[2].dims[0] != w.dims[0])) return false;
    op.plane.kernel = static_cast<unsigned>(w.dims[2]);
    if (!Attributes(api,node,op)) return false;
    op.depth = static_cast<unsigned>(w.dims[1]);
    op.inputs = op.groups*op.depth;
    op.outputs = static_cast<unsigned>(w.dims[0]);
    if (op.inputs > sunxi::MaxChannels || op.outputs%op.groups ||
        (x.dims[1] != -1 && x.dims[1] != op.inputs) ||
        (binding->y.dims[1] != -1 && binding->y.dims[1] != op.outputs)) return false;
    for (unsigned i = 0; i < 4; ++i) {
        const int64_t limit = i ? sunxi::MaxPlane : sunxi::MaxBatch;
        if (x.dims[i] > limit || binding->y.dims[i] > limit) return false;
    }
    if (x.dims[0] > 0 && binding->y.dims[0] > 0 && x.dims[0] != binding->y.dims[0]) return false;
    if (x.dims[2] > 0 && x.dims[3] > 0) {
        auto p = op.plane;
        p.h = static_cast<unsigned>(x.dims[2]);
        p.w = static_cast<unsigned>(x.dims[3]);
        if (!op.geometry(x.dims[0] > 0 ? static_cast<unsigned>(x.dims[0]) : 1u,p,true) ||
            (binding->y.dims[2] > 0 && binding->y.dims[2] != p.rows()) ||
            (binding->y.dims[3] > 0 && binding->y.dims[3] != p.cols())) return false;
    }
    if (!partition) return true;
    const OrtValueInfo *ordered[3] = {};
    size_t slots = 0;
    if (!Ok(api,api->Graph_GetNumInputs(partition,&slots)) || !slots || slots > 3 ||
        !Ok(api,api->Graph_GetInputs(partition,ordered,slots))) return false;
    for (unsigned i = 0; i < count; ++i) {
        auto &t = binding->in[i];
        if (t.data) {
            const size_t bytes = t.count*width;
            binding->constant[i].reset(new (std::nothrow) uint8_t[bytes]);
            if (!binding->constant[i]) return false;
            std::memcpy(binding->constant[i].get(),t.data,bytes);
            t.data = nullptr;
        } else {
            const char *name = nullptr;
            if (!Ok(api,api->GetValueInfoName(args[i],&name)) || !name || !*name) return false;
            size_t j = 0;
            for (; j < slots; ++j) {
                const char *other = nullptr;
                if (!Ok(api,api->GetValueInfoName(ordered[j],&other)) || !other) return false;
                if (!std::strcmp(name,other)) break;
            }
            if (j == slots) return false;
            binding->slot[i] = j;
        }
    }
    binding->count = count;
    op.floating = std::move(binding);
    return true;
}

static OrtStatus *RunFloatConv(const OrtApi *api, SUNXI_NPU_EP_HANDLE h, const Plan &plan,
                               OrtKernelContext *ctx)
{
    const auto &binding = *plan.floating;
    sunxi::FloatConv conv;
    conv.inputs = plan.inputs;
    conv.outputs = plan.outputs;
    conv.groups = plan.groups;
    conv.half = binding.y.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
    conv.p = plan.plane;
    const void *data[3] = {};
    for (size_t i = 0; i < binding.count; ++i) {
        const auto &t = binding.in[i];
        data[i] = binding.constant[i].get();
        if (data[i]) continue;
        const OrtValue *arg = nullptr;
        if (auto *s = api->KernelContext_GetInput(ctx,binding.slot[i],&arg)) return s;
        if (!arg) return api->CreateStatus(ORT_INVALID_ARGUMENT,"Missing floating convolution operand");
        OrtTensorTypeAndShapeInfo *shape = nullptr;
        if (auto *s = api->GetTensorTypeAndShape(arg,&shape)) return s;
        int64_t dims[4] = {};
        size_t rank = 0, bytes = 0;
        ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        bool valid = Ok(api,api->GetTensorElementType(shape,&type)) && type == t.type &&
                     Ok(api,api->GetDimensionsCount(shape,&rank)) && rank == t.rank &&
                     Ok(api,api->GetDimensions(shape,dims,rank));
        api->ReleaseTensorTypeAndShapeInfo(shape);
        for (size_t j = 0; valid && j < rank; ++j)
            valid = dims[j] > 0 && (t.dims[j] == -1 || t.dims[j] == dims[j]);
        if (!valid) return api->CreateStatus(ORT_INVALID_ARGUMENT,"Floating convolution shape mismatch");
        if (!i) {
            if (dims[0] > sunxi::MaxBatch || dims[1] != conv.inputs ||
                dims[2] > sunxi::MaxPlane || dims[3] > sunxi::MaxPlane)
                return api->CreateStatus(ORT_INVALID_ARGUMENT,"Floating convolution input limits");
            conv.images = static_cast<unsigned>(dims[0]);
            conv.p.h = static_cast<unsigned>(dims[2]);
            conv.p.w = static_cast<unsigned>(dims[3]);
            if (!plan.geometry(conv.images,conv.p,true) || !conv.valid())
                return api->CreateStatus(ORT_INVALID_ARGUMENT,"Floating convolution output limits");
        }
        if (auto *s = api->GetTensorSizeInBytes(arg,&bytes)) return s;
        if (bytes != (i ? t.count : conv.inputCount())*conv.width())
            return api->CreateStatus(ORT_INVALID_ARGUMENT,"Floating convolution operand length");
        if (auto *s = api->GetTensorData(arg,&data[i])) return s;
        if (!data[i]) return api->CreateStatus(ORT_INVALID_ARGUMENT,"Empty floating convolution operand");
    }
    const int64_t dims[] = {conv.images,conv.outputs,conv.p.rows(),conv.p.cols()};
    for (size_t i = 0; i < 4; ++i) {
        if (binding.y.dims[i] > 0 && dims[i] != binding.y.dims[i])
            return api->CreateStatus(ORT_INVALID_ARGUMENT,"Floating convolution output shape");
    }
    OrtValue *output = nullptr;
    if (auto *s = api->KernelContext_GetOutput(ctx,0,dims,4,&output)) return s;
    if (!output) return api->CreateStatus(ORT_FAIL,"Missing floating convolution output");
    size_t capacity = 0;
    if (auto *s = api->GetTensorSizeInBytes(output,&capacity)) return s;
    if (capacity != conv.outputCount()*conv.width())
        return api->CreateStatus(ORT_INVALID_ARGUMENT,"Floating convolution output length");
    void *result = nullptr;
    if (auto *s = api->GetTensorMutableData(output,&result)) return s;
    const int rc = conv.run(h,data[0],data[1],data[2],result,nullptr);
    if (rc == -1) return api->CreateStatus(ORT_INVALID_ARGUMENT,"Invalid or nonfinite floating convolution data");
    if (rc == -2) return api->CreateStatus(ORT_FAIL,"Floating convolution buffer allocation failed");
    return rc ? api->CreateStatus(ORT_EP_FAIL,"VIP9000 floating convolution failed") : nullptr;
}
