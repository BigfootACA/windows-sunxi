/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The part of WiFiCx, NetAdapterCx and of the WDI message library that the
 * driver uses. Parsing returns what the test has put in the request; generated
 * messages carry only what the test looks at.
 */
#pragma once
#include "fake_wdk.h"
#include <vector>
#define __cdecl
#define SYNCHRONIZE 0
#define OBJ_KERNEL_HANDLE 0

using ULONG64=uint64_t;
using NDIS_STATUS=LONG;
#define NDIS_STATUS_SUCCESS 0
#define NDIS_STATUS_FAILURE STATUS_UNSUCCESSFUL
#define NDIS_STATUS_BUFFER_TOO_SHORT ((NDIS_STATUS)0xc0010016)

/* ---- WDI ---- */

struct TLV_CONTEXT { ULONG PeerVersion; };
struct WDI_MESSAGE_HEADER { USHORT PortId,Reserved; NDIS_STATUS Status; UINT32 TransactionId,IhvSpecificId; };
using PWDI_MESSAGE_HEADER=WDI_MESSAGE_HEADER *;
enum { WDI_TASK_SCAN=4, WDI_TASK_CONNECT=6, WDI_TASK_DOT11_RESET=7, WDI_TASK_DISCONNECT=8,
    WDI_TASK_SET_RADIO_STATE=11, WDI_SET_PRIVACY_EXEMPTION_LIST=28, WDI_SET_ADD_CIPHER_KEYS=29,
    WDI_SET_RECEIVE_PACKET_FILTER=130, WDI_SET_DELETE_CIPHER_KEYS=30, WDI_SET_DEFAULT_KEY_ID=31,
    WDI_SET_MULTICAST_LIST=32, WDI_GET_STATISTICS=34,
    WDI_SET_CONNECTION_QUALITY=36, WDI_ABORT_TASK=75, WDI_SET_ADAPTER_CONFIGURATION=85,
    WDI_SET_FLUSH_BSS_ENTRY=97, WDI_SET_SAE_AUTH_PARAMS=135, WDI_SET_LOCATION_PRIVACY=138,
    WDI_TASK_P2P_DISCOVER=5, WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME=9, WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME=10,
    WDI_SET_P2P_LISTEN_STATE=26, WDI_SET_ADVERTISEMENT_INFORMATION=89, WDI_TASK_CHANGE_OPERATION_MODE=90,
    WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN=108,
    WDI_SET_P2P_WPS_ENABLED=123, WDI_TASK_START_AP=14, WDI_TASK_STOP_AP=15,
    WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE=17, WDI_TASK_ROAM=100 };
enum { WDI_INDICATION_SCAN_COMPLETE=60, WDI_INDICATION_BSS_ENTRY_LIST=62,
    WDI_INDICATION_RADIO_STATUS=63, WDI_INDICATION_DOT11_RESET_COMPLETE=64,
    WDI_INDICATION_SET_RADIO_STATE_COMPLETE=65, WDI_INDICATION_ASSOCIATION_RESULT=66,
    WDI_INDICATION_LINK_STATE_CHANGE=67, WDI_INDICATION_CONNECT_COMPLETE=68,
    WDI_INDICATION_DISASSOCIATION=69, WDI_INDICATION_DISCONNECT_COMPLETE=70,
    WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED=134,
    WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED=154, WDI_INDICATION_P2P_DISCOVERY_COMPLETE=161,
    WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE=165,
    WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE=166,
    WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL=184, WDI_INDICATION_CHANGE_OPERATION_MODE_COMPLETE=191,
    WDI_INDICATION_AP_ASSOCIATION_REQUEST_RECEIVED=201, WDI_INDICATION_START_AP_COMPLETE=202,
    WDI_INDICATION_STOP_AP_COMPLETE=203, WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE=204,
    WDI_INDICATION_STOP_AP=205, WDI_INDICATION_ROAMING_NEEDED=52, WDI_INDICATION_ROAM_COMPLETE=101 };
enum WDI_OPERATION_MODE { WDI_OPERATION_MODE_STA=1, WDI_OPERATION_MODE_P2P_DEVICE=8,
    WDI_OPERATION_MODE_P2P_CLIENT=0x10, WDI_OPERATION_MODE_P2P_GO=0x20 };
enum WDI_P2P_DISCOVER_TYPE { WDI_P2P_DISCOVER_TYPE_SCAN_ONLY=1, WDI_P2P_DISCOVER_TYPE_FIND_ONLY,
    WDI_P2P_DISCOVER_TYPE_AUTO, WDI_P2P_DISCOVER_TYPE_SCAN_SOCIAL_CHANNELS };
enum WDI_P2P_ACTION_FRAME_TYPE { WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST=1, // seen on a board
    WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_RESPONSE, WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_CONFIRM,
    WDI_P2P_ACTION_FRAME_INVITATION_REQUEST, WDI_P2P_ACTION_FRAME_INVITATION_RESPONSE,
    WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_REQUEST, WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE };
enum WDI_P2P_LISTEN_STATE { WDI_P2P_LISTEN_STATE_OFF=0, WDI_P2P_LISTEN_STATE_PASSIVE_AVAILABILITY=8,
    WDI_P2P_LISTEN_STATE_AUTOMATIC_AVAILABILITY=16, WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY=24 };
enum WDI_P2P_CHANNEL_INDICATE_REASON { WDI_P2P_CHANNEL_INDICATE_REASON_NEW_CONNECTION=1,
    WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED=3 };
