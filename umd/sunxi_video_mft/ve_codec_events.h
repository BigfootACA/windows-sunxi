/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// ICodecAPI notifications are DirectShow events. Never enqueue them on the
// asynchronous MFT queue. All state below shares the transform's lock.
class CodecEvents : public IMediaEventEx {
protected:
    SRWLOCK lock = SRWLOCK_INIT;
    bool stopped = false;
    enum Property : UINT { Mode, Rate, Gop, Quality, Force, List, Unknown };
    static const GUID &Key(UINT i) {
        static const GUID keys[]={CODECAPI_AVEncCommonRateControlMode,
            CODECAPI_AVEncCommonMeanBitRate,CODECAPI_AVEncMPVGOPSize,
            CODECAPI_AVEncCommonQuality,CODECAPI_AVEncVideoForceKeyFrame,CODECAPI_CHANGELISTS};
        return keys[i];
    }
    static UINT Index(const GUID &key) {
        for (UINT i=0;i<Unknown;++i) if (Key(i)==key) return i;
        return Unknown;
    }
    static ULONG Expand(UINT mask,GUID *keys) {
        ULONG n=0;
        for (UINT i=0;i<List;++i) if (mask & (1u<<i)) keys[n++]=Key(i);
        return n;
    }
    static HRESULT CopyChanges(UINT mask,GUID **out,ULONG *count) {
        if (!mask || !out) return S_OK;
        GUID keys[List];
        ULONG n=Expand(mask,keys);
        *out=static_cast<GUID *>(CoTaskMemAlloc(n*sizeof(GUID)));
        if (!*out) return E_OUTOFMEMORY;
        memcpy(*out,keys,n*sizeof(GUID));
        *count=n;
        return S_OK;
    }
private:
    static constexpr UINT Capacity=64;
    struct Batch { UINT pending, changed; };
    struct Packet {
        CodecAPIEventData data;
        GUID keys[List];
        LONG_PTR cookie;
        bool used;
    };
    static_assert(offsetof(Packet,keys)==sizeof(CodecAPIEventData),"event payload");
    struct Queue {
        HANDLE signal=nullptr;
        UINT subscribed=0, head=0, size=0;
        LONG_PTR cookies[Unknown]{};
        Batch batch[Capacity]{};
        Packet packets[Capacity]{};
        ~Queue() { if (signal) CloseHandle(signal); }
        Batch &At(UINT offset) { return batch[(head+offset)%Capacity]; }
        void Pop() {
            head=(head+1)%Capacity;
            if (!--size) ResetEvent(signal);
        }
        void Cancel(UINT index) {
            const UINT bit=1u<<index;
            subscribed&=~bit;
            UINT kept=0;
            for (UINT i=0;i<size;++i) {
                auto b=At(i);
                b.pending&=~bit;
                if (b.pending) At(kept++)=b;
            }
            size=kept;
            if (!size) ResetEvent(signal);
        }
        HRESULT Take(LONG *code,LONG_PTR *user,LONG_PTR *payload) {
            for (auto &packet:packets) {
                if (packet.used) continue;
                Batch &b=At(0);
                UINT index=0;
                while (!(b.pending & (1u<<index))) ++index;
                packet={};
                packet.used=true;
                packet.cookie=cookies[index];
                packet.data.guid=Key(index);
                if (index==List) packet.data.dataLength=Expand(b.changed,packet.keys)*DWORD(sizeof(GUID));
                *code=EC_CODECAPI_EVENT;
                *user=packet.cookie;
                *payload=reinterpret_cast<LONG_PTR>(&packet.data);
                b.pending&=~(1u<<index);
                if (!b.pending) Pop();
                return S_OK;
            }
            return E_OUTOFMEMORY; // client must release outstanding packets
        }
    };
    std::unique_ptr<Queue> queue;
    HRESULT EnsureQueue() {
        if (!queue) {
            std::unique_ptr<Queue> q(new(std::nothrow) Queue);
            if (!q) return E_OUTOFMEMORY;
            q->signal=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            if (!q->signal) return HRESULT_FROM_WIN32(GetLastError());
            queue=std::move(q);
        }
        return S_OK;
    }
protected:
    HRESULT Subscribe(const GUID *key,LONG_PTR cookie,bool enable) {
        if (!key) return E_POINTER;
        UINT index=Index(*key);
        if (index==Unknown) return E_NOTIMPL;
        Guard g(lock);
        if (stopped) return MF_E_SHUTDOWN;
        if (enable) TRY(EnsureQueue());
        if (queue) {
            queue->Cancel(index);
            if (enable) {
                queue->cookies[index]=cookie;
                queue->subscribed|=1u<<index;
            }
        }
        return S_OK;
    }
    void Publish(UINT changed) {
        if (!changed || !queue || stopped) return;
        auto &q=*queue;
        UINT pending=q.subscribed & (changed | (1u<<List));
        if (!pending) return;
        // Under backpressure merge invalidations in the last unread batch.
        // Never block the encoder, allocate on a worker or overwrite a lease.
        if (q.size==Capacity) {
            auto &last=q.At(Capacity-1);
            last.pending|=pending;
            last.changed|=changed;
        } else {
            q.At(q.size++)={pending,changed};
            if (q.size==1) SetEvent(q.signal);
        }
    }
    void StopNotifications() {
        stopped=true;
        if (queue) SetEvent(queue->signal);
    }
public:
    STDMETHODIMP GetEventHandle(OAEVENT *handle) override {
        if (!handle) return E_POINTER;
        Guard g(lock);
        if (stopped) return MF_E_SHUTDOWN;
        TRY(EnsureQueue());
        *handle=reinterpret_cast<OAEVENT>(queue->signal);
        return S_OK;
    }
    STDMETHODIMP GetEvent(LONG *code,LONG_PTR *user,LONG_PTR *payload,LONG timeout) override {
        if (!code || !user || !payload) return E_POINTER;
        *code=0; *user=0; *payload=0;
        if (timeout < -1) return E_INVALIDARG;
        const ULONGLONG start=GetTickCount64();
        for (;;) {
            HANDLE signal;
            {
                Guard g(lock);
                if (stopped) return MF_E_SHUTDOWN;
                if (queue && queue->size) return queue->Take(code,user,payload);
                if (!timeout) return E_ABORT;
                TRY(EnsureQueue());
                signal=queue->signal;
            }
            DWORD remaining=INFINITE;
            if (timeout!=-1) {
                ULONGLONG elapsed=GetTickCount64()-start;
                if (elapsed>=DWORD(timeout)) return E_ABORT;
                remaining=DWORD(timeout)-DWORD(elapsed);
            }
            DWORD result=WaitForSingleObject(signal,remaining);
            if (result==WAIT_TIMEOUT) return E_ABORT;
            if (result!=WAIT_OBJECT_0) return HRESULT_FROM_WIN32(GetLastError());
        }
    }
    STDMETHODIMP FreeEventParams(LONG code,LONG_PTR user,LONG_PTR payload) override {
        Guard g(lock);
        if (queue && code==EC_CODECAPI_EVENT)
            for (auto &packet:queue->packets)
                if (packet.used && reinterpret_cast<LONG_PTR>(&packet.data)==payload && packet.cookie==user) {
                    packet.used=false;
                    return S_OK;
                }
        return E_INVALIDARG;
    }
    // In-process event retrieval only. This transform is not a filter graph.
    STDMETHODIMP WaitForCompletion(LONG,LONG *) override { return E_NOTIMPL; }
    STDMETHODIMP CancelDefaultHandling(LONG) override { return E_NOTIMPL; }
    STDMETHODIMP RestoreDefaultHandling(LONG) override { return E_NOTIMPL; }
    STDMETHODIMP SetNotifyWindow(OAHWND,LONG,LONG_PTR) override { return E_NOTIMPL; }
    STDMETHODIMP SetNotifyFlags(LONG) override { return E_NOTIMPL; }
    STDMETHODIMP GetNotifyFlags(LONG *) override { return E_NOTIMPL; }
    STDMETHODIMP GetTypeInfoCount(UINT *count) override {
        if (!count) return E_POINTER;
        *count=0;
        return S_OK;
    }
    STDMETHODIMP GetTypeInfo(UINT,LCID,ITypeInfo **) override { return DISP_E_BADINDEX; }
    STDMETHODIMP GetIDsOfNames(REFIID,LPOLESTR *,UINT,LCID,DISPID *) override { return DISP_E_UNKNOWNNAME; }
    STDMETHODIMP Invoke(DISPID,REFIID,LCID,WORD,DISPPARAMS *,VARIANT *,EXCEPINFO *,UINT *) override {
        return DISP_E_MEMBERNOTFOUND;
    }
};

