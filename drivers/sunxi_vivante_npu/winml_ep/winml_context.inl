/* SPDX-License-Identifier: GPL-2.0-or-later */
// Run an ONNX model produced by wrap_nbg.py. Bind the raw files in
// input0..inputN and output0..outputN order, without an app-local EP.
template<class Info>
int RunContext(Runtime &r, size_t count, wchar_t **files, Info info)
{
    const auto *api = r.api;
    size_t nx = 0, ny = 0;
    r.check(api->SessionGetInputCount(r.session,&nx));
    r.check(api->SessionGetOutputCount(r.session,&ny));
    if (!nx || nx > 16 || !ny || ny > 16 || count != nx+1+ny ||
        std::wcscmp(files[nx],L"--reference"))
        throw std::runtime_error("Supply every input followed by --reference and every output");

    r.check(api->CreateCpuMemoryInfo(OrtArenaAllocator,OrtMemTypeDefault,&r.memory));
    std::vector<std::string> names(nx+ny);
    std::vector<const char *> ports(nx+ny);
    std::vector<std::vector<uint8_t>> buffers(nx+ny), reference(ny);
    using Tensor = std::unique_ptr<OrtValue,decltype(api->ReleaseValue)>;
    std::vector<Tensor> tensors;
    tensors.reserve(nx+ny);
    std::vector<const OrtValue *> inputs(nx);
    std::vector<OrtValue *> outputs(ny);
    size_t inputBytes = 0, outputBytes = 0;
    for (size_t i = 0; i < nx+ny; ++i) {
        const bool input = i < nx;
        const size_t index = input ? i : i-nx;
        names[i] = (input ? "input" : "output") + std::to_string(index);
        ports[i] = names[i].c_str();
        OrtTypeInfo *raw = nullptr;
        if (input) r.check(api->SessionGetInputTypeInfo(r.session,index,&raw));
        else r.check(api->SessionGetOutputTypeInfo(r.session,index,&raw));
        std::unique_ptr<OrtTypeInfo,decltype(api->ReleaseTypeInfo)> type(raw,api->ReleaseTypeInfo);
        const OrtTensorTypeAndShapeInfo *desc = nullptr;
        r.check(api->CastTypeInfoToTensorInfo(type.get(),&desc));
        if (!desc) throw std::runtime_error("Context port must be a tensor");
        size_t rank = 0;
        int64_t dims[6] = {};
        ONNXTensorElementDataType kind = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        r.check(api->GetDimensionsCount(desc,&rank));
        if (!rank || rank > 6) throw std::runtime_error("Invalid context rank");
        r.check(api->GetDimensions(desc,dims,rank));
        for (size_t j = 0; j < rank; ++j)
            if (dims[j] <= 0) throw std::runtime_error("Context dimensions must be static");
        r.check(api->GetTensorElementType(desc,&kind));
        if (kind == ONNX_TENSOR_ELEMENT_DATA_TYPE_STRING)
            throw std::runtime_error("Context does not accept strings");

        std::ifstream file(std::filesystem::path(files[input ? i : i+1]),std::ios::binary|std::ios::ate);
        if (!file) throw std::runtime_error("Cannot open file for " + names[i]);
        const std::streamoff length = file.tellg();
        size_t &total = input ? inputBytes : outputBytes;
        const size_t cap = input ? (2u << 20) : (9u << 20);
        if (length <= 0 || size_t(length) > cap-total)
            throw std::runtime_error("Context window exceeded at " + names[i]);
        total += size_t(length);
        auto &buf = buffers[i];
        buf.resize(size_t(length));
        auto &data = input ? buf : reference[index];
        if (!input) data.resize(buf.size());
        file.seekg(0);
        if (!file.read(reinterpret_cast<char *>(data.data()),length) || file.peek() != EOF)
            throw std::runtime_error("Error reading " + names[i]);
        OrtValue *value = nullptr;
        r.check(api->CreateTensorWithDataAsOrtValue(r.memory,buf.data(),buf.size(),dims,rank,kind,&value));
        tensors.emplace_back(value,api->ReleaseValue);
        size_t expected = 0;
        r.check(api->GetTensorSizeInBytes(value,&expected));
        if (buf.size() != expected) throw std::runtime_error("Size mismatch at " + names[i]);
        if (input) inputs[index] = value;
        else outputs[index] = value;
        std::printf("%s bytes=%zu\n",ports[i],expected);
    }
    unsigned long long jobs = 0;
    auto before = info();
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (size_t j = 0; j < ny; ++j)
            std::memset(buffers[nx+j].data(),int(0x35u+pass*0x43u),buffers[nx+j].size());
        r.check(api->Run(r.session,nullptr,ports.data(),inputs.data(),nx,ports.data()+nx,ny,outputs.data()));
        auto after = info();
        if (after.AdapterLuidLow != before.AdapterLuidLow || after.AdapterLuidHigh != before.AdapterLuidHigh ||
            after.FaultCount != before.FaultCount || after.JobsCompleted < before.JobsCompleted+2 ||
            after.JobsSubmitted-before.JobsSubmitted != after.JobsCompleted-before.JobsCompleted)
            throw std::runtime_error("Context hardware counters disagree");
        jobs += after.JobsCompleted-before.JobsCompleted;
        before = after;
        for (size_t j = 0; j < ny; ++j)
            if (buffers[nx+j] != reference[j])
                throw std::runtime_error("Reference mismatch at " + names[nx+j]);
    }
    std::printf("PASS Windows ML EPContext, %zu inputs, %zu outputs, 3 x %zu bytes matched, "
                "%llu completions, CPU fallback disabled, 0 new faults\n",nx,ny,outputBytes,jobs);
    return 0;
}
