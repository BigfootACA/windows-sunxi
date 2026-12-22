/* SPDX-License-Identifier: GPL-2.0-or-later */
// The MNIST-12 graph is passed to Windows ML unmodified. Each record
// contains one label followed by an unsigned 28x28 grayscale image.
template<class Info>
int RunMnist(Runtime &r, const wchar_t *model, const wchar_t *samples, Info info)
{
    const auto *api = r.api;
    std::ifstream file(std::filesystem::path(samples),std::ios::binary);
    if (!file) throw std::runtime_error("Missing MNIST sample file");
    constexpr size_t pixels = 28*28;
    std::vector<uint8_t> digits(10*pixels);
    bool present[10] = {};
    unsigned records = 0;
    for (;;) {
        int label = file.get();
        if (label == EOF && file.eof()) break;
        uint8_t row[pixels];
        if (label < 0 || label > 9 || !file.read(reinterpret_cast<char *>(row),pixels))
            throw std::runtime_error("Bad MNIST record");
        if (!present[label]) {
            std::memcpy(digits.data()+label*pixels,row,pixels);
            present[label] = true;
            ++records;
        }
    }
    if (records != 10) throw std::runtime_error("One example per digit is required");
    float data[pixels] = {};
    const int64_t shape[] = {1,1,28,28};
    const char *x = "Input3", *y = "Plus214_Output_0";
    r.check(api->CreateCpuMemoryInfo(OrtArenaAllocator,OrtMemTypeDefault,&r.memory));
    r.check(api->CreateTensorWithDataAsOrtValue(r.memory,data,sizeof(data),shape,4,
                                               ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&r.input));
    const OrtValue *inputs[] = {r.input};
    auto infer = [&](Runtime &state, float (&scores)[10]) {
        state.check(api->Run(state.session,nullptr,&x,inputs,1,&y,1,&state.output));
        void *buffer = nullptr;
        size_t bytes = 0;
        state.check(api->GetTensorSizeInBytes(state.output,&bytes));
        state.check(api->GetTensorMutableData(state.output,&buffer));
        if (bytes != sizeof(scores) || !buffer) throw std::runtime_error("Bad MNIST scores");
        std::memcpy(scores,buffer,sizeof(scores));
        api->ReleaseValue(state.output);
        state.output = nullptr;
        return unsigned(std::max_element(scores,scores+10)-scores);
    };
    Runtime cpu(api);
    cpu.check(api->CreateSessionOptions(&cpu.options));
    cpu.check(api->SetSessionGraphOptimizationLevel(cpu.options,ORT_ENABLE_BASIC));
    cpu.check(api->SetIntraOpNumThreads(cpu.options,1));
    cpu.check(api->CreateSession(r.environment,model,cpu.options,&cpu.session));
    auto previous = info();
    double maxError = 0;
    unsigned long long total = 0;
    for (unsigned digit = 0; digit < 10; ++digit) {
        for (size_t i = 0; i < pixels; ++i) data[i] = digits[digit*pixels+i]/255.f;
        float expected[10], actual[10];
        const auto reference = infer(cpu,expected);
        const auto before = info();
        const auto start = std::chrono::steady_clock::now();
        const auto predicted = infer(r,actual);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        const auto after = info();
        const auto n = after.JobsCompleted-before.JobsCompleted;
        if (before.JobsSubmitted != previous.JobsSubmitted ||
            after.AdapterLuidLow != previous.AdapterLuidLow || after.AdapterLuidHigh != previous.AdapterLuidHigh ||
            after.FaultCount != previous.FaultCount || n < 2 || n != after.JobsSubmitted-before.JobsSubmitted)
            throw std::runtime_error("MNIST device counters failed");
        std::printf("label=%u CPU=%u VIP=%u seconds=%.4f completed=%llu\n",digit,reference,predicted,
                    seconds,static_cast<unsigned long long>(n));
        std::fflush(stdout);
        if (predicted != reference || predicted != digit)
            throw std::runtime_error("MNIST top-1 mismatch");
        for (unsigned i = 0; i < 10; ++i) {
            const double diff = std::abs(double(actual[i])-expected[i]);
            if (!std::isfinite(diff) || diff > 1.e-4 + 1.e-4*std::abs(expected[i]))
                throw std::runtime_error("MNIST score mismatch");
            maxError = std::max(maxError,diff);
        }
        total += n;
        previous = after;
    }
    std::printf("PASS MNIST-12 10/10 labels, 100/100 scores within tolerance, max abs error=%.8g, "
                "completions=%llu, CPU fallback disabled, 0 new faults\n",maxError,total);
    return 0;
}
