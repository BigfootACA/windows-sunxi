/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "ort_ops.h"
#include "../vip_nbg.h"
#include <cstring>

namespace sunxi {
namespace ortops {
// One precompiled VIP graph embedded in a com.microsoft EPContext node.
// There is no filesystem access at partition or inference time. The KMD
// checks the original graph's authorization on every call, even cache hits.
struct NbgContext {
    struct Port {
        int64_t dims[6];
        size_t rank, bytes, slot;
        ONNXTensorElementDataType type;

        bool matches(const OrtApi *api, const OrtTensorTypeAndShapeInfo *shape) const {
            size_t actual = 0;
            ONNXTensorElementDataType dt;
            int64_t extents[6] = {};
            return shape && Good(api, api->GetTensorElementType(shape, &dt)) && dt == type &&
                Good(api, api->GetDimensionsCount(shape, &actual)) && actual == rank &&
                Good(api, api->GetDimensions(shape, extents, rank)) &&
                !std::memcmp(extents, dims, rank*sizeof(*dims));
        }

        bool load(const OrtApi *api, const OrtValueInfo *value, const uint8_t *entry, size_t size) {
            static constexpr ONNXTensorElementDataType types[] = {
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED, ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32, ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT32,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT64,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_DOUBLE, ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED, ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL
            };
            const uint32_t format = VipNbgU32(entry+28);
            if (format >= sizeof(types)/sizeof(types[0])) return false;
            type = types[format];
            rank = VipNbgU32(entry);
            bytes = size;
            if (!value || !rank || rank > 6 || type == ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED) return false;
            // VPMN lists the unit-stride axis first. Reversing shape
            // metadata makes contiguous ONNX tensors byte-identical.
            for (size_t i = 0; i < rank; ++i) dims[i] = VipNbgU32(entry + 4*(rank-i));
            const OrtTypeInfo *ti = nullptr;
            const OrtTensorTypeAndShapeInfo *shape = nullptr;
            return Good(api, api->GetValueInfoTypeInfo(value, &ti)) && ti &&
                   Good(api, api->CastTypeInfoToTensorInfo(ti, &shape)) && matches(api, shape);
        }
    };

    Port in[VIP_NBG_MAX_PORTS], out[VIP_NBG_MAX_PORTS];
    uint32_t inputs, outputs, bytes;
    std::unique_ptr<uint8_t[]> payload;
    static constexpr size_t Prefix = 12;

    bool read(const OrtApi *api, const OrtOpAttr *attr) {
        uint8_t small[1];
        size_t required = 0;
        auto *probe = api->ReadOpAttr(attr, ORT_OP_ATTR_STRING, small, sizeof(small), &required);
        if (probe) api->ReleaseStatus(probe);
        if (required < Prefix + 592 || required > Prefix + VIP_NBG_MAX_BLOB + 1) return false;
        payload.reset(new (std::nothrow) uint8_t[required]);
        size_t actual = 0;
        if (!payload || !Good(api, api->ReadOpAttr(attr, ORT_OP_ATTR_STRING, payload.get(), required, &actual)) ||
            actual != required || std::memcmp(payload.get(), "VIPNBG01", 8)) return false;
        bytes = VipNbgU32(payload.get() + 8);
        return bytes >= 592 && bytes <= VIP_NBG_MAX_BLOB &&
               (actual == Prefix + bytes || (actual == Prefix + bytes + 1 && payload[actual-1] == 0));
    }

