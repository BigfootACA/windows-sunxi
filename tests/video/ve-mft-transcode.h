// SPDX-License-Identifier: MIT
#pragma once
#include "../../umd/sunxi_video_mft/sunxi_ve_encoder.h"
#include "../../umd/sunxi_video_mft/sunxi_video_mft.h"
#include "ve-frame-clock.h"
#ifndef __ICodecAPI_INTERFACE_DEFINED__
#include <icodecapi.h>
#endif
#include <codecapi.h>
#include <algorithm>
#include <cstdio>
#include <vector>

// Keep at most one input pending. The encoder owns a reference to the DXGI
// sample until the job finishes. Only compressed output is read by the CPU.
class VeTranscode {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<IMFTransform> mft;
    Ptr<IMFMediaEventGenerator> events;
    Ptr<IMFShutdown> shutdown;
    HANDLE file = INVALID_HANDLE_VALUE;
    Ptr<IMFMediaBuffer> deferred;
    // Only the caller touches COM. The worker borrows one locked, read-only
    // stream until WaitForThreadpoolWorkCallbacks returns on the caller.
    Ptr<IMFMediaBuffer> writing;
    // Queue descriptors only. The compressed data stays in the locked
    // read-only bank. Only the calling thread acquires/releases COM objects.
    struct Packet {
        Ptr<IMFMediaBuffer> buffer;
        BYTE *data;
        DWORD bytes;
        LONGLONG queued, start, end;
        HRESULT result;
    };
    static constexpr unsigned depth = 96;
    Packet packets[depth]{};
    SRWLOCK queueLock = SRWLOCK_INIT;
    CONDITION_VARIABLE progress = CONDITION_VARIABLE_INIT;
    UINT64 sent = 0, done = 0, retired = 0;
    unsigned peak = 0, stalls = 0, held = 0;
    bool released = false;
    HRESULT queueStatus = S_OK;
    LONGLONG firstSubmit = 0, lastCollect = 0, writeEnd = 0;
    FramePacer inputPacer;
    unsigned acceptedCount = 0, lateInputs = 0, pastTwo = 0, pastThree = 0;
    LONGLONG maxInputLag = 0, maxWriteLag = 0;
    std::vector<LONGLONG> acceptedTimes, writeEnds;
    void RecordWrite(LONGLONG end)
    {
        if (!clock.paced) return;
        const LONGLONG finish = inputPacer.At(end);
        const LONGLONG lag = finish-clock.Time(completed);
        if (lag > maxWriteLag) maxWriteLag = lag;
        if (finish > clock.Time(UINT64(completed)+2)) ++pastTwo;
        if (finish > clock.Time(UINT64(completed)+3)) ++pastThree;
        if (writeDetails) writeEnds.push_back(finish);
    }
    PTP_WORK writer = nullptr;
    BYTE *writeData = nullptr;
    DWORD writeBytes = 0;
    HRESULT writeResult = E_PENDING;
    LONGLONG writeTicks = 0, queuedAt = 0, queueTicks = 0;
    LONGLONG outputBytes = 0, allocationBytes = 0;
    double allocationMs = 0, flushMs = 0, initMs = 0, trimMs = 0;
    LONGLONG initialLength = 0;
    bool trimPending = false;
    struct WriteTiming {
        LONGLONG offset;
        DWORD bytes;
        double queueMs, writeMs, waitMs;
    };
    std::vector<WriteTiming> writeTimings;
    double writerWaitMs = 0;
    SunxiVideoDecodeTiming dxva{};
    std::vector<double> writes, begins, fills, submits, ends, waits, workerSubmits, writerWaits;
    UINT width = 0, height = 0;
    bool pending = false;
    LONGLONG pendingTime = 0, pendingDuration = 0;
    UINT64 submitted = 0;
    unsigned completed = 0;
    double waitMs = 0, writeMs = 0, selectMs = 0, submitMs = 0;
    double msPerTick = 0;