enum WDI_STOP_AP_REASON { WDI_STOP_AP_REASON_CHANNEL_NOT_AVAILABLE=2 };
#define WDI_TRANSACTION_ID_UNSOLICIT 0
#define WDI_DEFINE_OID(id) (0x0e800000+(id))
enum WDI_BAND_ID { WDI_BAND_ID_2400=1, WDI_BAND_ID_5000=2 };
enum { WDI_SCAN_TYPE_AUTO=1, WDI_SCAN_TYPE_PASSIVE_ONLY=3 };
enum WDI_ASSOC_STATUS { WDI_ASSOC_STATUS_SUCCESS=0, WDI_ASSOC_STATUS_FAILURE=1, WDI_ASSOC_STATUS_UNREACHABLE=2,
    WDI_ASSOC_STATUS_ABORTED=5, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST=7,
    WDI_ASSOC_STATUS_NO_AUTH_RESPONSE=41, WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER=44,
    WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE=45,
    WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED=13, WDI_ASSOC_STATUS_ASSOC_FAILED_BY_PEER=54,
    WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE=55, WDI_ASSOC_STATUS_DISASSOCIATE_BY_DEVICE_RESET=60,
    WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN=61, WDI_ASSOC_STATUS_ROAMING_LOW_LINK_QUALITY=15 };
enum WDI_CIPHER_ALGO { WDI_CIPHER_ALGO_NONE=0, WDI_CIPHER_ALGO_WEP40=1, WDI_CIPHER_ALGO_CCMP=4, WDI_CIPHER_ALGO_WEP104=5,
    WDI_CIPHER_ALGO_BIP=6, WDI_CIPHER_ALGO_WEP=0x101 };
using WDI_CIPHER_ALGORITHM=WDI_CIPHER_ALGO;
enum WDI_AUTH_ALGO { WDI_AUTH_ALGO_80211_OPEN=1, WDI_AUTH_ALGO_80211_SHARED_KEY=2, WDI_AUTH_ALGO_RSNA_PSK=7, WDI_AUTH_ALGO_WPA3_SAE=9 };
enum WDI_CIPHER_KEY_TYPE { WDI_CIPHER_KEY_TYPE_NONE, WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY,
    WDI_CIPHER_KEY_TYPE_GROUP_KEY, WDI_CIPHER_KEY_TYPE_IGTK };
enum WDI_PHY_TYPE { WDI_PHY_TYPE_OFDM=4, WDI_PHY_TYPE_ERP=6, WDI_PHY_TYPE_HT=7, WDI_PHY_TYPE_VHT=8, WDI_PHY_TYPE_HE=10 };
enum WDI_DS_INFO { WDI_DS_UNKNOWN=2 };
enum AKM { rsna_akm_1x=1, rsna_akm_psk=2, rsna_akm_sae_pmk256=8 };
enum WDI_SAE_REQUEST_TYPE { WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS, WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS,
    WDI_SAE_REQUEST_TYPE_FAILURE, WDI_SAE_REQUEST_TYPE_SUCCESS, WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS };
enum WDI_SAE_INDICATION_TYPE { WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED,
    WDI_SAE_INDICATION_TYPE_COMMIT_FRAME, WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME,
    WDI_SAE_INDICATION_TYPE_ERROR, WDI_SAE_INDICATION_TYPE_CONFIRM_REQUEST_RESEND_REQUEST };
enum WDI_SAE_STATUS { WDI_SAE_STATUS_SUCCESS=0, WDI_SAE_STATUS_FAILURE=1,
    WDI_SAE_STATUS_COMMIT_MESSAGE_FINITE_GROUP_NOT_PRESENT=13, WDI_SAE_STATUS_COMMIT_MESSAGE_UNSUPPORTED_FINITE_GROUP=14,
    WDI_SAE_STATUS_CONFIRM_MESSAGE_VERIFICATION_FAILED=35,
    WDI_SAE_STATUS_CONFIRM_MESSAGE_RESEND_REQUEST=50, WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_COMMIT_REQUEST=51,
    WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_CONFIRM_REQUEST=52, WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_STATUS=53 };