    bool attributes(const OrtApi *api, const OrtNode *node) {
        const OrtOpAttr *attrs[10] = {}, *blob = nullptr;
        size_t count = 0;
        if (!Good(api, api->Node_GetNumAttributes(node, &count)) || count > 10 ||
            !Good(api, api->Node_GetAttributes(node,attrs,count))) return false;
        bool source = false, embedded = false;
        for (size_t i = 0; i < count; ++i) {
            const char *key = nullptr;
            if (!Good(api,api->OpAttr_GetName(attrs[i],&key)) || !key) return false;
            size_t length = 0;
            if (!std::strcmp(key,"source")) {
                char value[96] = {};
                constexpr size_t n = sizeof(SUNXI_NPU_EP_NAME)-1;
                if (source || !Good(api,api->ReadOpAttr(attrs[i],ORT_OP_ATTR_STRING,value,sizeof(value),&length)) ||
                    (length != n && length != n+1) || std::memcmp(value,SUNXI_NPU_EP_NAME,n+1)) return false;
                source = true;
            } else if (!std::strcmp(key,"ep_cache_context")) {
                if (blob) return false;
                blob = attrs[i];
            } else if (!std::strcmp(key,"embed_mode") || !std::strcmp(key,"main_context")) {
                int64_t flag = 0;
                if (!Good(api,api->ReadOpAttr(attrs[i],ORT_OP_ATTR_INT,&flag,sizeof(flag),&length)) ||
                    length != sizeof(flag) || flag != 1) return false;
                if (!std::strcmp(key,"embed_mode")) embedded = true;
            } else if (!std::strcmp(key,"max_size")) {
                // ORT materializes the schema default even when omitted.
                int64_t limit = 0;
                if (!Good(api,api->ReadOpAttr(attrs[i],ORT_OP_ATTR_INT,&limit,sizeof(limit),&length)) ||
                    length != sizeof(limit) || limit != 0) return false;
            } else if (std::strcmp(key,"partition_name") && std::strcmp(key,"notes")) return false;
        }
        return source && embedded && blob && read(api,blob);
    }

    bool ports(const OrtApi *api, const OrtGraph *partition, const OrtNode *node,
               const VIP_NBG_INFO &info, bool output) {
        const uint32_t count = output ? outputs : inputs;
        const auto *layout = output ? info.Out : info.In;
        Port *ports = output ? out : in;
        const OrtValueInfo *values[VIP_NBG_MAX_PORTS] = {}, *ordered[VIP_NBG_MAX_PORTS] = {};
        size_t n = 0;
        if (!Good(api,output ? api->Node_GetNumOutputs(node,&n) : api->Node_GetNumInputs(node,&n)) ||
            n != count || !Good(api,output ? api->Node_GetOutputs(node,values,n) :
                                            api->Node_GetInputs(node,values,n))) return false;
        if (partition &&
            (!Good(api,output ? api->Graph_GetNumOutputs(partition,&n) :
                               api->Graph_GetNumInputs(partition,&n)) || n != count ||
             !Good(api,output ? api->Graph_GetOutputs(partition,ordered,n) :
                               api->Graph_GetInputs(partition,ordered,n)))) return false;
        const auto *base = payload.get() + Prefix;
        const auto *entries = base + VipNbgU32(base + (output ? 384 : 376));
        uint32_t used = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (!ports[i].load(api,values[i],entries + i*VIP_NBG_PORT_ENTRY,layout[i].Bytes)) return false;
            if (!output) {
                const OrtValue *init = nullptr;
                if (!Good(api,api->ValueInfo_GetInitializerValue(values[i],&init)) || init) return false;
            }
            if (!partition) continue;
            const char *name = nullptr;
            if (!Good(api,api->GetValueInfoName(values[i],&name)) || !name || !*name) return false;
            uint32_t j = 0;
            for (; j < count; ++j) {
                const char *other = nullptr;
                if (!ordered[j] || !Good(api,api->GetValueInfoName(ordered[j],&other)) || !other) return false;
                if (!std::strcmp(name,other)) break;
            }
            if (j == count || (used & (1u << j))) return false;
            used |= 1u << j;
            ports[i].slot = j;
        }
        return true;
    }

