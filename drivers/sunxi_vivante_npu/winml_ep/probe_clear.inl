/* SPDX-License-Identifier: GPL-2.0-or-later */
// All writes and readbacks use public D3D12 commands. A different queue
// uploads a sentinel after the consumer is already waiting on its fence.
static int CheckQueueClears(ID3D12Device *device, bool requireTyped)
{
    constexpr UINT size = 65536;
    D3D12_COMMAND_QUEUE_DESC q = {};
    q.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    TRY_HR(device->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)));
    TRY_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    ComPtr<ID3D12Resource> upload, data, readback;
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ,&upload,size));
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST,&data,size));
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,&readback,size));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> cpu, visible;
    TRY_HR(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&cpu)));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    TRY_HR(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&visible)));
    const auto descriptor = cpu->GetCPUDescriptorHandleForHeapStart();
    const D3D12_RANGE empty = {0,0}, all = {0,size};
    struct Test {
        DXGI_FORMAT format;
        bool floats;
        UINT stride, first, count, period;
        UINT pattern[4];
    };
    // Full-view and partially clipped clears, with page splits. Expected
    // bytes are literal references independent of the UMD packer.
    static const Test cases[] = {
        {DXGI_FORMAT_R32_UINT,false,4,1021,12289,4,{0x1234beef}},
        {DXGI_FORMAT_R32_FLOAT,true,4,513,9501,4,{0x3f000000}},
        {DXGI_FORMAT_R32_TYPELESS,false,4,19,15417,4,{0x1234beef}},
        {DXGI_FORMAT_UNKNOWN,false,12,7,5021,4,{0x1234beef}},
        {DXGI_FORMAT_R32_TYPELESS,true,4,19,15417,4,{0x3f000000}},
        {DXGI_FORMAT_UNKNOWN,true,12,7,5021,4,{0x3f000000}},
        {DXGI_FORMAT_R32G32B32A32_FLOAT,true,16,253,3401,16,
            {0x3f000000,0xbf800000,0x40000000,0x3e800000}},
        {DXGI_FORMAT_R16_FLOAT,true,2,2011,24003,2,{0x3800}},
        {DXGI_FORMAT_R8_UINT,false,1,4077,55003,1,{0xef}},
        {DXGI_FORMAT_R8G8B8A8_UNORM,true,4,17,14001,4,{0x40ff0080}}
    };
    const FLOAT floats[] = {0.5f,-1.f,2.f,0.25f};
    const UINT integers[] = {0x1234beef,0x345689ab,0x145782bbu,0x00ff00ff};
    UINT pass = 0, typed = 0, unavailable = 0;
    for (const auto &c : cases) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
        desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        desc.Format = c.format;
        desc.Buffer.FirstElement = c.first;
        desc.Buffer.NumElements = c.count;
        if (c.format == DXGI_FORMAT_R32_TYPELESS) desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        if (c.format == DXGI_FORMAT_UNKNOWN) desc.Buffer.StructureByteStride = c.stride;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fmt = {};
        fmt.Format = c.format;
        const HRESULT formats = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&fmt,sizeof(fmt));
        std::printf("UAV format=%u feature=0x%08lx support1=0x%x support2=0x%x\n",
                    unsigned(c.format),formats,unsigned(fmt.Support1),unsigned(fmt.Support2));
        // On feature level 1_0_GENERIC a raw view is explicitly
        // typeless. A failed typed format query does not exclude it.
        if (c.format != DXGI_FORMAT_UNKNOWN && c.format != DXGI_FORMAT_R32_TYPELESS) {
            if (FAILED(formats) ||
                !(fmt.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) ||
                !(fmt.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
                ++unavailable;
                continue;
            }
            ++typed;
        }
        device->CreateUnorderedAccessView(data.Get(),nullptr,&desc,descriptor);
        const HRESULT createView = device->GetDeviceRemovedReason();
        TRY_HR(createView);
        device->CopyDescriptorsSimple(1,visible->GetCPUDescriptorHandleForHeapStart(),descriptor,hd.Type);
        const HRESULT copyView = device->GetDeviceRemovedReason();
        TRY_HR(copyView);
        for (UINT partial = 0; partial < 2; ++partial) {
            ++pass;
            ComPtr<ID3D12CommandAllocator> alloc, initAlloc;
            ComPtr<ID3D12GraphicsCommandList> list, init;
            TRY_HR(device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&alloc)));
            TRY_HR(device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&initAlloc)));
            TRY_HR(device->CreateCommandList(0,q.Type,alloc.Get(),nullptr,IID_PPV_ARGS(&list)));
            TRY_HR(device->CreateCommandList(0,q.Type,initAlloc.Get(),nullptr,IID_PPV_ARGS(&init)));
            void *ptr = nullptr;
            TRY_HR(upload->Map(0,&empty,&ptr));
            const BYTE guard = BYTE(37*pass+5);
            std::memset(ptr,guard,size);
            upload->Unmap(0,&all);
            init->CopyBufferRegion(data.Get(),0,upload.Get(),0,size);
            TRY_HR(init->Close());
            Transition(list.Get(),data.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ID3D12DescriptorHeap *heaps[] = {visible.Get()};
            list->SetDescriptorHeaps(1,heaps);
            const D3D12_RECT regions[] = {{3,0,131,1},{151,0,LONG(c.count)-3,1}};
            const auto gpu = visible->GetGPUDescriptorHandleForHeapStart();
            const auto *rects = partial ? regions : nullptr;
            if (c.floats)
                list->ClearUnorderedAccessViewFloat(gpu,descriptor,data.Get(),floats,partial*2,rects);
            else
                list->ClearUnorderedAccessViewUint(gpu,descriptor,data.Get(),integers,partial*2,rects);
            const HRESULT clear = device->GetDeviceRemovedReason();
            TRY_HR(clear);
            Transition(list.Get(),data.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(readback.Get(),0,data.Get(),0,size);
            TRY_HR(list->Close());
            int rc = SubmitLists(device,queue.Get(),fence.Get(),pass,list.Get(),init.Get());
            if (rc) return rc;
            TRY_HR(readback->Map(0,&all,&ptr));
            UINT bad = 0, firstError = size;
            for (UINT i = 0; i < size; ++i) {
                const UINT index = i/c.stride-c.first;
                const bool changed = index < c.count && (!partial || (index >= 3 && index < 131) ||
                    (index >= 151 && index < c.count-3));
                const BYTE expected = changed ? reinterpret_cast<const BYTE *>(c.pattern)[i % c.period] : guard;
                if (static_cast<const BYTE *>(ptr)[i] != expected) {
                    if (!bad) firstError = i;
                    ++bad;
                }
            }
            readback->Unmap(0,&empty);
            std::printf("UAV format=%u partial=%u bytes=%u mismatches=%u first=%u\n",
                        unsigned(c.format),partial,size,bad,firstError);
            if (bad) return 10;
        }
    }
    std::printf("Typed buffer views tested=%u unavailable=%u\n",typed,unavailable);
    if (pass != (4u+typed)*2u || (requireTyped && unavailable)) return 8;
    std::printf("PASS D3D12 buffer UAV clears, %u submissions with cross-queue waits, %u bytes checked\n",
                pass,pass*size);
    return 0;
}
