/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "policy.h"
static const AIC_PROFILE profiles[] = {
    {} // End marker. No approved board profile in this delivery.
};
const AIC_CHANNEL *AicFindChannel(const AIC_PROFILE *p,USHORT frequency)
{
    if(!p)return nullptr;
    for(UCHAR i=0;i<p->ChannelCount;++i) {
        if(p->Channels[i].Frequency==frequency)return &p->Channels[i];
    }
    return nullptr;
}
const AIC_PROFILE *AicSelectProfile(const UCHAR *mac,ULONG lmac)
{
    const AIC_PROFILE *result=nullptr;
    for(const auto &p:profiles) {
        if(!p.Version)break;
        if(p.Version!=1 || p.Lmac!=lmac || !RtlEqualMemory(p.Mac,mac,6))continue;
        if(result || !p.ChannelCount || p.ChannelCount>42 || !p.Channels)return nullptr;
        UCHAR first=(UCHAR)(p.Territory>>8),second=(UCHAR)p.Territory;
        if(first<'A' || first>'Z' || second<'A' || second>'Z')return nullptr;
        ULONG count[2]={};
        for(UCHAR i=0;i<p.ChannelCount;++i) {
            const auto &c=p.Channels[i];
            if(c.Band>1 || (c.Flags & ~7u) || c.MaxDbm>40 || c.MaxDbm< -40)return nullptr;
            if(c.Band==0 && c.Frequency!=2484 && (c.Frequency<2412 || c.Frequency>2472 ||
               (c.Frequency-2412)%5))return nullptr;
            if(c.Band==1 && (c.Frequency<5000 || c.Frequency>5900 || c.Frequency%5))return nullptr;
            if(AicFindChannel(&p,c.Frequency)!=&c)return nullptr;
            if(c.Band==0)++count[0];
            else ++count[1];
        }
        if(count[0]>14 || count[1]>28)return nullptr;
        result=&p;
    }
    return result;
}
