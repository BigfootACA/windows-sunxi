/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * WiFiCx layer of the AIC8800 station.
 *
 * One engine thread owns the firmware connection, the station state machine
 * (core/aic_sta) and all WDI work, so none of it needs a lock. Everybody else
 * only leaves something for it and sets Wake:
 *  - the bus stream queues firmware messages and a bus failure (session.h),
 *  - WiFiCx queues WDI requests (AicSendCommand),
 *  - the PnP callbacks give one order at a time and wait for its end.
 * Callbacks of the state machines run inside its calls. They record what has
 * happened; Settle in engine.cpp draws the conclusions afterwards.
 *
 * A WDI request is completed once (M3). An accepted task gets one completion
 * indication (M4) after that; a refused one gets none.
 *
 * What Windows expects here was taken from the behaviour that the rtw89-win
 * project (BSD-3-Clause) has published and verified on hardware.
 */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <wificx.h>
#include "data.h"
#include "elements.h"
#include "session.h"
#include "bss_list.h"
#include "trace.h"
#include "../core/aic_ap.h"
#include "../core/aic_sta.h"
#include "../core/aic_share.h"
#include "../firmware.h"
#include "../bus/sdio_kmdf.h"
#include <TlvGeneratorParser.hpp>

#ifndef NDIS_STATUS_REQUEST_ABORTED
#define NDIS_STATUS_REQUEST_ABORTED ((NDIS_STATUS)0xC001000CL)
#endif

enum {
    AIC_WDI_REQUESTS = 32,
    AIC_CANDIDATES = 4,
    AIC_BODY_MAX = 2304, // of a beacon or probe response
    AIC_KEY_SIZE = 16,
    AIC_KEY_SLOTS = 7,
    AIC_KEY_REQUESTS = 4,
    // Association request: capabilities, listen interval. Response:
    // capabilities, status, association ID.
    AIC_REQUEST_FIXED = 4,
    AIC_RESPONSE_FIXED = 6
};

// Beside AIC_WITHOUT_* in the registry value RadioLimits.
enum : ULONG { AIC_LIMIT_WIDTH = 4 };
// What the station offers; the registry value Security.
enum AIC_SECURITY : ULONG {
    AicSecurityWpa2,    // WPA2-Personal
    AicSecurityPmf,     // also with protected management frames
    AicSecurityWpa3     // and WPA3-Personal
};
// The clients of Share.
enum : unsigned { AicClientStation, AicClientGroup, AicClientDirect, AicClientOwner, AicClientStandby };
// Suspended: the firmware runs on, but nothing can be sent or heard; see standby.cpp.
enum AIC_PHASE { AicDown, AicStarting, AicUp, AicStopping, AicDead, AicSuspended };
enum AIC_ORDER : LONG { AicOrderNone, AicOrderStart, AicOrderStop, AicOrderQuit, AicOrderArm, AicOrderSuspend };