template<class T> struct LIST {
    UINT32 ElementCount=0;
    T *pElements=nullptr;
    void SimpleAssign(T *p,UINT32 n) { pElements=p; ElementCount=n; }
};
template<class T> struct ARRAY : LIST<T> {
    std::vector<T> Storage;
    NDIS_STATUS AllocateElements(UINT32 n,int)
    {
        Storage.resize(n);
        this->SimpleAssign(Storage.data(),n);
        return NDIS_STATUS_SUCCESS;
    }
};
template<class T> using ArrayOfElements=LIST<T>;
using BYTES=LIST<UINT8>;
struct WDI_MAC { UINT8 Address[6]; };
struct WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER { WDI_BAND_ID BandID; LIST<UINT32> ChannelList; };
struct WDI_SCAN_PARAMETERS {
    using BAND=WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER;
    struct { bool BandChannelList_IsPresent=false; } Optional;
    struct { int AllowedScanType=WDI_SCAN_TYPE_AUTO; } ScanModeParameters;
    struct { UINT8 Address[6]={0xff,0xff,0xff,0xff,0xff,0xff}; } BSSID;
    LIST<BYTES> SSIDList;
    LIST<BAND> BandChannelList;
};
struct WDI_CHANNEL { UINT32 ChannelNumber; WDI_BAND_ID BandId; };
struct WDI_CANDIDATE {
    struct { bool ProbeResponseFrame_IsPresent=false,BeaconFrame_IsPresent=false; } Optional;
    WDI_MAC BSSID;
    BYTES ProbeResponseFrame,BeaconFrame;
    WDI_CHANNEL ChannelInfo;
};
struct WDI_TASK_CONNECT_PARAMETERS {
    struct {
        struct { bool RsnaAkmSuites_IsPresent=false,AllowedBSSIDs_IsPresent=false,
            DisallowedBSSIDs_IsPresent=false,AssociationRequestVendorIE_IsPresent=false; } Optional;
        LIST<WDI_AUTH_ALGO> AuthenticationAlgorithms;
        LIST<WDI_CIPHER_ALGO> UnicastCipherAlgorithms,MulticastCipherAlgorithms;
        LIST<BYTES> SSIDList;
        LIST<AKM> RsnaAkmSuites;
        LIST<WDI_MAC> AllowedBSSIDs,DisallowedBSSIDs;
        BYTES AssociationRequestVendorIE;
        struct { UINT8 RoamRequest=0,MFPEnabled=0; UINT32 RoamNeededReason=0; int RoamTrigger=0; } ConnectionSettings;
    } ConnectParameters;
    LIST<WDI_CANDIDATE> PreferredBSSEntryList;
};
struct WDI_TASK_ROAM_PARAMETERS { // the same members, but another type
    decltype(WDI_TASK_CONNECT_PARAMETERS::ConnectParameters) ConnectParameters;
    LIST<WDI_CANDIDATE> PreferredBSSEntryList;
};
struct WDI_TASK_DISCONNECT_PARAMETERS { struct { WDI_MAC MacAddress={}; UINT16 Disassociation80211Reason=0; } DisconnectParameters; };
struct WDI_KEY_TYPE { WDI_CIPHER_KEY_TYPE KeyType; WDI_CIPHER_ALGO CipherAlgorithm; };
struct WDI_SET_ADD_CIPHER_KEYS_CONTAINER {
    struct { bool PeerMacAddress_IsPresent=false,CipherKeyID_IsPresent=false,
        ReceiveSequenceCount_IsPresent=false,CCMPKey_IsPresent=false,BIPKey_IsPresent=false; } Optional;
    WDI_KEY_TYPE CipherKeyTypeInfo;
    WDI_MAC PeerMacAddress;
    struct { UINT32 CipherKeyID; } CipherKeyID;
    struct { UINT8 ReceiveSequenceCount[6]; } ReceiveSequenceCount;
    BYTES CCMPKey,BIPKey;
};
struct WDI_SET_ADD_CIPHER_KEYS_PARAMETERS { LIST<WDI_SET_ADD_CIPHER_KEYS_CONTAINER> SetCipherKey; };
struct WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS { LIST<WDI_SET_ADD_CIPHER_KEYS_CONTAINER> CipherKeyInfo; };
// Wi-Fi Direct.
struct WDI_P2P_CHANNEL { UINT8 CountryOrRegionString[3]={}; UINT8 OperatingClass=0; UINT32 ChannelNumber=0; };
struct WDI_P2P_DEVICE_TYPE { UINT16 CategoryID=0; UINT8 OUI[4]={}; UINT16 SubcategoryID=0; };
struct WDI_P2P_LISTEN_DURATION { UINT32 CycleDuration=0,ListenActiveDuration=0; };
struct WDI_P2P_GROUP_ID { WDI_MAC DeviceAddress={}; BYTES GroupSSID; };
struct WDI_TASK_P2P_DISCOVER_PARAMETERS {
    struct { bool DiscoveryChannelSettings_IsPresent=false,SSIDList_IsPresent=false,VendorIEs_IsPresent=false; } Optional;
    struct { WDI_P2P_DISCOVER_TYPE DiscoveryType=WDI_P2P_DISCOVER_TYPE_AUTO; UINT8 ScanRepeatCount=1;
        UINT32 TimeBetweenScans=0; } DiscoverMode;
    struct SETTINGS { WDI_P2P_LISTEN_DURATION ListenDuration; LIST<WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER> BandChannelList; };
    LIST<SETTINGS> DiscoveryChannelSettings;
    LIST<BYTES> SSIDList;
    BYTES VendorIEs;
};
struct WDI_P2P_REQUEST_INFO {
    struct { bool RemoteListenChannel_IsPresent=false; } Optional;
    struct { UINT8 GOIntent=0,TieBreaker=0; UINT16 GOConfigTimeout=0,ClientConfigTimeout=0;
        WDI_MAC IntendedInterfaceAddress={}; UINT8 GroupCapability=0; } RequestParams;
    WDI_P2P_CHANNEL RemoteListenChannel;
};
struct WDI_P2P_INVITATION_INFO {
    struct { bool GroupBSSID_IsPresent=false,OperatingChannel_IsPresent=false; } Optional;
    struct { UINT16 GOConfigTimeout=0,ClientConfigTimeout=0; UINT8 InvitationFlags=0; } RequestParams;
    WDI_MAC GroupBSSID={};
    WDI_P2P_CHANNEL OperatingChannel;
    WDI_P2P_GROUP_ID GroupID;
};
struct WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME_PARAMETERS {
    struct { bool GONegotiationRequestInfo_IsPresent=false,InvitationRequestInfo_IsPresent=false,
        ProvisionDiscoveryRequestInfo_IsPresent=false,VendorIEs_IsPresent=false; } Optional;
    struct { WDI_P2P_ACTION_FRAME_TYPE RequestFrameType=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST;
        WDI_MAC PeerDeviceAddress={}; UINT8 DialogToken=0; UINT32 SendTimeout=0,PostACKDwellTime=0; } RequestParams;
    WDI_P2P_REQUEST_INFO GONegotiationRequestInfo;
    WDI_P2P_INVITATION_INFO InvitationRequestInfo;
    struct {
        struct { bool GroupID_IsPresent=false,ServiceAttributes_IsPresent=false; } Optional;
        struct { UINT8 GroupCapability=0; } RequestParams;
        WDI_P2P_GROUP_ID GroupID;
    } ProvisionDiscoveryRequestInfo;
    WDI_CANDIDATE DeviceDescriptor={};
    BYTES VendorIEs;
};
struct WDI_INCOMING_P2P_ACTION_FRAME_INFO {
    struct { bool DeviceContext_IsPresent=false; } Optional;
    struct { WDI_P2P_ACTION_FRAME_TYPE ActionFrameType=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST;
        WDI_MAC PeerDeviceAddress={}; UINT8 DialogToken=0; } FrameParams;
    BYTES FrameIEs,DeviceContext;
};
struct WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS {
    struct { bool GONegotiationResponseInfo_IsPresent=false,GONegotiationConfirmationInfo_IsPresent=false,
        InvitationResponseInfo_IsPresent=false,ProvisionDiscoveryResponseInfo_IsPresent=false,
        VendorIEs_IsPresent=false; } Optional;
    struct { WDI_P2P_ACTION_FRAME_TYPE ResponseFrameType=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_RESPONSE;
        WDI_MAC PeerDeviceAddress={}; UINT8 DialogToken=0; UINT32 SendTimeout=0,PostACKDwellTime=0; } ResponseParams;
    struct {
        struct { bool GroupID_IsPresent=false; } Optional;
        struct { UINT8 StatusCode=0,GOIntent=0,TieBreaker=0; UINT16 GOConfigTimeout=0,ClientConfigTimeout=0;
            WDI_MAC IntendedInterfaceAddress={}; UINT8 GroupCapability=0; } ResponseParams;
        WDI_P2P_GROUP_ID GroupID;
    } GONegotiationResponseInfo;
    struct {
        struct { bool GroupID_IsPresent=false; } Optional;
        struct { UINT8 StatusCode=0,GroupCapability=0; } ConfirmationParams;
        WDI_P2P_GROUP_ID GroupID;
    } GONegotiationConfirmationInfo;
    struct {
        struct { bool GroupBSSID_IsPresent=false,OperatingChannel_IsPresent=false; } Optional;
        struct { UINT8 StatusCode=0; UINT16 GOConfigTimeout=0,ClientConfigTimeout=0; } ResponseParams;
        WDI_MAC GroupBSSID={};
        WDI_P2P_CHANNEL OperatingChannel;
    } InvitationResponseInfo;
    struct {
        struct { bool ServiceAttributes_IsPresent=false; } Optional;
    } ProvisionDiscoveryResponseInfo;
    WDI_INCOMING_P2P_ACTION_FRAME_INFO PrecedingFrameInformation;
    BYTES VendorIEs;
};
struct WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED_PARAMETERS { WDI_INCOMING_P2P_ACTION_FRAME_INFO FrameInfo; };
struct WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE_PARAMETERS {
    struct { struct { WDI_MAC PeerDeviceAddress={}; UINT8 DialogToken=0; } FrameParameters; BYTES FrameIEs; } SendActionFrameResult;
};
struct WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE_PARAMETERS {
    struct { struct { WDI_MAC PeerDeviceAddress={}; UINT8 DialogToken=0; } FrameParameters; BYTES FrameIEs; } SendActionFrameResult;
};
struct WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL_PARAMETERS {
    WDI_P2P_CHANNEL Channel;
    WDI_P2P_CHANNEL_INDICATE_REASON IndicateReason={};
    struct { WDI_BAND_ID BandID={}; UINT8 IsPCPinPBSS=0; } APBandInformation;
};
struct WDI_SET_P2P_LISTEN_STATE_PARAMETERS {
    struct { bool ListenChannel_IsPresent=false; } Optional;
    WDI_P2P_LISTEN_STATE ListenState=WDI_P2P_LISTEN_STATE_OFF;
    WDI_P2P_CHANNEL ListenChannel;
    WDI_P2P_LISTEN_DURATION ListenDuration;
};
struct WDI_SET_ADVERTISEMENT_INFORMATION_PARAMETERS {
    struct { bool AdditionalIEs_IsPresent=false,DeviceInformation_IsPresent=false,DeviceCapability_IsPresent=false,
        GroupOwnerCapability_IsPresent=false,SecondaryDeviceTypeList_IsPresent=false; } Optional;
    struct {
        struct { bool AdditionalProbeResponseIEs_IsPresent=false,AdditionalProbeRequestDefaultIEs_IsPresent=false,
            AdditionalBeaconIEs_IsPresent=false; } Optional;
        BYTES AdditionalProbeResponseIEs,AdditionalProbeRequestDefaultIEs,AdditionalBeaconIEs;
    } AdditionalIEs;
    struct { struct { WDI_MAC DeviceAddress={}; UINT16 ConfigurationMethods=0; WDI_P2P_DEVICE_TYPE DeviceType; } DeviceInfoParameters;
        BYTES DeviceName; } DeviceInformation;
    struct { UINT8 DeviceCapabilityBitmap=0; } DeviceCapability;
    struct { UINT8 GroupCapabilityBitmap=0; } GroupOwnerCapability;
    LIST<WDI_P2P_DEVICE_TYPE> SecondaryDeviceTypeList;
};
struct WDI_TASK_CHANGE_OPERATION_MODE_PARAMETERS { UINT32 OperationMode=0; };
struct WDI_TASK_ABORT_PARAMETERS { struct { ULONG OriginalTaskOID; UINT32 OriginalTransactionId; } CancelParameters; };
struct WDI_SET_RADIO_STATE_PARAMETERS { UINT8 SoftwareRadioState; };
struct WDI_TASK_DOT11_RESET_PARAMETERS { int Unused; };
struct WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS { int Unused; };
struct WDI_INDICATION_RADIO_STATUS_PARAMETERS { struct { UINT8 HardwareState,SoftwareState; } RadioState; };
struct WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS {
    struct { int DeviceDescriptor_IsPresent=0; } Optional;
    struct ENTRY {
        struct { int BeaconFrame_IsPresent=0,ProbeResponseFrame_IsPresent=0; } Optional;
        WDI_MAC BSSID;
        BYTES BeaconFrame,ProbeResponseFrame;
        struct { LONG RSSI; UINT32 LinkQuality; } SignalInfo;
        WDI_CHANNEL ChannelInfo;
    };
    ARRAY<ENTRY> DeviceDescriptor;
};
struct WDI_ASSOCIATION {
    struct { int AssociationRequestFrame_IsPresent=0,AssociationResponseFrame_IsPresent=0,
        BeaconProbeResponse_IsPresent=0,AuthenticationResponseFrame_IsPresent=0; } Optional;
    WDI_MAC BSSID;
    struct {
        WDI_ASSOC_STATUS AssociationStatus;
        UINT32 StatusCode;
        UINT8 ReAssociation;
        WDI_AUTH_ALGO AuthAlgorithm;
        WDI_CIPHER_ALGO UnicastCipherAlgorithm,MulticastDataCipherAlgorithm,MulticastMgmtCipherAlgorithm;
        UINT8 PortAuthorized,WMMQoSEnabled;
        WDI_DS_INFO DSInfo;
        WDI_BAND_ID BandID;
        UINT32 IHVAssociationStatus;
    } AssociationResultParameters;
    BYTES AssociationRequestFrame,AssociationResponseFrame,BeaconProbeResponse,AuthenticationResponseFrame;
    LIST<WDI_PHY_TYPE> ActivePhyTypeList;
};
// A group of our own.
struct WDI_AP_BAND_CHANNEL_LIST_CONTAINER {
    struct { bool ChannelList_IsPresent=false; } Optional;
    WDI_BAND_ID BandID=WDI_BAND_ID_2400;
    LIST<UINT32> ChannelList;
};
struct WDI_TASK_START_AP_PARAMETERS {
    struct { bool AdvertisedOperatingChannel_IsPresent=false,APBandChannelList_IsPresent=false; } Optional;
    BYTES DesiredSSID;
    struct { UINT32 BeaconPeriod=100,DTIMPeriod=2; UINT8 ExcludeUnencrypted=0,DataRateSupport802_11b=0,
        AcceptNonP2PClients=0,MustUseSpecifiedChannels=0,PreferOverStation=0; } StaticParameters;
    LIST<WDI_AUTH_ALGO> AuthenticationAlgorithms;
    LIST<WDI_CIPHER_ALGO> MulticastCipherAlgorithms,UnicastCipherAlgorithms;
    WDI_P2P_CHANNEL AdvertisedOperatingChannel;
    LIST<WDI_AP_BAND_CHANNEL_LIST_CONTAINER> APBandChannelList;
};
struct WDI_INCOMING_ASSOCIATION_REQUEST_INFO_CONTAINER {
    struct { bool AssocRequestDeviceContext_IsPresent=false; } Optional;
    struct { WDI_MAC PeerMacAddress={}; UINT8 IsReassociationRequest=0; } AssocRequestParams;
    BYTES AssocRequestFrame,AssocRequestDeviceContext;
};
struct WDI_INDICATION_AP_ASSOCIATION_REQUEST_PARAMETERS { WDI_INCOMING_ASSOCIATION_REQUEST_INFO_CONTAINER IncomingRequestInfo; };
struct WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS {
    struct { bool VendorIEs_IsPresent=false,WFDAssociationStatus_IsPresent=false; } Optional;
    struct { UINT8 AcceptRequest=0; UINT16 ReasonCode=0; } AssocResponseParameters;
    BYTES VendorIEs;
    WDI_INCOMING_ASSOCIATION_REQUEST_INFO_CONTAINER IncomingRequestInfo;
};
struct WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE_PARAMETERS {
    struct {
        WDI_MAC PeerMACAddress={};
        UINT8 IsReassociationRequest=0,IsReAssociationResponse=0;
        WDI_AUTH_ALGO AuthAlgorithm={};
        WDI_CIPHER_ALGO UnicastCipherAlgorithm={},MulticastCipherAlgorithm={};
    } AssocResponseResult;
    BYTES AssocResponseFrame,BeaconIEs;
    LIST<WDI_PHY_TYPE> ActivePhyList;
};
struct WDI_INDICATION_STOP_AP_PARAMETERS { UINT32 Reason=0; };
struct WDI_INDICATION_ASSOCIATION_RESULT_LIST { ARRAY<WDI_ASSOCIATION> AssociationResults; };
struct WDI_LINK_INFO_CONTAINER {
    UINT8 LinkID;
    WDI_MAC LocalLinkMACAddress,PeerLinkMACAddress;
    UINT32 ChannelNumber;
    WDI_BAND_ID BandId;
    LONG RSSI;
    UINT32 Bandwidth;
};
struct WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS {
    struct { WDI_MAC PeerMACAddress; UINT32 TxLinkSpeed,RxLinkSpeed; UINT8 LinkQuality; } LinkStateChangeParameters;
    LIST<WDI_LINK_INFO_CONTAINER> LinkInfo;
};
struct WDI_INDICATION_DISASSOCIATION_PARAMETERS {
    struct { int DeauthFrame_IsPresent=0; } Optional;
    struct { WDI_MAC MacAddress; UINT32 DisassociationWABIReason; } DisconnectIndicationParameters;
    BYTES DeauthFrame;
};
struct WDI_INDICATION_ROAMING_NEEDED_PARAMETERS { WDI_ASSOC_STATUS RoamingReason=WDI_ASSOC_STATUS_SUCCESS; };
struct WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS {
    struct { int SAECommitFrame_IsPresent=0,SAEConfirmFrame_IsPresent=0,SAEStatus_IsPresent=0; } Optional;
    WDI_MAC BssId;
    WDI_SAE_INDICATION_TYPE SAEIndicationType;
    BYTES SAECommitFrame,SAEConfirmFrame;
    WDI_SAE_STATUS SAEStatus=WDI_SAE_STATUS_SUCCESS;
};
struct WDI_SET_SAE_AUTH_PARAMS_COMMAND {
    struct { bool SAECommitParams_IsPresent=false,SAEConfirmParams_IsPresent=false,SAEStatus_IsPresent=false; } Optional;
    WDI_MAC BssId={};
    WDI_SAE_REQUEST_TYPE SAERequestType=WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS;
    struct {
        struct { bool Scalar_IsPresent=false,Element_IsPresent=false,AntiCloggingToken_IsPresent=false,
            RejectedGroups_IsPresent=false; } Optional;
        UINT16 FiniteCyclicGroup=0;
        BYTES Scalar,Element,AntiCloggingToken,RejectedGroups;
        UINT16 StatusCode=0;
    } SAECommitParams;
    struct { UINT16 SendConfirm=0; BYTES Confirm; } SAEConfirmParams;
    WDI_SAE_STATUS SAEStatus=WDI_SAE_STATUS_SUCCESS;
};
struct WDI_MAC_STATISTICS_CONTAINER {
    WDI_MAC MACAddress;
    UINT64 TransmittedFrameCount,ReceivedFrameCount,WEPExcludedCount,CCMPReplays,CCMPDecryptErrors,
        DecryptSuccessCount,DecryptFailureCount;
};
struct WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN_PARAMETERS { UINT8 NextDialogToken=0; };
struct WDI_PHY_STATISTICS_CONTAINER {
    WDI_PHY_TYPE PhyType;
    UINT64 TransmittedFrameCount,FailedCount,ReceivedFrameCount,FrameDuplicateCount,FCSErrorCount;
};
struct WDI_GET_STATISTICS_PARAMETERS {
    ARRAY<WDI_MAC_STATISTICS_CONTAINER> PeerMACStatistics;
    ARRAY<WDI_PHY_STATISTICS_CONTAINER> PhyStatistics;
};

