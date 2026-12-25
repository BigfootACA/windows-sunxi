/* SPDX-License-Identifier: GPL-2.0-or-later */
// What the station can do, reported once from PrepareHardware. WiFiCx copies
// all of it, and drops combinations it does not like without a word. Only
// combinations that are known to pass are used here: 20 MHz with HT and HE on
// 2.4 GHz, up to the 40 or 80 MHz of the chip with VHT and HE on 5 GHz, open
// networks, and WPA2- and WPA3-Personal with CCMP and BIP-CMAC-128, as far as the
// setting Security allows.
#include "wifi.h"

struct AIC_CAPS_WORK {
    WDI_CHANNEL_MAPPING_ENTRY Channels[2][AIC_SCAN_CHANNEL_MAX];
    WIFI_PHY_INFO Phys[6];
    WIFI_DEVICE_CAPABILITIES Device;
    WIFI_STATION_CAPABILITIES Station;
};

static VOID FillPhy(WIFI_PHY_INFO *phy,WDI_PHY_TYPE type,BOOLEAN cck,BOOLEAN ofdm)
{
    // In units of 500 kbit/s.
    static const UINT16 rates[]={2,4,11,22,12,18,24,36,48,72,96,108};
    phy->PhyType=type;
    phy->NumberDataRateEntries=0;
    for(ULONG i=0;i<ARRAYSIZE(rates);++i) {
        if(!(i<4?cck:ofdm))continue;
        auto &entry=phy->DataRateList[phy->NumberDataRateEntries++];
        entry.DataRateFlag=WDI_DATA_RATE_RX_RATE|WDI_DATA_RATE_TX_RATE;
        entry.DataRateValue=rates[i];
    }
}
static NTSTATUS ReportDevice(AIC_WIFI *w,const aic_radio *radio,WIFI_DEVICE_CAPABILITIES *c)
{
    WIFI_DEVICE_CAPABILITIES_INIT(c);
    c->HardwareRadioState=TRUE; // there is no switch
    c->SoftwareRadioState=w->RadioOn;
    for(ULONG i=0;i+1<sizeof(w->Port->Identity.firmware) && w->Port->Identity.firmware[i];++i)
        c->FirmwareVersion[i]=(UCHAR)w->Port->Identity.firmware[i];
    c->NumRxStreams=radio->streams;
    c->NumTxStreams=radio->streams;
    c->SAEAuthenticationSupported=w->Security>=AicSecurityWpa3;
    c->BluetoothCoexistenceSupport=WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;
    return WifiDeviceSetDeviceCapabilities(w->Device,c);
}
// This is not support for WEP, and it has to stay. Before the system joins a Wi-Fi
// Direct group, it runs Protected Setup in a connection of its own whose profile says
// open with WEP, although nothing in it is encrypted. The WLAN service looks for that
// pair in the list of the STATION and refuses the pairing (ERROR_NO_MATCH, 1169) when
// it is missing, without asking us. Seen on Windows 11 with a tablet as the owner.
// A connection to a network with WEP is refused before anything is sent: TakeOpenCipher
// in connect.cpp takes the pair only together with the element of Protected Setup.
// The profile names the general WEP; the other two are for tests (AIC_PAIR_*).
enum { AIC_PAIRS_MORE = 3, AIC_WEP_KEY_MAX = 13 };
static ULONG MorePairs(DOT11_AUTH_CIPHER_PAIR *list,ULONG more)
{
    ULONG n=0;
    if(more&AIC_PAIR_WEP)list[n++]={DOT11_AUTH_ALGO_80211_OPEN,DOT11_CIPHER_ALGO_WEP};
    if(more&AIC_PAIR_WEP40)list[n++]={DOT11_AUTH_ALGO_80211_OPEN,DOT11_CIPHER_ALGO_WEP40};
    if(more&AIC_PAIR_WEP104)list[n++]={DOT11_AUTH_ALGO_80211_OPEN,DOT11_CIPHER_ALGO_WEP104};
    return n;
}
// What the system was told, and whether it took it: a pair that is refused looks like
// one that does not help.
static VOID TellPairs(PCSTR what,const DOT11_AUTH_CIPHER_PAIR *list,ULONG count,NTSTATUS status)
{
    for(ULONG i=0;i<count;++i)AicTraceDirect(what,status,(ULONG)list[i].AuthAlgoId,(ULONG)list[i].CipherAlgoId);
}
static NTSTATUS ReportStation(AIC_WIFI *w,WIFI_STATION_CAPABILITIES *c,ULONG more)
{
    // In the order of AIC_SECURITY.
    DOT11_AUTH_CIPHER_PAIR data[3+AIC_PAIRS_MORE]={
        {DOT11_AUTH_ALGO_80211_OPEN,DOT11_CIPHER_ALGO_NONE},
        {DOT11_AUTH_ALGO_RSNA_PSK,DOT11_CIPHER_ALGO_CCMP},
        {DOT11_AUTH_ALGO_WPA3_SAE,DOT11_CIPHER_ALGO_CCMP}};
    DOT11_AUTH_CIPHER_PAIR management[]={
        {DOT11_AUTH_ALGO_80211_OPEN,DOT11_CIPHER_ALGO_NONE},
        {DOT11_AUTH_ALGO_RSNA_PSK,DOT11_CIPHER_ALGO_BIP},
        {DOT11_AUTH_ALGO_WPA3_SAE,DOT11_CIPHER_ALGO_BIP}};
    RSNA_AKM_SUITE akms[]={rsna_akm_psk,rsna_akm_sae_pmk256};
    const BOOLEAN sae=w->Security>=AicSecurityWpa3;
    ULONG pairs=sae?3u:2u;
    const ULONG named=MorePairs(data+pairs,more);
    pairs+=named;
    WIFI_STATION_CAPABILITIES_INIT(c);
    if(named)c->WEPKeyValueMaxLength=AIC_WEP_KEY_MAX;
    c->ScanSSIDListSize=AIC_SCAN_SSID_MAX;
    c->DesiredSSIDListSize=1;
    c->PrivacyExemptionListSize=8;
    c->KeyMappingTableSize=32;
    c->DefaultKeyTableSize=4;
    c->MaxNumPerSTA=4;
    c->MFPCapable=w->Security>=AicSecurityPmf;
    c->NumSupportedUnicastAlgorithms=pairs;
    c->UnicastAlgorithmsList=data;
    c->NumSupportedMulticastDataAlgorithms=pairs;
    c->MulticastDataAlgorithmsList=data;
    c->NumSupportedMulticastMgmtAlgorithms=1+(ULONG)w->Security;
    c->MulticastMgmtAlgorithmsList=management;
    c->NumAkmsSupported=ARRAYSIZE(akms)-(sae?0:1);
    c->AkmsList=akms;
    const NTSTATUS status=WifiDeviceSetStationCapabilities(w->Device,c);
    TellPairs("pair for stations, authentication and cipher",data,pairs,status);
    return status;
}
static NTSTATUS ReportBands(AIC_WIFI *w,const aic_radio *radio,AIC_CAPS_WORK *work)
{
    WDI_PHY_TYPE phys[2][4]={
        {WDI_PHY_TYPE_HRDSSS,WDI_PHY_TYPE_ERP,WDI_PHY_TYPE_HT,WDI_PHY_TYPE_HE},
        {WDI_PHY_TYPE_OFDM,WDI_PHY_TYPE_HT,WDI_PHY_TYPE_VHT,WDI_PHY_TYPE_HE}};
    UINT32 widths[]={20,40,80};
    WIFI_BAND_INFO bands[2]={};
    WIFI_BAND_CAPABILITIES c;
    ULONG counts[2]={};
    // Channels to listen on are included, or Windows discards what is heard
    // there.
    for(size_t i=0;i<w->ChannelCount;++i) {
        const aic_channel *channel=&w->Channels[i];
        if(channel->flags&AIC_CHANNEL_DISABLED)continue;
        auto &entry=work->Channels[channel->band][counts[channel->band]++];
        entry.ChannelNumber=aic_channel_number(channel->frequency);
        entry.ChannelCenterFrequency=channel->frequency;
    }
    for(ULONG b=0;b<2;++b) {
        bands[b].BandID=b?WDI_BAND_ID_5000:WDI_BAND_ID_2400;
        bands[b].BandState=TRUE;
        bands[b].NumValidPhyTypes=ARRAYSIZE(phys[b])-(w->Modes&AIC_MODE_HE?0:1);
        bands[b].ValidPhyTypeList=phys[b];
        bands[b].NumValidChannelTypes=counts[b];
        bands[b].ValidChannelTypes=work->Channels[b];
        // AIC_WIDTH_20 is 0, and the others follow in the order of widths.
        bands[b].NumChannelWidths=b?radio->max_width+1:1;
        bands[b].ChannelWidthList=widths;
    }
    WIFI_BAND_CAPABILITIES_INIT(&c);
    c.NumBands=w->Port->Identity.has_5g?2:1;
    c.BandInfoList=bands;
    return WifiDeviceSetBandCapabilities(w->Device,&c);
}
static NTSTATUS ReportPhys(AIC_WIFI *w,WIFI_PHY_INFO *phys)
{
    WIFI_PHY_CAPABILITIES c;
    WIFI_PHY_CAPABILITIES_INIT(&c);
    FillPhy(&phys[c.NumPhyTypes++],WDI_PHY_TYPE_HRDSSS,TRUE,FALSE);
    FillPhy(&phys[c.NumPhyTypes++],WDI_PHY_TYPE_ERP,TRUE,TRUE);
    FillPhy(&phys[c.NumPhyTypes++],WDI_PHY_TYPE_HT,TRUE,TRUE);
    if(w->Port->Identity.has_5g) {
        FillPhy(&phys[c.NumPhyTypes++],WDI_PHY_TYPE_OFDM,FALSE,TRUE);
        FillPhy(&phys[c.NumPhyTypes++],WDI_PHY_TYPE_VHT,FALSE,TRUE);
    }
    if(w->Modes&AIC_MODE_HE)FillPhy(&phys[c.NumPhyTypes++],WDI_PHY_TYPE_HE,TRUE,TRUE);
    c.PhyInfoList=phys;
    return WifiDeviceSetPhyCapabilities(w->Device,&c);
}
// nwifi.sys does not attach to a Wi-Fi Direct device that cannot own a group: it
// wants at least one owner, one client, one address and a list of four names.
// There is one interface, for either of them.
static NTSTATUS ReportDirect(AIC_WIFI *w,ULONG more)
{
    // Groups are open, for the setup, or WPA2-Personal.
    DOT11_AUTH_CIPHER_PAIR pairs[3+AIC_PAIRS_MORE]={
        {DOT11_AUTH_ALGO_80211_OPEN,DOT11_CIPHER_ALGO_NONE},
        {DOT11_AUTH_ALGO_RSNA_PSK,DOT11_CIPHER_ALGO_CCMP}};
    WDI_MAC_ADDRESS client;
    WIFI_WIFIDIRECT_CAPABILITIES c;
    const ULONG named=MorePairs(pairs+2,more);
    ULONG count=2+named;
    if(w->DirectSae)pairs[count++]={DOT11_AUTH_ALGO_WPA3_SAE,DOT11_CIPHER_ALGO_CCMP};
    WIFI_WIFIDIRECT_CAPABILITIES_INIT(&c);
    if(named)c.WEPKeyValueMaxLength=AIC_WEP_KEY_MAX;
    RtlCopyMemory(client.Address,w->Port[1].Identity.mac,sizeof(client.Address));
    c.WFDRoleCount=w->Direct.Roles;
    c.ConcurrentGOCount=1;
    c.ConcurrentClientCount=1;
    c.ServiceDiscoverySupported=FALSE;
    RtlCopyMemory(c.DeviceAddress,w->Direct.Address,sizeof(c.DeviceAddress));
    c.DiscoveryFilterListSize=AIC_SCAN_SSID_MAX;
    c.GOClientTableSize=AicOwnerClients(w);
    c.MaxVendorSpecificExtensionIESize=AIC_P2P_IES_MAX/2;
    c.OperatingChannelUpdatesSupported=FALSE;
    c.ScanSSIDListSize=AIC_SCAN_NAMES;
    c.DesiredSSIDListSize=1;
    c.PrivacyExemptionListSize=8;
    c.AssociationTableSize=AicOwnerClients(w);
    c.DefaultKeyTableSize=4;
    c.NumSupportedUnicastAlgorithms=count;
    c.UnicastAlgorithms=pairs;
    c.NumSupportedMulticastDataAlgorithms=count;
    c.MulticastDataAlgorithms=pairs;
    c.NumInterfaceAddresses=1;
    c.InterfaceAddressList=&client;
    const NTSTATUS status=WifiDeviceSetWiFiDirectCapabilities(w->Device,&c);
    TellPairs("pair for Wi-Fi Direct, authentication and cipher",pairs,count,status);
    return status;
}
NTSTATUS AicReportCapabilities(AIC_WIFI *w)
{
    auto work=(AIC_CAPS_WORK *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(AIC_CAPS_WORK),'pciA');
    aic_radio radio;
    if(!work)return STATUS_INSUFFICIENT_RESOURCES;
    aic_device_radio(w->Chip.Id,&radio); // known, or we would not be here
    NTSTATUS status=ReportDevice(w,&radio,&work->Device);
    AicTraceStep("device capabilities",status,w->Port->Identity.has_5g);
    if(NT_SUCCESS(status)) {
        // A station works without the pair for Protected Setup, too.
        const ULONG more=AicDirectUsable(w) && w->SetupPairs&AIC_PAIR_STATION?w->SetupPairs:0;
        status=ReportStation(w,&work->Station,more);
        if(!NT_SUCCESS(status) && more) {
            AicTraceStep("station capabilities with the pair for the setup",status,more);
            status=ReportStation(w,&work->Station,0);
        }
        AicTraceStep("station capabilities",status,0);
    }
    if(NT_SUCCESS(status)) {
        status=ReportBands(w,&radio,work);
        AicTraceStep("band capabilities",status,(ULONG)w->ChannelCount);
    }
    if(NT_SUCCESS(status)) {
        status=ReportPhys(w,work->Phys);
        AicTraceStep("phy capabilities",status,0);
    }
    if(NT_SUCCESS(status) && AicDirectUsable(w)) {
        const ULONG more=w->SetupPairs&AIC_PAIR_DIRECT?w->SetupPairs:0;
        status=ReportDirect(w,more);
        if(!NT_SUCCESS(status) && more) {
            AicTraceStep("Wi-Fi Direct capabilities with the pair for the setup",status,more);
            status=ReportDirect(w,0);
        }
        AicTraceStep("Wi-Fi Direct capabilities",status,w->Direct.Roles);
    }
    ExFreePool(work);
    return status;
}