// What the completion indication of a task has to repeat.
struct AIC_TASK {
    USHORT Id; // 0: no task
    USHORT PortId;
    UINT32 Transaction, Ihv;
};
struct AIC_SCAN_TASK {
    AIC_TASK Task;
    BOOLEAN Search; // of the Wi-Fi Direct device: Task only has its port
    BOOLEAN Own; // for the recovery; nobody else is told
    BOOLEAN Done, Aborted;
    BOOLEAN OneBss;
    UCHAR Bssid[6];
    int Result; // AIC_STA_SCAN_*
    ULONG Number, Channels, Ssids, Networks;
    ULONG Asked; // for so many of Ssids so far
    ULONG Heard; // beacons and probe responses
    ULONG Direct, Devices; // of these, with a P2P element, and from devices in no group
    BOOLEAN Find; // of a search: the find phase
    ULONGLONG Started;
    ULONG Surveys, BusyPercent, BusyFrequency;
    LONG Noise;
};
// Names that a scan may ask for. The firmware takes fewer at once; the rest is
// asked for in a second scan. nwifi.sys wants four of a device with a group owner.
enum { AIC_SCAN_NAMES = 4 };
struct AIC_SCAN_REQUEST {
    UINT16 Frequencies[AIC_SCAN_CHANNEL_MAX];
    ULONG FrequencyCount;
    aic_ssid Ssids[AIC_SCAN_NAMES];
    ULONG SsidCount;
    UCHAR Bssid[6];
    BOOLEAN OneBss;
};
struct AIC_CANDIDATE {
    UCHAR Bssid[6];
    UINT16 Frequency;
    USHORT Length;
    // How to connect: SAE or the pre-shared key, protected management frames,
    // hash to element.
    BOOLEAN Sae, Mfp, MfpRequired, H2e;
    BOOLEAN Corrected; // H2e has turned out to be wrong once
    UCHAR Delays; // how often the AP has asked to come back later
    UCHAR Body[AIC_BODY_MAX];
};
// The candidates are tried one after the other. Each attempt gets an
// association result, and the task ends with the first success.
struct AIC_CONNECT_TASK {
    AIC_TASK Task;
    BOOLEAN Done; // the running attempt has ended
    BOOLEAN Aborted, Protected;
    BOOLEAN Leaving; // WDI_TASK_ROAM: the old link has to end before the first attempt
    BOOLEAN Setup; // Wi-Fi Protected Setup, which needs no security
    WDI_CIPHER_ALGORITHM OpenCipher; // what the system calls it then
    BOOLEAN AllowPsk, AllowSae, AllowMfp, OptionalMfp;
    BOOLEAN Again; // the same candidate once more, and nobody is told
    ULONGLONG RetryAt; // the next attempt waits until then; 0: none waits
    int Outcome; // AIC_STA_CONNECTED etc.
    WDI_ASSOC_STATUS SaeStatus; // why SAE has failed; 0: it has not
    USHORT SaeCode;
    USHORT Code;
    aic_ssid Ssid;
    UCHAR Elements[AIC_IE_MAX];
    ULONG ElementsLength;
    UCHAR Vendor[AIC_IE_MAX]; // the part of them that the system wants
    ULONG VendorLength;
    ULONG Number, Count, Current;
    ULONGLONG Started;
    ULONG RequestLength, ResponseLength; // complete frame bodies
    UCHAR Request[AIC_REQUEST_FIXED+(ULONG)AIC_ASSOC_IE_MAX];
    UCHAR Response[AIC_RESPONSE_FIXED+(ULONG)AIC_ASSOC_IE_MAX];
    AIC_CANDIDATE Candidates[AIC_CANDIDATES];
};
// SAE. The system calculates, the frames go through here (sae.cpp).
struct AIC_SAE {
    enum STAGE { Idle, Asked, WaitCommit, Committed, WaitConfirm, Confirmed, WaitResult, Leaving } Stage;
    ULONGLONG At; // the end of the patience with the system or the AP
    ULONG Sends, Confirms;
    ULONG Length, EarlyLength, AnswerLength;
    UCHAR Frame[AIC_MANAGEMENT_SIZE]; // the one we send
    UCHAR Early[AIC_MANAGEMENT_SIZE]; // the AP's confirm, when it comes before ours
    UCHAR Answer[AIC_MANAGEMENT_SIZE]; // the last one of the AP
};
// SA Query: asks the AP whether an unprotected farewell was its own (pmf.cpp).
struct AIC_SA_QUERY {
    enum { MaxIds = 8 };
    ULONGLONG At, Deadline; // 0: none is running
    ULONGLONG CalmUntil;
    ULONG Count;
    USHORT Ids[MaxIds];
    USHORT Reason;
    BOOLEAN Failed;
};
enum { AIC_COUNTRY_MAX = 128 };
enum { AIC_TEST_DBM = -90 }; // what RoamTest makes of a signal
// Pairs of authentication and cipher that Protected Setup needs in our lists, although
// nothing is ever encrypted with WEP (caps.cpp): which, and in which list.
enum { AIC_PAIR_WEP = 1, AIC_PAIR_WEP40 = 2, AIC_PAIR_WEP104 = 4, AIC_PAIR_STATION = 16, AIC_PAIR_DIRECT = 32 };
struct AIC_LINK {
    BOOLEAN Up;
    BOOLEAN Told; // the system knows about it
    BOOLEAN Lost, Local; // it has ended; by us
    USHORT Reason;
    USHORT PortId;
    UINT32 Ihv;
    UCHAR Bssid[6];
    UCHAR Context, Width, Mode;
    BOOLEAN Qos, PortOpen, Mfp, Protected;
    UINT16 Frequency;
    ULONGLONG Since;
    LONG Rssi, ToldRssi;
    // kbit/s; the received one is 0 until something has come.
    ULONG Rate, ToldRate, ReceiveRate, ToldReceiveRate;
    ULONG CreditUpdates;
    ULONG AckSucceeded, AckFailed; // as the firmware last said
    BOOLEAN Sample; // the question under way is one of those under load
    // [0]: pairwise, [1..4]: group keys 0..3, [5..6]: group management keys 4
    // and 5. A key that comes twice must not be installed twice, or old frames
    // would be accepted again.
    UCHAR HasKey[AIC_KEY_SLOTS];
    UCHAR Keys[AIC_KEY_SLOTS][AIC_KEY_SIZE];
    UINT64 LastPacket[AIC_KEY_SLOTS];
    AIC_SA_QUERY Query;
    // For a better access point, see AskForRoam. 0: the signal is good enough.
    ULONGLONG WeakSince, AskAt;
    ULONG AskWait; // ms
    // The Country element of the network, for a group on its channel; length 0:
    // none, or longer than any real one.
    UCHAR Country[AIC_COUNTRY_MAX];
    ULONG CountryLength;
};
// See recovery.cpp.
struct AIC_RECOVERY {
    enum STAGE { Idle, Waiting, Checking, Restarting } Stage;
    BOOLEAN Enabled;
    PCSTR Cause; // nullptr: no suspicion
    ULONG Number, Transfers;
    ULONGLONG Started, Since, At, Deadline, CalmUntil;
    BOOLEAN Heard, Deaf, Unclear; // since Since
    BOOLEAN Counted, Restarted, LastResort;
    ULONGLONG Faults[3];
    ULONG FaultCount;
};
// When the firmware is gone, see the second half of recovery.cpp.
struct AIC_CYCLE {
    BOOLEAN Enabled;
    BOOLEAN StartFailed; // the start itself: Release has to do it
    volatile LONG Gone;  // the device has been taken away
    PCSTR Cause;         // what was seen first; nullptr: nothing
    ULONGLONG At, GiveUpAt; // 0: not due
    // For tests, see ReadSettings.
    ULONG Drops, DropAfter; // so many starts still lose a reply, after so many s
    ULONGLONG UpSince;
};
// Wake-on-WLAN, see standby.cpp and, for the settings, ReadSettings.
enum : ULONG { AIC_WAKE_ON = 1, AIC_WAKE_UNCHECKED = 4 };
struct AIC_STANDBY {
    // Written by PnP callbacks while the engine does not run.
    ULONG Mode; // AIC_WAKE_*
    ULONG Probe; // 0: no questions without Mode, 1: the wake-up message, 2: also the memory
    BOOLEAN Ready; // the framework may take the device out of D0
    PVOID Display; // the callback for the state of the display
    volatile LONG DisplayOff;
    BOOLEAN Armed; // PnP callbacks only
    UCHAR Host[4]; // ArmWifi, before its order: the address to answer ARP for, or 0
    volatile LONG Disarmed; // the system answers itself again
    BOOLEAN Back; // the engine has resumed; for the D0 entry that has ordered it