struct FAKE_REQUEST;
using WIFIREQUEST=FAKE_REQUEST *;
USHORT WifiRequestGetMessageId(WIFIREQUEST);
PVOID WifiRequestGetInOutBuffer(WIFIREQUEST,UINT *,UINT *);
void WifiRequestComplete(WIFIREQUEST,NTSTATUS,UINT);
void WifiDeviceReceiveIndication(WDFDEVICE,USHORT,WDFMEMORY);
#define PARSER(name,type) NDIS_STATUS Parse##name##ToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,type *); \
    static inline void CleanupParsed##name##ToIhv(type *) {}
PARSER(WdiTaskScan,WDI_SCAN_PARAMETERS)
PARSER(WdiAbortTask,WDI_TASK_ABORT_PARAMETERS)
PARSER(WdiTaskSetRadioState,WDI_SET_RADIO_STATE_PARAMETERS)
PARSER(WdiTaskDot11Reset,WDI_TASK_DOT11_RESET_PARAMETERS)
PARSER(WdiSetAdapterConfiguration,WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS)
PARSER(WdiTaskConnect,WDI_TASK_CONNECT_PARAMETERS)
PARSER(WdiTaskRoam,WDI_TASK_ROAM_PARAMETERS)
PARSER(WdiTaskDisconnect,WDI_TASK_DISCONNECT_PARAMETERS)
PARSER(WdiSetAddCipherKeys,WDI_SET_ADD_CIPHER_KEYS_PARAMETERS)
PARSER(WdiSetDeleteCipherKeys,WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS)
PARSER(WdiSetSaeAuthParams,WDI_SET_SAE_AUTH_PARAMS_COMMAND)
PARSER(WdiTaskP2pDiscover,WDI_TASK_P2P_DISCOVER_PARAMETERS)
PARSER(WdiTaskP2pSendRequestActionFrame,WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME_PARAMETERS)
PARSER(WdiTaskP2pSendResponseActionFrame,WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS)
PARSER(WdiSetP2pListenState,WDI_SET_P2P_LISTEN_STATE_PARAMETERS)
PARSER(WdiSetAdvertisementInformation,WDI_SET_ADVERTISEMENT_INFORMATION_PARAMETERS)
PARSER(WdiTaskChangeOperationMode,WDI_TASK_CHANGE_OPERATION_MODE_PARAMETERS)
PARSER(WdiTaskStartAp,WDI_TASK_START_AP_PARAMETERS)
PARSER(WdiTaskSendApAssociationResponse,WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS)
#define GENERATOR(name,type) NDIS_STATUS Generate##name##FromIhv(type *,ULONG,TLV_CONTEXT *,ULONG *,UINT8 **);
GENERATOR(WdiIndicationRadioStatus,WDI_INDICATION_RADIO_STATUS_PARAMETERS)
GENERATOR(WdiIndicationBssEntryList,WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS)
GENERATOR(WdiIndicationAssociationResult,WDI_INDICATION_ASSOCIATION_RESULT_LIST)
GENERATOR(WdiIndicationLinkStateChange,WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS)
GENERATOR(WdiIndicationDisassociation,WDI_INDICATION_DISASSOCIATION_PARAMETERS)
GENERATOR(WdiIndicationRoamingNeeded,WDI_INDICATION_ROAMING_NEEDED_PARAMETERS)
GENERATOR(WdiIndicationSaeAuthParamsNeeded,WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS)
GENERATOR(WdiGetStatistics,WDI_GET_STATISTICS_PARAMETERS)
GENERATOR(WdiGetNextActionFrameDialogToken,WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN_PARAMETERS)
GENERATOR(WdiIndicationP2pActionFrameReceived,WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED_PARAMETERS)
GENERATOR(WdiIndicationP2pSendRequestActionFrameComplete,WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE_PARAMETERS)
GENERATOR(WdiIndicationP2pSendResponseActionFrameComplete,WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE_PARAMETERS)
GENERATOR(WdiIndicationP2pGroupOperatingChannel,WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL_PARAMETERS)
GENERATOR(WdiIndicationApAssociationRequestReceived,WDI_INDICATION_AP_ASSOCIATION_REQUEST_PARAMETERS)
GENERATOR(WdiIndicationSendApAssociationResponseComplete,WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE_PARAMETERS)
GENERATOR(WdiIndicationStopAp,WDI_INDICATION_STOP_AP_PARAMETERS)
void FreeGenerated(UINT8 *);