    static LONGLONG Ticks()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }

    static HRESULT WriteBytes(HANDLE handle, BYTE *data, DWORD bytes)
    {
        DWORD written = 0;
        if (!WriteFile(handle, data, bytes, &written, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        return written == bytes ? S_OK : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    }

    // One callback drains sequential offsets until it sees an empty queue.
    // The next producer then starts another callback under the same lock.
    static VOID CALLBACK WriteQueued(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK)
    {
        auto &s = *static_cast<VeTranscode *>(context);
        AcquireSRWLockExclusive(&s.queueLock);
        while (s.done < s.sent) {
            Packet &packet = s.packets[s.done % depth];
            ReleaseSRWLockExclusive(&s.queueLock);
            packet.start = Ticks();
            if (SUCCEEDED(s.queueStatus))
                s.queueStatus = WriteBytes(s.file,packet.data,packet.bytes);
            packet.result = s.queueStatus;
            packet.end = Ticks();
            AcquireSRWLockExclusive(&s.queueLock);
            ++s.done;
            WakeConditionVariable(&s.progress);
        }
        ReleaseSRWLockExclusive(&s.queueLock);
    }

    // Test-only: withhold the first callback until either queue runs
    // out of room or the stream ends. No timer or artificial disk delay.
    void ReleaseHeld()
    {
        if (!holdQueue || released) return;
        released = true;
        held = unsigned(sent);
        if (held) SubmitThreadpoolWork(writer);
    }

    HRESULT Retire(bool wait)
    {
        if (wait) ReleaseHeld();
        const LONGLONG start = Ticks();
        AcquireSRWLockExclusive(&queueLock);
        while (wait && retired == done && done < sent) {
            if (!SleepConditionVariableSRW(&progress,&queueLock,INFINITE,0)) {
                const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
                ReleaseSRWLockExclusive(&queueLock);
                return hr;
            }
        }
        const UINT64 ready = done;
        ReleaseSRWLockExclusive(&queueLock);
        double elapsed = wait ? (Ticks()-start)*msPerTick : 0;
        HRESULT result = S_OK;
        while (retired < ready) {
            Packet &p = packets[retired++ % depth];
            const HRESULT unlock = p.buffer->Unlock();
            p.buffer.Reset();
            if (SUCCEEDED(result)) result = FAILED(p.result) ? p.result : unlock;
            if (FAILED(result)) continue;
            const double duration = (p.end-p.start)*msPerTick;
            if (stats) { writes.push_back(duration); writerWaits.push_back(elapsed); }
            if (writeDetails) writeTimings.push_back({outputBytes,p.bytes,(p.start-p.queued)*msPerTick,duration,elapsed});
            RecordWrite(p.end);
            outputBytes += p.bytes;
            writeMs += duration;
            writerWaitMs += elapsed;
            elapsed = 0;
            ++completed;
        }
        return result;
    }

    HRESULT FinishQueue()
    {
        ReleaseHeld();
        WaitForThreadpoolWorkCallbacks(writer,FALSE);
        const HRESULT hr = Retire(false);
        if (FAILED(hr)) return hr;
        return retired == sent ? queueStatus : E_UNEXPECTED;
    }

    static VOID CALLBACK WriteOne(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK)
    {
        auto &s = *static_cast<VeTranscode *>(context);
        const LONGLONG start = Ticks();
        s.queueTicks = s.writer ? start - s.queuedAt : 0;
        s.writeResult = WriteBytes(s.file,s.writeData,s.writeBytes);
        s.writeEnd = Ticks();
        s.writeTicks = s.writeEnd - start;
    }

    static void Distribution(const char *name, std::vector<double> &times)
    {
        if (times.empty()) return;
        std::sort(times.begin(), times.end());
        size_t n = times.size();
        std::printf("%s ms n=%zu p50=%.3f p95=%.3f max=%.3f\n", name, n, times[(n-1)/2],
                    times[n - 1 - n/20], times.back());
    }

#define VE_CHECK(call) do { HRESULT result_ = (call); if (FAILED(result_)) { \
    std::printf("VE2 %s failed 0x%08lx\n", #call, (unsigned long)result_); return result_; } } while (0)

    HRESULT JpegQuality(UINT value)
    {
        Ptr<ICodecAPI> api;
        VE_CHECK(mft->QueryInterface(IID_ICodecAPI, reinterpret_cast<void **>(api.GetAddressOf())));
        VARIANT v = {};
        V_VT(&v) = VT_UI4;
        V_UI4(&v) = value;
        VE_CHECK(api->SetValue(&CODECAPI_AVEncCommonQuality, &v));
        VARIANT actual = {};
        VE_CHECK(api->GetValue(&CODECAPI_AVEncCommonQuality, &actual));
        return V_VT(&actual) == VT_UI4 && V_UI4(&actual) == value ? S_OK : E_UNEXPECTED;
    }

    HRESULT Wait(MediaEventType wanted)
    {
        // The probe watchdog bounds the synchronous wait.
        Ptr<IMFMediaEvent> event;
        VE_CHECK(events->GetEvent(0, &event));
        MediaEventType type;
        HRESULT status;
        VE_CHECK(event->GetStatus(&status));
        VE_CHECK(status);
        VE_CHECK(event->GetType(&type));
        return type == wanted ? S_OK : E_UNEXPECTED;
    }

public:
    const char *path = nullptr;
    bool hevc = false, bindHint = false;
    UINT jpegQuality = 0, qualityAt = 0, nextQuality = 0;
    bool signalRate = false;
    FrameClock clock{25, 1, false};
    bool pipeline = false, queueOutput = false, holdQueue = false;
    bool asyncWrite = false, stats = false;
    bool reserveOutput = false, initializeOutput = false, flushOutput = false, writeDetails = false;
    double decodeMs = 0;

    VeTranscode() = default;
    VeTranscode(const VeTranscode &) = delete;
    VeTranscode &operator=(const VeTranscode &) = delete;

    HRESULT PaceInput(size_t index)
    {
        if (!clock.paced) return S_OK;
        if (index != inputPacer.count || index >= UINT_MAX) return E_UNEXPECTED;
        if (!index) VE_CHECK(inputPacer.Start(clock));
        return inputPacer.Wait(clock,true);
    }

    void AcceptedInput()
    {
        if (!clock.paced) return;
        const LONGLONG time = inputPacer.Elapsed();
        const LONGLONG lag = time-clock.Time(acceptedCount);
        if (lag > maxInputLag) maxInputLag = lag;
        if (time >= clock.Time(UINT64(acceptedCount)+1)) ++lateInputs;
        if (writeDetails) acceptedTimes.push_back(time);
        ++acceptedCount;
    }

    // A topology forwards the encoder's standard allocator hint to
    // the decoder before streaming. No private direct-mode type flags.
    HRESULT ConnectAllocator(IMFTransform *decoder)
    {
        if (!bindHint || !decoder || !mft || queueOutput) return E_INVALIDARG;
        Ptr<IMFAttributes> inputAttrs, outputAttrs;
        UINT32 flags = 0;
        VE_CHECK(mft->GetInputStreamAttributes(0, &inputAttrs));
        VE_CHECK(inputAttrs->GetUINT32(MF_SA_D3D11_BINDFLAGS, &flags));
        if (!(flags & D3D11_BIND_VIDEO_ENCODER)) return E_UNEXPECTED;
        VE_CHECK(decoder->GetOutputStreamAttributes(0, &outputAttrs));
        VE_CHECK(outputAttrs->SetUINT32(MF_SA_D3D11_BINDFLAGS, flags));
        std::printf("VE2 MF_SA_D3D11_BINDFLAGS=0x%x\n", flags);
        return S_OK;
    }

    HRESULT Open(IMFDXGIDeviceManager *manager, UINT w, UINT h, IMFTransform *decoder = nullptr)
    {
        // The ISP reads groups of eight visible rows. The texture UV
        // offset still uses the height in full 16-row decoder blocks.
        if (!manager || !w || !h || (w & 15u) || (h & 7u)) return MF_E_INVALIDMEDIATYPE;
        if (jpegQuality && (queueOutput || hevc || jpegQuality > 100)) return E_INVALIDARG;
        if ((qualityAt || nextQuality) && (!jpegQuality || !qualityAt || !nextQuality || nextQuality > 100))
            return E_INVALIDARG;
        width = w;
        height = h;
        LARGE_INTEGER freq;
        if (!QueryPerformanceFrequency(&freq)) return E_FAIL;
        msPerTick = 1000.0 / freq.QuadPart;
        HMODULE dll = LoadLibraryExW(SunxiVeEncoderDll, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return HRESULT_FROM_WIN32(GetLastError());
        using Factory = HRESULT (WINAPI *)(REFCLSID, REFIID, void **);
        auto get = (Factory)(void *)GetProcAddress(dll, "DllGetClassObject");
        if (!get) return E_NOINTERFACE;
        Ptr<IClassFactory> factory;
        VE_CHECK(get(CLSID_SunxiVeH264Encoder, IID_PPV_ARGS(&factory)));
        VE_CHECK(factory->CreateInstance(nullptr, IID_PPV_ARGS(&mft)));
        VE_CHECK(mft.As(&shutdown));
        VE_CHECK(mft.As(&events));
        Ptr<IMFAttributes> attrs;
        VE_CHECK(mft->GetAttributes(&attrs));
        VE_CHECK(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
        VE_CHECK(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager));
        Ptr<IMFMediaType> in, out;
        if (bindHint && decoder) {
            Ptr<IMFMediaType> negotiated;
            VE_CHECK(decoder->GetOutputCurrentType(0, &negotiated));
            VE_CHECK(MFCreateMediaType(&in));
            VE_CHECK(negotiated->CopyAllItems(in.Get()));
            UINT32 iw=0, ih=0;
            VE_CHECK(MFGetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, &iw, &ih));
            if (iw!=w || ih!=h || MFGetAttributeUINT32(in.Get(), SUNXI_VIDEO_DIRECT_OUTPUT, 0))
                return MF_E_INVALIDMEDIATYPE;
        } else {
            VE_CHECK(mft->GetInputAvailableType(0, 0, &in));
            VE_CHECK(MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, w, h));
            VE_CHECK(MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, clock.num, clock.den));
            if (!bindHint) VE_CHECK(in->SetUINT32(SUNXI_VE_DIRECT_TEXTURE, TRUE));
        }
        if (queueOutput) VE_CHECK(in->SetUINT32(SUNXI_VE_OUTPUT_QUEUE, TRUE));
        VE_CHECK(in->SetUINT32(SUNXI_VE_TIMING, TRUE));
        VE_CHECK(mft->SetInputType(0, in.Get(), 0));
        VE_CHECK(mft->GetOutputAvailableType(0, jpegQuality ? 2 : hevc ? 1 : 0, &out));
        if (!jpegQuality) {
            VE_CHECK(out->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? 1 : 77));
            VE_CHECK(out->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, 1));
            if (signalRate) VE_CHECK(out->SetUINT32(SUNXI_VE_VUI_TIMING, TRUE));
        }
        VE_CHECK(mft->SetOutputType(0, out.Get(), 0));
        if (bindHint && decoder) VE_CHECK(ConnectAllocator(decoder));
        if (jpegQuality) VE_CHECK(JpegQuality(jpegQuality));
        VE_CHECK(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        VE_CHECK(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
        VE_CHECK(Wait(METransformNeedInput));
        if (asyncWrite) {
            writer = CreateThreadpoolWork(queueOutput ? WriteQueued : WriteOne, this, nullptr);
            if (!writer) return HRESULT_FROM_WIN32(GetLastError());
        }
        file = CreateFileA(path, GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        return file != INVALID_HANDLE_VALUE ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }

    // Reserve allocation units only. Never set EOF to the estimate or
    // expose unwritten file data. Larger bitstreams may grow normally.
    HRESULT Reserve(LONGLONG estimate)
    {
        if (estimate <= 0 || outputBytes || pending || writing || deferred) return E_INVALIDARG;
        FILE_ALLOCATION_INFO allocation{};
        allocation.AllocationSize.QuadPart = estimate;
        const LONGLONG start = Ticks();
        if (!SetFileInformationByHandle(file, FileAllocationInfo, &allocation, sizeof(allocation)))
            return HRESULT_FROM_WIN32(GetLastError());
        FILE_STANDARD_INFO info{};
        if (!GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info)))
            return HRESULT_FROM_WIN32(GetLastError());
        allocationMs = (Ticks() - start) * msPerTick;
        allocationBytes = info.AllocationSize.QuadPart;
        if (info.EndOfFile.QuadPart || allocationBytes < estimate) return E_UNEXPECTED;
        return S_OK;
    }

    // Move file growth out of individual packet writes. A normal write at
    // EOF-1 zero-fills the gap on this newly created, exclusively held file.
    // Never use SetFileValidData, which could expose stale disk contents.
    HRESULT Initialize(LONGLONG estimate)
    {
        if (estimate <= 0 || initialLength || completed || outputBytes || pending || writing || deferred)
            return E_INVALIDARG;
        const LONGLONG start = Ticks();
        LARGE_INTEGER size{}, pos{};
        if (!GetFileSizeEx(file, &size)) return HRESULT_FROM_WIN32(GetLastError());
        if (size.QuadPart) return E_UNEXPECTED;
        pos.QuadPart = estimate - 1;
        if (!SetFilePointerEx(file, pos, nullptr, FILE_BEGIN)) return HRESULT_FROM_WIN32(GetLastError());
        trimPending = true;
        const BYTE zero = 0;
        DWORD written = 0;
        if (!WriteFile(file, &zero, 1, &written, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        if (written != 1) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        pos.QuadPart = 0;
        if (!SetFilePointerEx(file, pos, nullptr, FILE_BEGIN) || !GetFileSizeEx(file, &size))
            return HRESULT_FROM_WIN32(GetLastError());
        if (size.QuadPart != estimate) return E_UNEXPECTED;
        initialLength = estimate;
        initMs = (Ticks() - start) * msPerTick;
        return S_OK;
    }

    HRESULT TrimOutput()
    {
        if (!trimPending) return S_OK;
        if (writing) return E_UNEXPECTED;
        const LONGLONG start = Ticks();
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size)) return HRESULT_FROM_WIN32(GetLastError());
        if (size.QuadPart < outputBytes) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        if (size.QuadPart > outputBytes) {
            FILE_END_OF_FILE_INFO eof{};
            eof.EndOfFile.QuadPart = outputBytes;
            if (!SetFileInformationByHandle(file, FileEndOfFileInfo, &eof, sizeof(eof)))
                return HRESULT_FROM_WIN32(GetLastError());
        }
        trimPending = false;
        trimMs = (Ticks() - start) * msPerTick;
        return S_OK;
    }

    HRESULT VerifyOutput()
    {
        if (pending || writing || deferred || retired != sent || !completed) return E_UNEXPECTED;
        VE_CHECK(TrimOutput());
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size)) return HRESULT_FROM_WIN32(GetLastError());
        if (size.QuadPart != outputBytes) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        if (flushOutput) {
            const LONGLONG start = Ticks();
            if (!FlushFileBuffers(file)) return HRESULT_FROM_WIN32(GetLastError());
            flushMs = (Ticks() - start) * msPerTick;
        }
        return S_OK;
    }

    // Print after stopping the throughput timer so logging per packet
    // cannot contaminate the measurement.
    void ReportOutput() const
    {
        std::printf("VE2 output bytes=%lld allocated-before=%lld reserve-ms=%.3f flush=%d flush-ms=%.3f\n",
                    outputBytes, allocationBytes, allocationMs, flushOutput, flushMs);
        if (clock.paced) {
            std::printf("VE2 pacing fps=%u/%u inputs=%u missed=%u max-input-lag=%lld "
                        "writes-after-two=%u writes-after-three=%u max-write-lag=%lld\n",
                        clock.num,clock.den,acceptedCount,lateInputs,maxInputLag,pastTwo,pastThree,maxWriteLag);
            for (size_t i=0; i<acceptedTimes.size(); ++i) {
                std::printf("PacedFrame frame=%zu due=%lld accepted=%lld written=%lld\n",
                            i,clock.Time(i),acceptedTimes[i],writeEnds[i]);
            }
        }
        if (queueOutput)
            std::printf("VE2 queue frames=%llu peak=%u stalls=%u encode-ms=%.3f\n",
                        sent,peak,stalls,(lastCollect-firstSubmit)*msPerTick);
        if (holdQueue) std::printf("VE2 held packets=%u before first write\n",held);
        if (initialLength)
            std::printf("VE2 initialized bytes=%lld init-ms=%.3f trim-ms=%.3f\n", initialLength, initMs, trimMs);
        for (size_t i=0; i<writeTimings.size(); ++i) {
            const auto &t = writeTimings[i];
            std::printf("WritePacket frame=%zu offset=%lld bytes=%lu queue=%.3f write=%.3f wait=%.3f\n",
                        i, t.offset, (unsigned long)t.bytes, t.queueMs, t.writeMs, t.waitMs);
        }
    }

    HRESULT Encode(IMFSample *sample, UINT w, UINT h)
    {
        if (w != width || h != height) return MF_E_INVALIDMEDIATYPE;
        if (stats) {
            SunxiVideoDecodeTiming t{};
            UINT32 size = 0;
            VE_CHECK(sample->GetBlob(SUNXI_VIDEO_DECODE_TIMING, reinterpret_cast<BYTE *>(&t), sizeof(t), &size));
            if (size != sizeof(t)) return E_UNEXPECTED;
            dxva.beginFrame += t.beginFrame;
            dxva.fillBuffers += t.fillBuffers;
            dxva.submitBuffers += t.submitBuffers;
            dxva.endFrame += t.endFrame;
            begins.push_back(t.beginFrame * msPerTick);
            fills.push_back(t.fillBuffers * msPerTick);
            submits.push_back(t.submitBuffers * msPerTick);
            ends.push_back(t.endFrame * msPerTick);
        }
        if (pending) VE_CHECK(Collect());
        if (queueOutput) {
            VE_CHECK(Retire(false));
            VE_CHECK(WriteOutput());
        } else {
            // Both single-picture slots may be occupied.
            VE_CHECK(FinishWrite());
        }
        if (signalRate) {
            // Elementary streams have no container clock. Timestamp pictures
            // in display order, including delayed or repeated decoder output.
            pendingTime = clock.Time(submitted);
            pendingDuration = clock.Time(submitted + 1) - pendingTime;
            VE_CHECK(sample->SetSampleTime(pendingTime));
            VE_CHECK(sample->SetSampleDuration(pendingDuration));
        } else {
            VE_CHECK(sample->GetSampleTime(&pendingTime));
        }
        if (!submitted) firstSubmit = Ticks();
        HRESULT accepted = mft->ProcessInput(0,sample,0);
        while (queueOutput && accepted == MF_E_NOTACCEPTING && retired < sent) {
            // The remaining bank space cannot hold another full-size job.
            // Wait only until a writer has made progress, then retry this input.
            ++stalls;
            VE_CHECK(Retire(true));
            accepted = mft->ProcessInput(0,sample,0);
        }
        VE_CHECK(accepted);
        ++submitted;
        pending = true;
        // Count decoded pictures in display order. The picture just
        // accepted retains its old quality, including in pipeline mode.
        if (nextQuality && submitted == qualityAt) VE_CHECK(JpegQuality(nextQuality));
        // Keep one completed slot pinned while submitting into the other.
        // Write the previous stream before ever collecting another result.
        if (!pipeline) VE_CHECK(Collect());
        return WriteOutput();
    }

    HRESULT Collect()
    {
        const LONGLONG start = Ticks();
        VE_CHECK(Wait(METransformHaveOutput));
        MFT_OUTPUT_DATA_BUFFER out = {};
        DWORD status = 0;
        HRESULT hr = mft->ProcessOutput(0, 1, &out, &status);
        Ptr<IMFSample> coded;
        coded.Attach(out.pSample);
        if (out.pEvents) out.pEvents->Release();
        VE_CHECK(hr);
        if (!coded || status || out.dwStatus || !MFGetAttributeUINT32(coded.Get(), MFSampleExtension_CleanPoint, FALSE))
            return E_UNEXPECTED;
        LONGLONG codedTime;
        VE_CHECK(coded->GetSampleTime(&codedTime));
        if (pendingTime != codedTime) return E_UNEXPECTED;
        if (bindHint && !MFGetAttributeUINT32(coded.Get(), SUNXI_VE_DIRECT_TEXTURE, FALSE))
            return E_UNEXPECTED;
        if (queueOutput && !MFGetAttributeUINT32(coded.Get(), SUNXI_VE_OUTPUT_QUEUE, FALSE))
            return E_UNEXPECTED;
        if (signalRate) {
            LONGLONG duration;
            VE_CHECK(coded->GetSampleDuration(&duration));
            if (duration != pendingDuration) return E_UNEXPECTED;
        }
        SunxiVeTiming timing = {};
        UINT32 bytes = 0;
        VE_CHECK(coded->GetBlob(SUNXI_VE_TIMING, reinterpret_cast<BYTE *>(&timing), sizeof(timing), &bytes));
        if (bytes != sizeof(timing)) return E_UNEXPECTED;
        selectMs += timing.select * msPerTick;
        submitMs += timing.submit * msPerTick;
        if (stats) workerSubmits.push_back(timing.submit * msPerTick);
        const LONGLONG ready = Ticks();
        lastCollect = ready;
        waitMs += (ready - start) * msPerTick;
        if (stats) waits.push_back((ready - start) * msPerTick);
        if (deferred) return E_UNEXPECTED;
        VE_CHECK(coded->GetBufferByIndex(0, &deferred));
        pending = false;
        return Wait(METransformNeedInput);
    }

    HRESULT WriteOutput()
    {
        if (!deferred) return S_OK;
        if (writing) return E_UNEXPECTED;
        if (queueOutput && sent-retired == depth) {
            ++stalls;
            VE_CHECK(Retire(true));
        }
        VE_CHECK(deferred->Lock(&writeData, nullptr, &writeBytes));
        MEMORY_BASIC_INFORMATION info = {};
        if (jpegQuality && (writeBytes <= 625 || writeData[0] != 0xff || writeData[1] != 0xd8 ||
            writeData[writeBytes-2] != 0xff || writeData[writeBytes-1] != 0xd9)) {
            deferred->Unlock();
            return E_UNEXPECTED;
        }
        if (!writeBytes || !VirtualQuery(writeData, &info, sizeof(info)) ||
            (info.Protect & 255) != (bindHint ? PAGE_READWRITE : PAGE_READONLY)) {
            deferred->Unlock();
            return E_UNEXPECTED;
        }
        if (queueOutput) {
            // Every outstanding packet still owns its DMA range. Check
            // addresses as integers since distinct banks are separate views.
            const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(writeData);
            for (UINT64 i = retired; i < sent; ++i) {
                const auto &live = packets[i % depth];
                const ULONG_PTR other = reinterpret_cast<ULONG_PTR>(live.data);
                if (address < other ? other-address < writeBytes : address-other < live.bytes) {
                    deferred->Unlock();
                    std::printf("VE2 overlapping queued output %llu and %llu\n",i,sent);
                    return E_UNEXPECTED;
                }
            }
            Packet &p = packets[sent % depth];
            p.buffer.Attach(deferred.Detach());
            p.data = writeData;
            p.bytes = writeBytes;
            p.queued = Ticks();
            AcquireSRWLockExclusive(&queueLock);
            const bool idle = sent == done;
            ++sent;
            if (sent-retired > peak) peak = unsigned(sent-retired);
            if (idle && (!holdQueue || released)) SubmitThreadpoolWork(writer);
            ReleaseSRWLockExclusive(&queueLock);
            return S_OK;
        }
        writing.Attach(deferred.Detach());
        if (writer) {
            queuedAt = Ticks();
            SubmitThreadpoolWork(writer);
            return S_OK;
        }
        WriteOne(nullptr, this, nullptr);
        return FinishWrite();
    }

    HRESULT FinishWrite()
    {
        if (!writing) return S_OK;
        double elapsed = 0;
        if (writer) {
            const LONGLONG start = Ticks();
            WaitForThreadpoolWorkCallbacks(writer, FALSE);
            elapsed = (Ticks() - start) * msPerTick;
            writerWaitMs += elapsed;
            if (stats) writerWaits.push_back(elapsed);
        }
        const HRESULT hr = writing->Unlock();
        writing.Reset();
        writeData = nullptr;
        VE_CHECK(writeResult);
        VE_CHECK(hr);
        writeMs += writeTicks * msPerTick;
        if (stats) writes.push_back(writeTicks * msPerTick);
        if (writeDetails) writeTimings.push_back({outputBytes, writeBytes, queueTicks * msPerTick,
                                                  writeTicks * msPerTick, elapsed});
        RecordWrite(writeEnd);
        outputBytes += writeBytes;
        ++completed;
        return S_OK;
    }

    HRESULT Drain()
    {
        if (pending) VE_CHECK(Collect());
        VE_CHECK(FinishWrite());
        VE_CHECK(WriteOutput());
        VE_CHECK(FinishWrite());
        if (queueOutput) VE_CHECK(FinishQueue());
        VE_CHECK(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
        VE_CHECK(mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
        VE_CHECK(Wait(METransformDrainComplete));
        VE_CHECK(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0));
        VE_CHECK(VerifyOutput());
        if (submitted != completed) return E_UNEXPECTED;
        if (bindHint) std::printf("VE2 standard binding frames=%u direct NV12, independent compressed output\n", completed);
        if (nextQuality && submitted <= qualityAt) return E_INVALIDARG;
        if (jpegQuality)
            std::printf("VE2 MJPEG quality=%u switch-index=%u next=%u frames=%u\n",
                        jpegQuality, qualityAt, nextQuality, completed);
        if (clock.paced && (acceptedCount != submitted || inputPacer.count != acceptedCount ||
            (writeDetails && (writeEnds.size() != completed || acceptedTimes.size() != acceptedCount))))
            return E_UNEXPECTED;
        if (signalRate)
            std::printf("VE2 timing fps=%u/%u samples=%u duration-100ns=%lld\n",
                        clock.num, clock.den, completed, clock.Time(submitted));
        std::printf("VE2 %s %u frames ms/frame: decoder %.3f wait %.3f write %.3f worker-select %.3f worker-submit %.3f\n",
                    pipeline ? "pipeline" : "serial", completed, decodeMs / completed, waitMs / completed,
                    writeMs / completed, selectMs / completed, submitMs / completed);
        if (stats) {
            double factor = msPerTick / completed;
            std::printf("DXVA ms/frame: begin %.3f fill %.3f submit %.3f end %.3f async-write=%d writer-wait %.3f\n",
                        dxva.beginFrame * factor, dxva.fillBuffers * factor, dxva.submitBuffers * factor,
                        dxva.endFrame * factor, asyncWrite, writerWaitMs / completed);
            Distribution("DecoderBeginFrame", begins);
            Distribution("DecoderFillBuffers", fills);
            Distribution("SubmitDecoderBuffers", submits);
            Distribution("DecoderEndFrame", ends);
            Distribution("EncoderSubmit", workerSubmits);
            Distribution("HaveOutput", waits);
            Distribution("WriteFile", writes);
            Distribution("WriterWait", writerWaits);
        }
        return S_OK;
    }

    void Close()
    {
        FinishWrite();
        if (queueOutput && writer) FinishQueue();
        if (writer) CloseThreadpoolWork(writer);
        writer = nullptr;
        deferred.Reset();
        if (shutdown) shutdown->Shutdown();
        shutdown.Reset();
        events.Reset();
        mft.Reset();
        if (file != INVALID_HANDLE_VALUE) {
            // Failure or early cancellation can leave an unused zero tail.
            const HRESULT hr = TrimOutput();
            if (FAILED(hr)) std::printf("VE2 trim failed 0x%08lx\n", (unsigned long)hr);
            CloseHandle(file);
        }
        file = INVALID_HANDLE_VALUE;
    }
    ~VeTranscode() { Close(); }
#undef VE_CHECK
};