    // Engine thread only.
    enum STEP { Idle, Magic, Pointer, Known, Setting, Answer, Silence, Filter } Step; // the question asked
    USHORT Confirm; // its answer
    ULONG Address, Config; // of the word asked for, and of the settings
    ULONGLONG StepBy, OrderBy, Since;
    BOOLEAN Able; // the firmware has answered as it should
    BOOLEAN Barred; // no more tries until the device starts again
    BOOLEAN Paused;
    BOOLEAN Answering; // the firmware answers ARP
    BOOLEAN Filtered; // the receiver lets no multicast in
    BOOLEAN Held; // our reference on D0
    BOOLEAN Done; // Arm or Suspend has ended with Status
    NTSTATUS Status;
};
// A request that waits until its keys are in use. The station completes keys
// and ports in the order they were given.
struct AIC_KEY_REQUEST {
    WIFIREQUEST Request; // nullptr: free
    const WDI_MESSAGE_HEADER *Header;
    ULONG Pending;
    NTSTATUS Status;
    // Of a group we own, where they are not in order: what is pending.
    UCHAR Groups; // bit n: group key n
    BOOLEAN Pairwise;
    UCHAR Peer[6];
};
// One interface of the radio with a state machine of its own: the station, or
// the client of a Wi-Fi Direct group.
struct AIC_WIFI;
// The first queue is the only one, unless there is one for each client of a group.
enum { AIC_TRANSMIT_QUEUES = 9 };
struct AIC_TRANSMIT { NETPACKETQUEUE Queue; BOOLEAN Notify; };
struct AIC_PORT {
    AIC_WIFI *Wifi;
    unsigned Number; // of the client of Share

    // Under Lock of the device.
    NETADAPTER Adapter;
    AIC_TRANSMIT Transmit[AIC_TRANSMIT_QUEUES];
    NETPACKETQUEUE ReceiveQueue;
    BOOLEAN ReceiveNotify, TransmitKick, ReceiveKick;
    USHORT PortId;
    AIC_PATH Path;
    // Of the transmit queues of a group, for the log. Skipped: packets that the
    // system has given up, or that cannot be sent.
    struct { volatile LONG Advances, Packets, Skipped; } Queues;

    // Written by the engine thread; read by PnP callbacks while it is idle.
    aic_sta *Station; // nullptr: not in use
    aic_sta_identity Identity;

    // Engine thread only.
    BOOLEAN TimerArmed;
    ULONGLONG TimerAt;
    BOOLEAN StationStarted, StationStopped, StationFailed;
    AIC_CONNECT_TASK Connect;
    AIC_TASK Disconnect;
    AIC_LINK Link;
    AIC_KEY_REQUEST KeyRequests[AIC_KEY_REQUESTS]; // oldest first
    ULONGLONG WatchAt; // the next look at the link; 0: none
    ULONGLONG LookAt; // until then only at a busy one
    ULONGLONG ResumeAt; // sending is paused until then at most
    AIC_SAE Sae;
    USHORT QueryId;
};
// An action frame on its way.
struct AIC_DIRECT_SEND {
    AIC_TASK Task;
    BOOLEAN Done;
    int Result; // AIC_P2P_SENT etc.
    UCHAR Peer[6];
    UCHAR DialogToken;
    ULONG Length;
    ULONGLONG Started;
};
enum { AIC_DIRECT_TYPES = 4 };
// What the system has us say in frames (SetAdvertisement).
struct AIC_ADVERTISED {
    UCHAR DeviceCapability, GroupCapability;
    UINT16 ConfigMethods;
    UCHAR DeviceType[8];
    UCHAR Name[32];
    ULONG NameLength;
    UCHAR SecondaryTypes[8*AIC_DIRECT_TYPES];
    ULONG SecondaryCount;
    UCHAR Wps[AIC_P2P_IES_MAX]; // for probe responses
    ULONG WpsLength;
    UCHAR Beacon[AIC_P2P_IES_MAX]; // for the beacons of a group we own
    ULONG BeaconLength;
    UCHAR Probe[AIC_P2P_IES_MAX]; // for searches that bring nothing
    ULONG ProbeLength;
};
// Wi-Fi Direct (direct.cpp): the device, and what the client of a group needs
// beside Port[1].
struct AIC_DIRECT {
    BOOLEAN Enabled; // the registry value WifiDirect
    UCHAR Roles; // at the same time, as told to the system
    // Under Lock of the device.
    WIFIDIRECTDEVICE Device;
    USHORT PortId;