    static bool lower(const OrtApi *api, uint32_t caps, const OrtNode *node,
                      const OrtGraph *partition, std::unique_ptr<NbgContext> &result) {
        const char *op = nullptr, *domain = nullptr;
        int version = 0;
        if (!(caps & SUNXI_NPU_CAP_NBG_GRAPH) || !Good(api,api->Node_GetOperatorType(node,&op)) ||
            !op || std::strcmp(op,"EPContext") || !Good(api,api->Node_GetDomain(node,&domain)) ||
            !domain || std::strcmp(domain,"com.microsoft") ||
            !Good(api,api->Node_GetSinceVersion(node,&version)) || version != 1) return false;
        std::unique_ptr<NbgContext> graph(new (std::nothrow) NbgContext{});
        VIP_NBG_INFO info = {};
        if (!graph || !graph->attributes(api,node) ||
            !VipNbgReadInfo(graph->payload.get()+Prefix,graph->bytes,&info) || info.Version < 0x1001e ||
            (info.Large && !(caps & SUNXI_NPU_CAP_NBG_LARGE)) ||
            info.Target != 0x1000003b || (VipNbgNeedsPorts(&info) && !(caps & SUNXI_NPU_CAP_NBG_TENSORS)))
            return false;
        graph->inputs = info.Inputs;
        graph->outputs = info.Outputs;
        if (!graph->ports(api,partition,node,info,false) || !graph->ports(api,partition,node,info,true))
            return false;
        result = std::move(graph);
        return true;
    }

    OrtStatus *compute(const OrtApi *api, SUNXI_NPU_EP_HANDLE h, OrtKernelContext *ctx) const {
        SUNXI_NBG_INPUT src[VIP_NBG_MAX_PORTS];
        SUNXI_NBG_OUTPUT dst[VIP_NBG_MAX_PORTS];
        size_t nx = 0, ny = 0;
        if (auto *s = api->KernelContext_GetInputCount(ctx,&nx)) return s;
        if (auto *s = api->KernelContext_GetOutputCount(ctx,&ny)) return s;
        if (nx != inputs || ny != outputs) return api->CreateStatus(ORT_INVALID_ARGUMENT,"NBG port count");
        for (uint32_t i = 0; i < inputs; ++i) {
            const OrtValue *tensor = nullptr;
            if (auto *s = api->KernelContext_GetInput(ctx,in[i].slot,&tensor)) return s;
            if (!tensor) return api->CreateStatus(ORT_INVALID_ARGUMENT,"Missing NBG input");
            OrtTensorTypeAndShapeInfo *shape = nullptr;
            if (auto *s = api->GetTensorTypeAndShape(tensor,&shape)) return s;
            const bool valid = in[i].matches(api,shape);
            api->ReleaseTensorTypeAndShapeInfo(shape);
            if (auto *s = api->GetTensorSizeInBytes(tensor,&src[i].Bytes)) return s;
            if (!valid || src[i].Bytes != in[i].bytes) return api->CreateStatus(ORT_INVALID_ARGUMENT,"NBG input layout");
            if (auto *s = api->GetTensorData(tensor,&src[i].Data)) return s;
        }
        for (uint32_t i = 0; i < outputs; ++i) {
            OrtValue *tensor = nullptr;
            if (auto *s = api->KernelContext_GetOutput(ctx,out[i].slot,out[i].dims,out[i].rank,&tensor)) return s;
            if (!tensor) return api->CreateStatus(ORT_FAIL,"Missing NBG output");
            if (auto *s = api->GetTensorSizeInBytes(tensor,&dst[i].Bytes)) return s;
            if (dst[i].Bytes != out[i].bytes) return api->CreateStatus(ORT_INVALID_ARGUMENT,"NBG output layout");
            if (auto *s = api->GetTensorMutableData(tensor,&dst[i].Data)) return s;
        }
        uint32_t sequence = 0;
        const int rc = SunxiNpuEpRunNbgTensors(h,payload.get()+Prefix,bytes,src,inputs,dst,outputs,&sequence);
        if (static_cast<uint32_t>(rc) == 0xc0000022u) // STATUS_ACCESS_DENIED
            return api->CreateStatus(ORT_EP_FAIL,"VIP9000 NBG authorization denied");
        if (rc || !sequence) return api->CreateStatus(ORT_EP_FAIL,"VIP9000 NBG execution failed");
        return nullptr;
    }
};
} // namespace ortops
} // namespace sunxi
