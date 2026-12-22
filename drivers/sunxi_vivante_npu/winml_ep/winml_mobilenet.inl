/* SPDX-License-Identifier: GPL-2.0-or-later */
// Public Windows ML runtime. The baseline session has CPU only. The NPU
// session was created with device selection and CPU fallback disabled.
static void MobileNetOptions(Runtime &r, OrtSessionOptions *opts)
{
    r.check(r.api->SetSessionGraphOptimizationLevel(opts,ORT_ENABLE_BASIC));
    r.check(r.api->SetIntraOpNumThreads(opts,1));
    r.check(r.api->AddFreeDimensionOverrideByName(opts,"batch_size",1));
}

static std::vector<float> SampleInput(const wchar_t *path)
{
    std::ifstream input(std::filesystem::path(path),std::ios::binary);
    unsigned char header[10] = {};
    if (!input.read(reinterpret_cast<char *>(header),sizeof(header)) ||
        std::memcmp(header,"\x93NUMPY\x01\x00",8)) throw std::runtime_error("Expected an NPY v1 sample");
    const unsigned size = header[8] + 256u * header[9];
    std::string fields(size,' ');
    if (!input.read(fields.data(),size) ||
        fields.find("'descr': '<f4'") == std::string::npos ||
        fields.find("'fortran_order': False") == std::string::npos ||
        fields.find("'shape': (1, 3, 224, 224)") == std::string::npos)
        throw std::runtime_error("Expected a contiguous float32 1x3x224x224 tensor");
    std::vector<float> values(3u*224u*224u);
    if (!input.read(reinterpret_cast<char *>(values.data()),values.size()*sizeof(float)) ||
        input.peek()!=std::char_traits<char>::eof())
        throw std::runtime_error("Unexpected NPY sample length");
    return values;
}

template<class Info>
int RunMobileNet(Runtime &r, const wchar_t *model, const wchar_t *sample, Info info)
{
    const auto *api = r.api;
    auto data = SampleInput(sample);
    const int64_t dims[] = {1,3,224,224};
    r.check(api->CreateCpuMemoryInfo(OrtArenaAllocator,OrtMemTypeDefault,&r.memory));
    r.check(api->CreateTensorWithDataAsOrtValue(r.memory,data.data(),data.size()*sizeof(float),dims,4,
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&r.input));
    OrtAllocator *allocator = nullptr;
    r.check(api->GetAllocatorWithDefaultOptions(&allocator));
    char *outputName = nullptr;
    r.check(api->SessionGetOutputName(r.session,0,allocator,&outputName));
    const std::string output(outputName);
    allocator->Free(allocator,outputName);
    const char *x = "input", *y = output.c_str();
    const OrtValue *values[] = {r.input};
    auto run = [&](Runtime &state) {
        const auto start = std::chrono::steady_clock::now();
        state.check(api->Run(state.session,nullptr,&x,values,1,&y,1,&state.output));
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        size_t bytes = 0;
        void *raw = nullptr;
        state.check(api->GetTensorSizeInBytes(state.output,&bytes));
        state.check(api->GetTensorMutableData(state.output,&raw));
        if (!raw || bytes != 1000*sizeof(float)) throw std::runtime_error("Expected 1000 scores");
        std::vector<float> scores(1000);
        std::memcpy(scores.data(),raw,bytes);
        api->ReleaseValue(state.output);
        state.output = nullptr;
        const auto best = std::max_element(scores.begin(),scores.end());
        std::printf("MobileNetV2 %s %.4f s top=%zu value=%.7f\n",
                    &state==&r ? "VIP" : "CPU",elapsed,size_t(best-scores.begin()),double(*best));
        return scores;
    };
    Runtime baseline(api);
    baseline.check(api->CreateSessionOptions(&baseline.options));
    MobileNetOptions(baseline,baseline.options);
    baseline.check(api->CreateSession(r.environment,model,baseline.options,&baseline.session));
    const auto initial = info();
    const auto ref = run(baseline);
    const auto start = info();
    if (initial.JobsSubmitted != start.JobsSubmitted || initial.FaultCount != start.FaultCount)
        throw std::runtime_error("Baseline overlapped hardware work");
    for (unsigned i = 0; i < 3; ++i) {
        const auto scores = run(r);
        if (scores != ref) throw std::runtime_error("Classification score mismatch");
    }
    const auto end = info();
    const auto completed = end.JobsCompleted-start.JobsCompleted;
    if (end.AdapterLuidLow != start.AdapterLuidLow || end.AdapterLuidHigh != start.AdapterLuidHigh ||
        end.FaultCount != start.FaultCount || completed < 300 || completed != end.JobsSubmitted-start.JobsSubmitted)
        throw std::runtime_error("Classification device counters failed");
    std::printf("PASS Windows ML 3 x 1000 scores matched, CPU fallback disabled, %llu VIP completions, 0 new faults\n",
                static_cast<unsigned long long>(completed));
    return 0;
}