    // Written by the engine thread; read by PnP callbacks while it is idle.
    aic_p2p *Machine; // nullptr: not in use
    BOOLEAN Refused;  // the firmware has no interface for it
    UCHAR Address[6];

    volatile LONG AdapterGone; // the client's

    // Engine thread only.
    BOOLEAN Starting, Started, Failed;
    BOOLEAN TimerArmed;
    ULONGLONG TimerAt;
    ULONG Random;
    BOOLEAN Join; // an interface for the client is wanted
    BOOLEAN Owner; // the port of the group is that of its owner
    BOOLEAN ClientStopping, ClientRefused;
    AIC_TASK Mode;
    AIC_TASK Discovery;
    BOOLEAN DiscoveryDone, DiscoveryAborted;
    ULONG Searches;
    ULONG ProbesTold, LostTold; // as of the last event about a stay
    AIC_DIRECT_SEND Send;
    // The last action frame: from whom, and on which channel.
    UCHAR HeardPeer[6];
    UINT16 HeardOn;
    UCHAR PeerChannels[128]; // the list it has sent
    ULONG PeerChannelsLength; // 0: none
    UCHAR NextToken; // of a request of the system
    ULONG CycleMs, ListenMs;
    BOOLEAN Hushed; // no listening for now, whatever the system has set
    BOOLEAN Shared; // a group has the radio as well: less of it
    // What the system says about us, for each port by itself: what belongs to a
    // group must not stay with the device when the group has ended.
    AIC_ADVERTISED Own, Group;
    BOOLEAN GroupTold; // FALSE: nothing for the group yet, Own is used
    // The search under way.
    UINT16 Frequencies[AIC_SCAN_CHANNEL_MAX];
    ULONG FrequencyCount;
    aic_ssid Ssids[AIC_SCAN_SSID_MAX];
    ULONG SsidCount;
    UCHAR SearchElements[AIC_IE_MAX];
    ULONG SearchLength;
    // Lists of channels as in the elements.
    UCHAR Channels[3+3*AIC_SCAN_CHANNEL_MAX], Common[3+3*AIC_SCAN_CHANNEL_MAX];
    ULONG ChannelsLength, CommonLength;
    UCHAR Body[AIC_P2P_ACTION_MAX]; // of the frame in Send
    UCHAR Answer[AIC_P2P_IES_MAX];  // scratch
    UCHAR Scratch[AIC_DEVICE_SIZE]; // scratch
    AIC_DEVICE_FRAME Frame;         // scratch
};
// A client of the group we own, from its association request on.
struct AIC_OWNER_CLIENT {
    BOOLEAN Used;
    BOOLEAN Known; // the firmware has an entry for it, Station
    BOOLEAN Added; // the system has been asked for a queue
    BOOLEAN Opening; // the port follows
    UCHAR HasKey; // 1: in use, 2: a new one is on its way
    UCHAR Mac[6];
    UCHAR Station;
    UCHAR Key[AIC_KEY_SIZE];
    AIC_TASK Answer; // to its association request
    // After a move to another band, see CheckFollowed.
    BOOLEAN Follows; // or not: it is still to be found out
    BOOLEAN There;   // it has acknowledged something since
    BOOLEAN Losing;  // the firmware loses frames to it, and none has been acknowledged
    BOOLEAN Read;    // Acked and Failed are those of the first reading after the move
    BOOLEAN Compared; // a later one has come since the last question
    BOOLEAN Dozing;  // the firmware has said so; questions to it wait here
    UCHAR Asked, Unheard; // questions, and those that it is said not to have acknowledged
    UCHAR Sent;      // those that have gone to the firmware at once
    ULONG Acked, Failed;
    ULONGLONG AskAt; // when the next one is due, or was: one period earlier
};
struct AIC_OWNER_MESSAGE {
    USHORT Id;
    BOOLEAN Completion;
    AIC_TASK Whom;
    NDIS_STATUS Status;
    UINT8 *Tlv;
    ULONG Length;
};
enum { AIC_OWNER_NEWS = 48 };
// The owner of a group (owner.cpp). Engine thread only, except Machine.
struct AIC_OWNER {
    aic_ap *Machine; // nullptr: not in use
    BOOLEAN TimerArmed;
    ULONGLONG TimerAt;
    BOOLEAN Started, Stopped, Moved, Astray; // reported by the machine; Astray: not moved
    ULONGLONG ProbesAt; // when the log hears of them next, 0: never
    ULONGLONG FiguresAt; // the same for the traffic
    ULONG Figured; // the client that the firmware was asked about last
    ULONGLONG CheckAt; // when to look next for clients that have not followed, 0: nobody is looked for
    ULONG Round;       // the number of that move: answers to older questions are ignored
    BOOLEAN OldFigures; // the firmware was asked for some before it
    ULONGLONG EndingAt; // since when the end waits for clients that are sent away, 0: it does not
    UINT16 From; // the channel that a move or another start leaves
    // The firmware has seen a group start at 2.4 GHz and none end there since.
    BOOLEAN Lodged;
    BOOLEAN Ran; // this one has started in the firmware
    BOOLEAN Cut; // the end came during a move: the firmware may be on either channel
    BOOLEAN Restart; // the group ends and starts again on Next, unknown to the system
    BOOLEAN Clearing; // it has ended, and one that nobody can join follows, see Clearing()
    ULONGLONG ClearedAt; // when that one ends, 0: it has not started
    aic_ap_channel Next;
    int Status;    // of the start
    BOOLEAN Live;  // the system has heard of the start
    BOOLEAN Asked; // the system wants the end
    UCHAR Protected; // AIC_AP_OPEN, _WPA2, _TRANSITION, _WPA3
    AIC_TASK Start, Stop;
    UINT32 Ihv;
    UINT16 Followed; // the station's channel that it has tried to move to
    // While the station roams, see Waits.
    BOOLEAN Waiting;
    ULONGLONG WaitingSince, AloneUntil; // 0: it does not roam, or has its link
    BOOLEAN Barred; // the firmware wants no group on a channel that is only borrowed
    BOOLEAN Bound; // the system insists on the channels that it has named
    BOOLEAN NamedBand[2]; // 2.4 GHz, 5 GHz: all of it
    ULONG NamedCount;
    UINT16 Named[AIC_SCAN_CHANNEL_MAX]; // single channels
    UCHAR GroupStation;
    UCHAR HasGroupKey[AIC_AP_GROUP_KEYS];
    UCHAR GroupKeys[AIC_AP_GROUP_KEYS][AIC_KEY_SIZE];
    AIC_OWNER_CLIENT Clients[AIC_AP_STATIONS];
    ULONG NewsCount;
    AIC_OWNER_MESSAGE News[AIC_OWNER_NEWS]; // oldest first
};
// Who has to be quiet.
enum : UCHAR { AicQuietStation = 1, AicQuietClient = 2, AicQuietDevice = 4 };
struct AIC_WIFI {
    WDFDEVICE Device;
    AIC_USB Bus;
    AIC_SDIO *Sdio; // nullptr: the device is on USB
    AIC_USB_CHIP Chip;
    AIC_SESSION Session;
    AIC_DATA Data;
    KDPC Kick;
    TLV_CONTEXT Tlv;

