/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
// All fields are compiled into the catalog-signed image. Only add records
// approved for the exact enrolled module, firmware and installation territory.
struct AIC_CHANNEL {
    USHORT Frequency;
    UCHAR Band; // 0: 2.4 GHz, 1: 5 GHz
    UCHAR Flags; // FullMAC NO_IR=1, DISABLED=2, RADAR=4
    CHAR MaxDbm;
};
struct AIC_PROFILE {
    ULONG Version;
    UCHAR Mac[6];
    ULONG Lmac;
    USHORT Territory; // approved two-letter ASCII code in network byte order
    UCHAR ChannelCount;
    const AIC_CHANNEL *Channels;
};
const AIC_PROFILE *AicSelectProfile(const UCHAR *mac,ULONG lmac);
const AIC_CHANNEL *AicFindChannel(const AIC_PROFILE *p,USHORT frequency);