/* ---- framework ---- */

struct NETADAPTER_INIT;
struct FAKE_ADAPTER;
struct FAKE_QUEUE;
using NETADAPTER=FAKE_ADAPTER *;
using NETPACKETQUEUE=FAKE_QUEUE *;
using EVT_WIFI_DEVICE_SEND_COMMAND=VOID(WDFDEVICE,WIFIREQUEST);
using EVT_WIFI_DEVICE_CREATE_ADAPTER=NTSTATUS(WDFDEVICE,NETADAPTER_INIT *);
struct WIFIDIRECT_DEVICE_INIT;
struct FAKE_DIRECT;
using WIFIDIRECTDEVICE=FAKE_DIRECT *;
using EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE=NTSTATUS(WDFDEVICE,WIFIDIRECT_DEVICE_INIT *);
NTSTATUS WifiDirectDeviceCreate(WIFIDIRECT_DEVICE_INIT *,WDF_OBJECT_ATTRIBUTES *,WIFIDIRECTDEVICE *);
#define WifiDirectDeviceInitialize(d) ((void)(d),STATUS_SUCCESS)
#define WifiDirectDeviceGetPortId(d) ((void)(d),2)
// The context is the first member of every object that has one.
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type,name) static inline type *name(WDFDEVICE d) { return (type *)d; }
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a,type) \
    do { WDF_OBJECT_ATTRIBUTES_INIT(a); static_assert(sizeof(type)<=256); } while(0)