    PVOID Thread;
    KEVENT Wake;
    volatile LONG Order;
    KEVENT OrderDone;
    NTSTATUS OrderStatus;

    // Under Lock.
    KSPIN_LOCK Lock;
    BOOLEAN Accept;
    WIFIREQUEST Requests[AIC_WDI_REQUESTS];
    ULONG RequestHead, RequestCount;

    // The station's comes first: w->Port->Link is its link.
    AIC_PORT Port[AIC_PATHS];
    AIC_DIRECT Direct;
    AIC_OWNER Owner;

    // Written by the engine thread; read by PnP callbacks while it is idle.
    AIC_PHASE Phase;
    AIC_SECURITY Security;
    BOOLEAN OptionalPmf; // protected management frames also where the AP does not insist
    UCHAR Modes; // AIC_MODE_*: what the station offers
    ULONG RadioLimits; // AIC_WITHOUT_*, AIC_LIMIT_WIDTH: what it keeps back
    ULONG RoamTest; // s, 0: off; see ReadSettings
    BOOLEAN Coexistence; // tell the firmware that Bluetooth is in use
    BOOLEAN PlainHotspot; // a hotspot is an ordinary AP to the firmware, not a group owner
    BOOLEAN GroupLinkState, PeerQueues; // see ReadSettings
    BOOLEAN GroupBandMove; // the same
    ULONG GroupOnLink; // the same
    ULONG GroupClearMs; // the same
    ULONG GroupRoamMs; // the same
    ULONG GroupListenMs; // the same
    ULONG SetupPairs; // AIC_PAIR_*
    BOOLEAN DirectSae; // see ReadSettings
    aic_share Share; // between the state machines and the bus
    aic_channel Channels[AIC_SCAN_CHANNEL_MAX];
    size_t ChannelCount;

