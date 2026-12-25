/* SPDX-License-Identifier: GPL-2.0-or-later */
// One of our management frames that the chip encrypts (aic_tx_shield): checks
// what the chip and the other side need, and takes it out.
#pragma once
#include <stdint.h>
#include <string.h>
#include <vector>

// last: the number of the last frame with this key; each has to be higher.
static inline bool OpenFrame(uint64_t *last,const uint8_t *frame,size_t length,std::vector<uint8_t> *plain)
{
    enum { HEAD=24, CCMP=8, MIC=8 };
    static const uint8_t room[MIC]={};
    if(length<HEAD+CCMP+MIC || !(frame[1]&0x40) || frame[HEAD+2] || frame[HEAD+3]!=0x20 ||
        memcmp(frame+length-MIC,room,MIC))return false;
    uint64_t packet=frame[HEAD]|(uint64_t)frame[HEAD+1]<<8;
    for(int i=0;i<4;++i)packet|=(uint64_t)frame[HEAD+4+i]<<(16+8*i);
    // The firmware counts from 0 with the same key.
    if(packet<=*last || packet<(uint64_t)1<<40)return false;
    *last=packet;
    plain->assign(frame,frame+HEAD);
    (*plain)[1]&=(uint8_t)~0x40;
    plain->insert(plain->end(),frame+HEAD+CCMP,frame+length-MIC);
    return true;
}