enum { WdfDeviceFailedNoRestart };
void WdfDeviceSetFailed(WDFDEVICE,int);

using KSTART_ROUTINE=VOID(PVOID);
struct OBJECT_ATTRIBUTES {};
#define InitializeObjectAttributes(a,b,c,d,e) ((void)(a))
static void *const threadType=nullptr;
#define PsThreadType (&threadType)
NTSTATUS PsCreateSystemThread(HANDLE *,int,OBJECT_ATTRIBUTES *,void *,void *,KSTART_ROUTINE *,PVOID);
// The last call of a thread; a wait for the thread ends here.
void PsTerminateSystemThread(NTSTATUS);
#define ObReferenceObjectByHandle(h,a,t,m,o,i) ((void)(t),*(o)=(h),STATUS_SUCCESS)
#define ZwClose(h) ((void)(h))
void ObDereferenceObject(PVOID);

/* ---- NetAdapterCx: rings ---- */

enum { NetRingTypePacket, NetRingTypeFragment };
enum { NetPacketLayer2TypeIeee80211=4 };
struct NET_PACKET {
    UINT32 FragmentIndex;
    UINT16 FragmentCount;
    struct { UINT8 Layer2Type,Layer2HeaderLength; } Layout;
    UINT8 Ignore;
};
struct NET_FRAGMENT { UINT64 ValidLength,Capacity,Offset; };
struct NET_RING { UINT32 BeginIndex,NextIndex,EndIndex,NumberOfElements; void *Elements; };
struct NET_RING_COLLECTION { NET_RING *Rings[2]; };
static inline UINT32 NetRingAdvanceIndex(const NET_RING *r,UINT32 i,UINT32 n) { return (i+n)%r->NumberOfElements; }
static inline UINT32 NetRingIncrementIndex(const NET_RING *r,UINT32 i) { return NetRingAdvanceIndex(r,i,1); }
static inline NET_PACKET *NetRingGetPacketAtIndex(const NET_RING *r,UINT32 i)
{
    assert(i<r->NumberOfElements);
    return (NET_PACKET *)r->Elements+i;
}
static inline NET_FRAGMENT *NetRingGetFragmentAtIndex(const NET_RING *r,UINT32 i)
{
    assert(i<r->NumberOfElements);
    return (NET_FRAGMENT *)r->Elements+i;
}
struct NET_FRAGMENT_VIRTUAL_ADDRESS { void *VirtualAddress; };
struct NET_PACKET_IEEE8021Q { UINT8 PriorityCodePoint; };
struct NET_EXTENSION { bool Enabled; void *Data; };
static inline NET_FRAGMENT_VIRTUAL_ADDRESS *NetExtensionGetFragmentVirtualAddress(const NET_EXTENSION *e,UINT32 i)
{
    return (NET_FRAGMENT_VIRTUAL_ADDRESS *)e->Data+i;
}
static inline NET_PACKET_IEEE8021Q *NetExtensionGetPacketIeee8021Q(const NET_EXTENSION *e,UINT32 i)
{
    return (NET_PACKET_IEEE8021Q *)e->Data+i;
}
enum { NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME=1, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1=1,
    NET_PACKET_EXTENSION_IEEE8021Q_NAME=2, NET_PACKET_EXTENSION_IEEE8021Q_VERSION_1=1 };