    // Engine thread only.
    AIC_ORDER Active;
    BOOLEAN Quitting;
    ULONGLONG OrderDeadline;
    BOOLEAN RadioOn;
    BOOLEAN StopSent; // to the station, which is the last to stop
    AIC_SCAN_TASK Scan;
    AIC_SCAN_REQUEST ScanRequest; // of the task in Scan
    struct {
        AIC_TASK Task;
        AIC_SCAN_REQUEST Request;
    } Later; // a scan that waits for the end of a search
    USHORT Command,CommandReply; // waits since CommandAt; 0: nothing waits
    ULONGLONG CommandAt;
    BOOLEAN CommandSlow;
    AIC_EAPOL Eapol; // scratch
    AIC_MANAGEMENT Management; // scratch
    AIC_TASK Quiet; // a reset or radio switch that waits for scan and link to end
    UCHAR QuietWho;
    BOOLEAN QuietRadioOn;
    ULONG ScanNumber, ConnectNumber, Messages;
    aic_bss_list Networks;
    BOOLEAN Restarting; // stop and start without an order
    AIC_RECOVERY Recovery;
    AIC_CYCLE Cycle;
    AIC_STANDBY Standby;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AIC_WIFI,WifiContext)

ULONGLONG AicMilliseconds();

/* engine.cpp */
// The session for w->Bus and w->Chip.
NTSTATUS AicOpenSession(AIC_WIFI *w);
NTSTATUS AicEngineCreate(AIC_WIFI *w);
// Start: ends when the station is ready or has failed, or runs again after Suspend. Arm and
// Suspend, see standby.cpp, may fail and then leave the station as it is. Stop and Quit always
// succeed; Quit also ends the thread.
NTSTATUS AicEngineOrder(AIC_WIFI *w,AIC_ORDER order);
EVT_WIFI_DEVICE_SEND_COMMAND AicSendCommand;
// How the bus is doing; "when" says what made us look.
VOID AicLookAtBus(AIC_WIFI *w,PCSTR when);
// Stops the station and starts it again, with a reset of the MAC.
VOID AicRestartStation(AIC_WIFI *w);

const aic_sta_ops *AicStationOperations();

