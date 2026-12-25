/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Negotiation trace of the encoder, as strings on SUNXI_VIDEO_MFT_ETW_PROVIDER.
// An application that turns the encoder down falls back to a software one
// without an error, so the refused type or property is only visible here.
#include <evntprov.h>
#include <cstdarg>
#include <cstdio>
#include <cwchar>

class EncoderTrace {
    REGHANDLE handle=0;
public:
    EncoderTrace() {
        if (EventRegister(&SUNXI_VIDEO_MFT_ETW_PROVIDER,nullptr,nullptr,&handle)!=ERROR_SUCCESS) handle=0;
    }
    ~EncoderTrace() { if (handle) EventUnregister(handle); }
    bool On() const { return handle && EventProviderEnabled(handle,5,0); }
    void Write(const char *format,...) const {
        if (!On()) return;
        char line[1200];
        va_list args;
        va_start(args,format);
        vsnprintf(line,sizeof(line),format,args);
        va_end(args);
        WCHAR wide[1240];
        _snwprintf_s(wide,ARRAYSIZE(wide),_TRUNCATE,L"sunxi_ve_encoder: %hs",line);
        EventWriteString(handle,5,0,wide);
    }
    // Every attribute as the first word of its key and its value.
    void Type(const char *what,IMFMediaType *type,DWORD flags,HRESULT hr) const {
        if (!On()) return;
        char list[1000]="";
        size_t used=0;
        UINT32 count=0;
        if (type) type->GetCount(&count);
        for (UINT32 i=0;i<count && used<sizeof(list)-80;++i) {
            GUID key{};
            PROPVARIANT v;
            PropVariantInit(&v);
            if (FAILED(type->GetItemByIndex(i,&key,&v))) continue;
            int n;
            const unsigned long id=key.Data1;
            if (v.vt==VT_UI4) n=snprintf(list+used,sizeof(list)-used," %08lx=%lu",id,v.ulVal);
            else if (v.vt==VT_UI8) n=snprintf(list+used,sizeof(list)-used," %08lx=%lu:%lu",id,
                                              v.uhVal.HighPart,v.uhVal.LowPart);
            else if (v.vt==VT_CLSID) n=snprintf(list+used,sizeof(list)-used," %08lx={%08lx}",id,v.puuid->Data1);
            else n=snprintf(list+used,sizeof(list)-used," %08lx(vt %u)",id,v.vt);
            PropVariantClear(&v);
            if (n>0) used+=size_t(n);
        }
        Write("%s%s -> 0x%08lx%s",what,flags & MFT_SET_TYPE_TEST_ONLY ? " (test)" : "",(unsigned long)hr,
              type ? list : " none");
    }
};