enum { NetExtensionTypePacket, NetExtensionTypeFragment };
struct NET_EXTENSION_QUERY { int Name; };
#define NET_EXTENSION_QUERY_INIT(q,name,version,type) ((void)(version),(void)(type),(q)->Name=(name))

/* ---- NetAdapterCx: objects ---- */

using EVT_PACKET_QUEUE_ADVANCE=VOID(NETPACKETQUEUE);
using EVT_PACKET_QUEUE_CANCEL=VOID(NETPACKETQUEUE);
using EVT_PACKET_QUEUE_START=VOID(NETPACKETQUEUE);
using EVT_PACKET_QUEUE_STOP=VOID(NETPACKETQUEUE);
using EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED=VOID(NETPACKETQUEUE,BOOLEAN);
struct NET_PACKET_QUEUE_CONFIG {
    EVT_PACKET_QUEUE_ADVANCE *Advance;
    EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED *Notify;
    EVT_PACKET_QUEUE_CANCEL *Cancel;
    EVT_PACKET_QUEUE_START *EvtStart;
    EVT_PACKET_QUEUE_STOP *EvtStop;
};
#define NET_PACKET_QUEUE_CONFIG_INIT(c,a,n,x) (*(c)={a,n,x,nullptr,nullptr})
struct NETTXQUEUE_INIT { FAKE_ADAPTER *Adapter; FAKE_QUEUE *Queue; };
struct NET_EUI48_ADDRESS { UINT8 Address[6]; };
struct WIFI_ADAPTER_TX_DEMUX { size_t Peers; };
#define WIFI_ADAPTER_TX_PEER_ADDRESS_DEMUX_INIT(d,n) ((d)->Peers=(n))
void WifiAdapterInitAddTxDemux(NETADAPTER_INIT *,WIFI_ADAPTER_TX_DEMUX *);
void WifiAdapterAddPeer(NETADAPTER,const NET_EUI48_ADDRESS *);
void WifiAdapterRemovePeer(NETADAPTER,const NET_EUI48_ADDRESS *);
#define WdfObjectReference(o) ((void)(o))
#define WdfObjectDereference(o) ((void)(o))
struct NETRXQUEUE_INIT { FAKE_ADAPTER *Adapter; };
using EVT_NET_ADAPTER_CREATE_TXQUEUE=NTSTATUS(NETADAPTER,NETTXQUEUE_INIT *);
using EVT_NET_ADAPTER_CREATE_RXQUEUE=NTSTATUS(NETADAPTER,NETRXQUEUE_INIT *);
NTSTATUS NetTxQueueCreate(NETTXQUEUE_INIT *,WDF_OBJECT_ATTRIBUTES *,NET_PACKET_QUEUE_CONFIG *,NETPACKETQUEUE *);
NTSTATUS NetRxQueueCreate(NETRXQUEUE_INIT *,WDF_OBJECT_ATTRIBUTES *,NET_PACKET_QUEUE_CONFIG *,NETPACKETQUEUE *);
const NET_RING_COLLECTION *NetTxQueueGetRingCollection(NETPACKETQUEUE);
#define NetRxQueueGetRingCollection NetTxQueueGetRingCollection
void NetTxQueueGetExtension(NETPACKETQUEUE,NET_EXTENSION_QUERY *,NET_EXTENSION *);
#define NetRxQueueGetExtension NetTxQueueGetExtension
void NetTxQueueNotifyMoreCompletedPacketsAvailable(NETPACKETQUEUE);
void NetRxQueueNotifyMoreReceivedPacketsAvailable(NETPACKETQUEUE);