/* direct.cpp */
// Memory for it, if the setting asks for Wi-Fi Direct; before the engine starts.
NTSTATUS AicDirectCreate(AIC_WIFI *w);
VOID AicDirectFree(AIC_WIFI *w);
// The device can be offered to the system.
BOOLEAN AicDirectUsable(const AIC_WIFI *w);
EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE AicCreateDirect;
BOOLEAN AicDirectPortUp(AIC_WIFI *w,USHORT number);
// The rest: engine thread. Once the station has started, the device follows;
// TRUE when that has ended, and then AicDirectBegin is due.
BOOLEAN AicDirectReady(AIC_WIFI *w);
VOID AicDirectBegin(AIC_WIFI *w);
// Stops the client and then the device; TRUE when both have stopped.
BOOLEAN AicDirectStopped(AIC_WIFI *w);
// The firmware is gone.
VOID AicDirectLost(AIC_WIFI *w);
VOID AicSettleDirect(AIC_WIFI *w,BOOLEAN failed);
BOOLEAN AicDirectDispatch(AIC_WIFI *w,USHORT id,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
BOOLEAN AicDirectAbort(AIC_WIFI *w,ULONG id,UINT32 transaction);
// Ends searches and frames. reset: also what the system has set.
VOID AicDirectQuiet(AIC_WIFI *w,BOOLEAN reset);
BOOLEAN AicDirectIdle(const AIC_WIFI *w);
// The radio has been switched.
VOID AicDirectRadio(AIC_WIFI *w);
// How long the Wi-Fi Direct device has asked for on another channel; 0: it has not.
ULONG AicDirectStay(const AIC_WIFI *w);
// Whether a beacon or probe response is from a Wi-Fi Direct device.
BOOLEAN AicDirectWanted(const UCHAR *frame,ULONG length);
BOOLEAN AicSetupElements(const UCHAR *elements,ULONG length);
// Adds our P2P element to those of an association request; the new length.
ULONG AicDirectAssociation(AIC_WIFI *w,UCHAR *elements,ULONG length,ULONG capacity);
VOID AicDirectJoined(AIC_PORT *port);
// The system wants to know the channel of a group.
VOID AicDirectChannel(AIC_WIFI *w,const AIC_TASK &whom,UINT16 frequency,WDI_P2P_CHANNEL_INDICATE_REASON why);
// What the beacon or the probe responses of our group have besides; the length.
ULONG AicDirectGroupElements(AIC_WIFI *w,BOOLEAN probe,UCHAR *out,ULONG capacity);

/* owner.cpp */
NTSTATUS AicOwnerCreate(AIC_WIFI *w);
VOID AicOwnerFree(AIC_WIFI *w);
UCHAR AicOwnerClients(const AIC_WIFI *w); // so many at most
// The rest: engine thread.
BOOLEAN AicOwnerStopped(const AIC_WIFI *w);
// It ends or sends a client away: the radio has to be on its channel.
BOOLEAN AicOwnerParts(const AIC_WIFI *w);
BOOLEAN AicOwnerServes(const AIC_WIFI *w); // it has a client
// asked: the system knows, or it is not there any more.
VOID AicOwnerStop(AIC_WIFI *w,BOOLEAN asked);
VOID AicOwnerForget(AIC_WIFI *w); // the port is gone
VOID AicOwnerLost(AIC_WIFI *w);   // the firmware is gone
// The channel of the station where a group may be as well; 0: none.
UINT16 AicOwnerLinkChannel(AIC_WIFI *w);
VOID AicOwnerElements(AIC_WIFI *w); // they have changed
VOID AicOwnerSent(AIC_WIFI *w,ULONG token,BOOLEAN acknowledged); // what became of a frame
// What became of a question to a client. done: the firmware has tried to send it.
VOID AicOwnerAnswered(AIC_WIFI *w,ULONG token,BOOLEAN done,BOOLEAN acknowledged);
NTSTATUS AicOwnerSetSae(AIC_WIFI *w,const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p); // about a client
VOID AicDirectAdvertise(AIC_WIFI *w); // a group of ours has begun or ended
VOID AicOwnerFrames(AIC_WIFI *w); // that have come in, or wait for a client
VOID AicSettleOwner(AIC_WIFI *w);
BOOLEAN AicOwnerDispatch(AIC_WIFI *w,USHORT id,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
BOOLEAN AicOwnerAbort(AIC_WIFI *w,ULONG id,UINT32 transaction);
NTSTATUS AicOwnerAddKey(AIC_WIFI *w,AIC_KEY_REQUEST *waiting,const WDI_SET_ADD_CIPHER_KEYS_CONTAINER &e);

/* connect.cpp, engine thread */
VOID AicTaskConnect(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
VOID AicTaskRoam(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
VOID AicTaskDisconnect(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
// RoamTest: the access point in use has to look weak by now.
BOOLEAN AicRoamTest(const AIC_WIFI *w,const UCHAR *bssid);
// Ends a connection or an attempt; TRUE when there is one.
BOOLEAN AicEndLink(AIC_PORT *port,USHORT reason);
BOOLEAN AicLinkIdle(const AIC_PORT *port);
// Tells the system what the callbacks below have recorded. failed: the station
// is gone, and whatever has not ended yet ends now.
VOID AicSettleLink(AIC_PORT *port,BOOLEAN failed);
VOID AicWatchLink(AIC_PORT *port);
VOID AicConnectDone(AIC_PORT *port,const aic_sta_connect_report *report);
VOID AicDisconnected(AIC_PORT *port,USHORT reason,BOOLEAN local);
VOID AicStationInfo(AIC_PORT *port,const aic_station_info *info);
VOID AicLinkEvent(AIC_PORT *port,const aic_link_event *event);
VOID AicGetStatistics(AIC_PORT *port,WIFIREQUEST request,WDI_MESSAGE_HEADER *header,UINT capacity);

/* security.cpp, engine thread */
VOID AicAddKeys(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
VOID AicDeleteKeys(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
VOID AicKeyDone(AIC_PORT *port,UCHAR index,BOOLEAN pairwise,BOOLEAN ok);
VOID AicPortDone(AIC_PORT *port,BOOLEAN open,BOOLEAN ok);
// Completes the requests whose keys are in use; all of them after a failure.
VOID AicSettleKeys(AIC_PORT *port,BOOLEAN failed);

/* sae.cpp, engine thread */
// The firmware waits for the result of SAE.
VOID AicSaeAsked(AIC_PORT *port,const aic_external_auth *asked);
VOID AicSettleSae(AIC_PORT *port);
VOID AicSaeFrame(AIC_PORT *port,const AIC_MANAGEMENT *frame);
VOID AicSetSae(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
VOID AicWatchSae(AIC_PORT *port);
VOID AicSaeEnd(AIC_PORT *port);
// Also for the owner of a group. The first bytes of a body are the algorithm number.
// nullptr: the system has refused it. Whoever gets one frees it.
UINT8 *AicSaeMessage(AIC_WIFI *w,const UCHAR *peer,WDI_SAE_INDICATION_TYPE type,const UCHAR *frame,ULONG length,
    WDI_SAE_STATUS status,ULONG *size);
// A commit, confirm or refusal from what the system gives. 0: something is missing.
size_t AicSaeBody(const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p,UCHAR *out,size_t capacity);
// The status code of 802.11 for a refusal by the system. Its own numbers are no such codes:
// 35, a wrong password, is about bandwidth on the air.
USHORT AicSaeRefusal(const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p);

/* pmf.cpp, engine thread */
VOID AicManagementFrame(AIC_PORT *port,const AIC_MANAGEMENT *frame);
VOID AicWatchQuery(AIC_PORT *port);

/* caps.cpp */
NTSTATUS AicReportCapabilities(AIC_WIFI *w);

/* adapter.cpp */
EVT_WIFI_DEVICE_CREATE_ADAPTER AicCreateAdapter;
BOOLEAN AicPortUp(AIC_PORT *port,USHORT number);
VOID AicAdapterMagic(AIC_PORT *port);
VOID AicAdapterPeer(AIC_PORT *port,const UCHAR *mac,BOOLEAN present);
// Lock, ports, the queues' DPC; once, before anything else.
VOID AicAdapterInit(AIC_WIFI *w);

/* command.cpp, engine thread */
VOID AicDispatch(AIC_WIFI *w,WIFIREQUEST request);
VOID AicComplete(WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,NTSTATUS status,UINT written);
VOID AicIndicate(AIC_WIFI *w,USHORT id,const AIC_TASK *task,BOOLEAN completion,NDIS_STATUS status,
    const UINT8 *tlv,ULONG length);
NTSTATUS AicTlvStatus(NDIS_STATUS status);
AIC_TASK AicTaskOf(USHORT id,const WDI_MESSAGE_HEADER *header);
VOID AicFinishQuiet(AIC_WIFI *w);
BOOLEAN AicQuiet(const AIC_WIFI *w); // those who have to be are
BOOLEAN AicSameTask(const AIC_TASK *task,ULONG id,UINT32 transaction);

/* scan.cpp, engine thread */
VOID AicTaskScan(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length);
VOID AicScanEntry(AIC_WIFI *w,const aic_scan_result *entry);
VOID AicFinishScan(AIC_WIFI *w);
// One without a task. FALSE: not possible now.
BOOLEAN AicScanOwn(AIC_WIFI *w);
BOOLEAN AicScanActive(const AIC_WIFI *w);
// For the Wi-Fi Direct device, as Direct says.
BOOLEAN AicScanSearch(AIC_WIFI *w,const uint16_t *frequencies,ULONG count);
// The channels of ours in the system's list.
VOID AicTakeChannels(const AIC_WIFI *w,const ArrayOfElements<WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER> &list,
    UINT16 *frequencies,ULONG *count);

/* recovery.cpp, engine thread */
// Something that a deaf receiver would explain.
VOID AicSuspect(AIC_WIFI *w,PCSTR cause);
VOID AicRecoveryScanned(AIC_WIFI *w,const AIC_SCAN_TASK *scan);
VOID AicRecoveryConnected(AIC_WIFI *w);
VOID AicRecover(AIC_WIFI *w);
VOID AicRecoveryEnd(AIC_WIFI *w,PCSTR stage);
ULONGLONG AicRecoveryDue(const AIC_WIFI *w); // 0: nothing is due
// The firmware is gone for the reason given; the first one counts.
VOID AicLost(AIC_WIFI *w,PCSTR cause);
// The engine has given up; nobody waits for it who could be told.
VOID AicFirmwareLost(AIC_WIFI *w);
VOID AicWatchCycle(AIC_WIFI *w);
ULONGLONG AicCycleDue(const AIC_WIFI *w); // 0: nothing is due
VOID AicCycleOff(AIC_WIFI *w); // an order to stop
// After the engine has ended and before the bus is closed.
VOID AicCycleAtRelease(AIC_WIFI *w);
// For tests: this reply is to get lost.
BOOLEAN AicDropReply(AIC_WIFI *w,USHORT id);

/* driver.cpp; the rest of recovery.cpp runs without Windows */
enum { AIC_CYCLES_KEPT = 3 };
// The uptimes at the last port cycles, 0: none. They are kept until the system restarts,
// outside the memory of this driver, which ends with a cycle.
VOID AicLoadCycles(AIC_WIFI *w,ULONGLONG at[AIC_CYCLES_KEPT]);
NTSTATUS AicSaveCycles(AIC_WIFI *w,const ULONGLONG at[AIC_CYCLES_KEPT]);
NTSTATUS AicSaveDrops(AIC_WIFI *w,ULONG count);
ULONGLONG AicUptime(); // 100 ns
NTSTATUS AicCyclePort(AIC_WIFI *w);
// TRUE: the reference on D0 is taken or given back; see standby.cpp.
BOOLEAN AicHoldAwake(AIC_WIFI *w,BOOLEAN hold);

/* standby.cpp, engine thread */
// Suspended or about to be: nothing should listen on other channels.
BOOLEAN AicStandbyWanted(AIC_WIFI *w);
// The station has started.
VOID AicStandbyBegin(AIC_WIFI *w);
VOID AicStandbyReply(AIC_WIFI *w,const AIC_MESSAGE *m);
VOID AicStandbyOrder(AIC_WIFI *w); // Arm or Suspend
// The last of a round: nothing may be sent after a Suspend that has succeeded.
VOID AicStandbyWatch(AIC_WIFI *w);
ULONGLONG AicStandbyDue(const AIC_WIFI *w); // 0: nothing is due
// FALSE: the firmware is lost.
BOOLEAN AicStandbyResume(AIC_WIFI *w);
VOID AicStandbyReport(AIC_WIFI *w);
VOID AicStandbyLost(AIC_WIFI *w);
// Takes or returns the reference on D0.
VOID AicStandbyHold(AIC_WIFI *w);
