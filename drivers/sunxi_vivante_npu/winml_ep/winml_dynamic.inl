/* SPDX-License-Identifier: GPL-2.0-or-later */
// One Windows ML session, three named inputs. Logical layout is NCHW.
// Expected values are computed independently from the input samples.
template<class Info>
int RunDynamic(Runtime &r, Info info)
{
    const auto *api = r.api;
    const char *names[] = {"x","bias","shape"};
    const char *out = "y";
    struct Example { unsigned n, h, w, cols; };
    constexpr Example cases[] = {{1,4,6,3},{2,9,11,2},{3,18,23,9},{1,5,3,1}};
    struct Inputs {
        const OrtApi *api;
        OrtValue *v[3] = {};
        ~Inputs() { for (auto *x : v) if (x) api->ReleaseValue(x); }
    };
    r.check(api->CreateCpuMemoryInfo(OrtArenaAllocator,OrtMemTypeDefault,&r.memory));
    unsigned checked = 0;
    unsigned long long completions = 0;
    const auto initial = info();
    for (auto s : cases) {
        const unsigned count = 3*s.n;
        std::vector<float> data(count*s.h*s.w);
        for (unsigned i = 0; i < data.size(); ++i)
            data[i] = (int((i*13u + s.h + i/7u)%67u)-33)*0.125f;
        float bias[] = {-1.5f,0.5f,2.0f};
        int64_t shape[] = {-1,s.cols};
        const int64_t dims[] = {s.n,3,s.h,s.w}, broadcast[] = {1,3,1,1}, target[] = {2};
        Inputs inputs{api};
        r.check(api->CreateTensorWithDataAsOrtValue(r.memory,data.data(),data.size()*sizeof(float),
                dims,4,ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&inputs.v[0]));
        r.check(api->CreateTensorWithDataAsOrtValue(r.memory,bias,sizeof(bias),broadcast,4,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&inputs.v[1]));
        r.check(api->CreateTensorWithDataAsOrtValue(r.memory,shape,sizeof(shape),target,1,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64,&inputs.v[2]));
        const OrtValue *args[] = {inputs.v[0],inputs.v[1],inputs.v[2]};
        const auto before = info();
        r.check(api->Run(r.session,nullptr,names,args,3,&out,1,&r.output));
        const auto after = info();
        const auto n = after.JobsCompleted-before.JobsCompleted;
        if (n<8 || after.JobsSubmitted-before.JobsSubmitted!=n || after.FaultCount!=initial.FaultCount ||
            initial.AdapterLuidHigh!=after.AdapterLuidHigh || initial.AdapterLuidLow!=after.AdapterLuidLow)
            throw std::runtime_error("Dynamic model hardware counters failed");
        completions += n;
        int64_t actual[2] = {};
        size_t rank = 0, bytes = 0;
        OrtTensorTypeAndShapeInfo *desc = nullptr;
        r.check(api->GetTensorTypeAndShape(r.output,&desc));
        OrtStatus *status = api->GetDimensionsCount(desc,&rank);
        if (!status && rank==2) status = api->GetDimensions(desc,actual,2);
        api->ReleaseTensorTypeAndShapeInfo(desc);
        r.check(status);
        r.check(api->GetTensorSizeInBytes(r.output,&bytes));
        void *raw = nullptr;
        r.check(api->GetTensorMutableData(r.output,&raw));
        if (rank!=2 || actual[0]!=count/s.cols || actual[1]!=s.cols ||
            bytes!=count*sizeof(float) || !raw) throw std::runtime_error("Wrong dynamic result shape");
        for (unsigned c = 0; c < count; ++c) {
            float maximum = 0.f;
            for (unsigned y = 0; y+1 < s.h; y += 2) {
                for (unsigned x = 0; x+1 < s.w; x += 2) {
                    float total = 0.f;
                    for (unsigned k = 0; k < 4; ++k) {
                        const size_t i = (c*s.h+y+k/2)*s.w+x+k%2;
                        total += std::max(0.f,data[i]+bias[c%3]);
                    }
                    maximum = std::max(maximum,total*0.25f);
                }
            }
            if (static_cast<const float *>(raw)[c]!=maximum)
                throw std::runtime_error("Dynamic result mismatch");
        }
        checked += count;
        std::printf("PASS %ux3x%ux%u to %ux%u, %llu completions\n",s.n,s.h,s.w,
                    count/s.cols,s.cols,static_cast<unsigned long long>(n));
        api->ReleaseValue(r.output);
        r.output = nullptr;
    }
    std::printf("PASS Windows ML dynamic session, 4 shapes, %u values, %llu completions, CPU fallback disabled, 0 new faults\n",
                checked,completions);
    return 0;
}