struct NET_ADAPTER_DATAPATH_CALLBACKS { EVT_NET_ADAPTER_CREATE_TXQUEUE *Tx; EVT_NET_ADAPTER_CREATE_RXQUEUE *Rx; };
#define NET_ADAPTER_DATAPATH_CALLBACKS_INIT(c,t,r) (*(c)={t,r})
void NetAdapterInitSetDatapathCallbacks(NETADAPTER_INIT *,NET_ADAPTER_DATAPATH_CALLBACKS *);
enum WIFI_ADAPTER_TYPE { WIFI_ADAPTER_EXTENSIBLE_STATION, WIFI_ADAPTER_WIFI_DIRECT_ROLE };
WIFI_ADAPTER_TYPE WifiAdapterInitGetType(NETADAPTER_INIT *);
NTSTATUS NetAdapterCreate(NETADAPTER_INIT *,WDF_OBJECT_ATTRIBUTES *,NETADAPTER *);
#define WifiAdapterInitialize(a) ((void)(a),STATUS_SUCCESS)
#define NetAdapterStart(a) ((void)(a),STATUS_SUCCESS)
ULONG WifiAdapterGetPortId(NETADAPTER); // 1: the station, 3: the client of a group
struct NET_ADAPTER_LINK_LAYER_CAPABILITIES { ULONG64 Speed; };
struct NET_ADAPTER_TX_CAPABILITIES { size_t MaximumNumberOfFragments,MaximumNumberOfQueues; };
struct NET_ADAPTER_RX_CAPABILITIES { size_t Size; };
using NETRECEIVEFILTER=void *;
using EVT_NET_ADAPTER_SET_RECEIVE_FILTER=VOID(NETADAPTER,NETRECEIVEFILTER);
struct NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES { int SupportedPacketFilters; size_t MaximumMulticastAddresses; };
struct NET_ADAPTER_LINK_LAYER_ADDRESS { const UCHAR *Address; };
enum { NetPacketFilterFlagDirected=1, NetPacketFilterFlagMulticast=2, NetPacketFilterFlagAllMulticast=4,
    NetPacketFilterFlagBroadcast=8, NetPacketFilterFlagPromiscuous=16 };
#define NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(c,t,r) ((c)->Speed=(t))
#define NET_ADAPTER_TX_CAPABILITIES_INIT(c,n) (*(c)={(size_t)-1,(n)})
#define NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(c,s,n) ((c)->Size=(s))
#define NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(c,f) ((void)(f))
#define NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(a,n,p) ((a)->Address=(p))
#define NetAdapterSetLinkLayerCapabilities(a,c) ((void)(a),(void)(c))
#define NetAdapterSetLinkLayerMtuSize(a,n) ((void)(a))
struct NET_ADAPTER_WAKE_MAGIC_PACKET_CAPABILITIES { BOOLEAN MagicPacket; };
#define NET_ADAPTER_WAKE_MAGIC_PACKET_CAPABILITIES_INIT(c) ((c)->MagicPacket=FALSE)
void NetAdapterWakeSetMagicPacketCapabilities(NETADAPTER,NET_ADAPTER_WAKE_MAGIC_PACKET_CAPABILITIES *);
struct NET_ADAPTER_WAKE_REASON_PACKET { BOOLEAN Magic; };
#define NET_ADAPTER_WAKE_REASON_MAGIC_PACKET_INIT(r) ((r)->Magic=TRUE)
void NetAdapterReportWakeReasonPacket(NETADAPTER,const NET_ADAPTER_WAKE_REASON_PACKET *);
struct NET_ADAPTER_WAKE_BITMAP_CAPABILITIES { BOOLEAN BitmapPattern; size_t MaximumPatternCount, MaximumPatternSize; };
#define NET_ADAPTER_WAKE_BITMAP_CAPABILITIES_INIT(c) (*(c)={})
void NetAdapterWakeSetBitmapCapabilities(NETADAPTER,NET_ADAPTER_WAKE_BITMAP_CAPABILITIES *);
struct NET_ADAPTER_POWER_OFFLOAD_ARP_CAPABILITIES { BOOLEAN ArpOffload; size_t MaximumOffloadCount; };
#define NET_ADAPTER_POWER_OFFLOAD_ARP_CAPABILITIES_INIT(c,n) (*(c)={TRUE,(n)})
void NetAdapterPowerOffloadSetArpCapabilities(NETADAPTER,const NET_ADAPTER_POWER_OFFLOAD_ARP_CAPABILITIES *);
void NetAdapterSetDataPathCapabilities(NETADAPTER,NET_ADAPTER_TX_CAPABILITIES *,NET_ADAPTER_RX_CAPABILITIES *);
#define NetAdapterSetReceiveFilterCapabilities(a,f) ((void)(f))
#define NetAdapterSetPermanentLinkLayerAddress(a,m) ((void)(m))
#define NetAdapterSetCurrentLinkLayerAddress(a,m) ((void)(m))
