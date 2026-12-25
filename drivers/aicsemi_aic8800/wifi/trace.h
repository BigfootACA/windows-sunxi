/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "meter.h"
#include "../firmware.h"
#include "../core/aic_p2p.h"
// ETW events of the provider Aic8800Wifi. They carry identifiers, lengths and
// results; keys and the contents of 802.11 frames are never logged. Any IRQL
// up to DISPATCH_LEVEL. The host test has its own version of them.
VOID AicTraceStep(PCSTR Step, NTSTATUS Status, ULONG Value);
VOID AicTraceState(PCSTR From, PCSTR To);
// Split: aic_split_mode.
VOID AicTraceChip(PCSTR Name, const aic_device_id *Id, BOOLEAN SuperSpeed, const AIC_USB_CHIP *Chip, int Split, UCHAR StationLimit);
// Head: the first bytes of a reply during the start.
VOID AicTraceMessage(PCSTR Direction, USHORT Id, ULONG Length, NTSTATUS Status, const UCHAR *Head, ULONG HeadLength);
// Stage "begin": taken up; "end": the request is completed.
VOID AicTraceCommand(PCSTR Stage, USHORT Id, USHORT Port, UINT32 Transaction, NTSTATUS Status, ULONG Length);
VOID AicTraceIndication(USHORT Id, USHORT Port, UINT32 Transaction, NTSTATUS Status, ULONG Length);
VOID AicTraceStation(int Level, PCSTR Text, ULONG A, ULONG B);
VOID AicTraceScan(PCSTR Stage, ULONG Number, ULONG Channels, ULONG Ssids, ULONG Networks, ULONG Milliseconds, NTSTATUS Status);
// The busiest channel of a scan.
VOID AicTraceSurvey(ULONG Channels, ULONG Frequency, LONG Noise, ULONG BusyPercent);
VOID AicTraceFailure(PCSTR What, int Reason, ULONG Detail);
VOID AicTraceCounters(ULONG Messages, ULONG DataFrames, ULONG Malformed, ULONG Dropped, ULONG Unexpected);
// Outcome: AIC_STA_CONNECTED etc.; Code: the 802.11 status or reason.
VOID AicTraceConnect(PCSTR Stage, ULONG Number, ULONG Candidate, int Outcome, ULONG Code, ULONG Milliseconds);
// How a candidate is connected to.
VOID AicTraceSecurity(ULONG Number, ULONG Candidate, BOOLEAN Sae, BOOLEAN Mfp, BOOLEAN MfpRequired, BOOLEAN H2e);
// Status: of the frame from the AP, or how often ours has been sent.
VOID AicTraceSae(PCSTR Step, USHORT Group, USHORT Status, ULONG Length);
// Mode: of the link, AIC_MODE_*; the others: AIC_HE_* of the elements.
VOID AicTraceModes(ULONG Number, UCHAR Mode, UCHAR Width, unsigned Beacon, unsigned Request, unsigned Response);
VOID AicTraceKey(PCSTR Stage, BOOLEAN Pairwise, UCHAR Index, UINT64 LastPacket, NTSTATUS Status);
// Message: 1-4 of the pairwise handshake, 0 for any other. Direction "in":
// Flag tells whether it was encrypted; "sent": whether the AP acknowledged it.
VOID AicTraceEapol(PCSTR Direction, int Message, ULONG Length, BOOLEAN Flag);
// The way of a key message of ours; Host: its number in the descriptor. "submit":
// Status tells whether the bus has taken it, the rest is from the descriptor, and
// Outstanding of Limit transfers were under way with it. "usb": the transfer is over
// after Us. "confirm": the firmware tells its end, Raw is what it says. "stray": the
// same for a number that nobody waits for; Us: how many there have been.
struct AIC_KEY_FRAME_VALUES {
    ULONG Path, Host, Length, Queue, Tid, Interface, Station, Flags, Outstanding, Limit, Raw, Us;
    int Message;
    NTSTATUS Status;
    BOOLEAN PortOpen, Stopped;
};
VOID AicTraceKeyFrame(PCSTR What, const AIC_KEY_FRAME_VALUES *Values);
// Value and Other: what the text is about; a frequency, a count, a frame type.
VOID AicTraceDirect(PCSTR What, NTSTATUS Status, ULONG Value, ULONG Other);
// Wake-on-WLAN. Value and Other, in hexadecimal: what the text is about.
VOID AicTraceStandby(PCSTR What, NTSTATUS Status, ULONG Value, ULONG Other);
// One of the first frames for the station after a resume. Magic: with the bytes in the
// place that the firmware was told to look at.
struct AIC_WOKEN_VALUES {
    ULONG Left; // so many more will be told
    ULONG EtherType, Length;
    BOOLEAN ToAll, Magic;
};
VOID AicTraceWoken(const AIC_WOKEN_VALUES *Values);
// A stay of the Wi-Fi Direct device on a channel begins or is over. Probes, Lost:
// since the event before; all probe requests that the firmware has handed up, for
// whomever, and frames for the device that found no room.
VOID AicTraceStay(const aic_p2p_stay_report *Report, ULONG Probes, ULONG Lost);
// One scan of a search has ended.
struct AIC_SEARCH_VALUES {
    ULONG Number;
    BOOLEAN Find; // the find phase, on the social channels
    ULONG Channels, Milliseconds;
    ULONG Heard;    // beacons and probe responses
    ULONG Direct;   // of these, with a P2P element
    ULONG Devices;  // of these, from a device that is in no group
    ULONG Networks; // told to the system
};
VOID AicTraceSearch(const AIC_SEARCH_VALUES *Values, NTSTATUS Status);
// A request of the system to send an action frame. Why: it is refused, or "taken".
enum { // Parts: what the message had
    AIC_FRAME_NEGOTIATION=1, AIC_FRAME_CONFIRMATION=2, AIC_FRAME_INVITATION=4, AIC_FRAME_PROVISION=8,
    AIC_FRAME_ELEMENTS=16, // of the vendor
    AIC_FRAME_CONTEXT=32   // what we gave with the frame before
};
struct AIC_FRAME_VALUES {
    ULONG Type;       // WDI_P2P_ACTION_FRAME_TYPE
    ULONG Parts;
    ULONG Length;     // of the whole message
    ULONG Elements;   // bytes
    ULONG Before;     // bytes of elements of the frame before
    ULONG Attributes; // bit n: attribute n goes into the frame
    USHORT Frequency;
    UCHAR DialogToken;
    UCHAR Code;       // the status in a response or confirmation, 0: success
};
VOID AicTraceFrame(PCSTR Why, NTSTATUS Status, const AIC_FRAME_VALUES *Values);
// A frame of the system that does not leave at once, the first of them on each path.
// Path 1 is that of a group. Why: aic_tx_result.
struct AIC_KEPT_VALUES {
    ULONG Path, EtherType, Length, Clients;
    int Why;
    BOOLEAN Linked, ToAll;
};
VOID AicTraceKept(PCSTR What, const AIC_KEPT_VALUES *Values);
// A public action frame as the firmware hands it over, whoever it is for. Result:
// aic_rx_reason. Subtype: of Wi-Fi Direct, -1 for others. Status and Flags: of the
// receive descriptor.
struct AIC_ACTION_VALUES {
    ULONG Frequency, Category, Action, Token, Length, Status, Flags;
    PCSTR To;
    int Result, Subtype, Rssi;
    BOOLEAN Retry;
};
VOID AicTraceAction(const AIC_ACTION_VALUES *Values);
// A frame for a group, as the system hands it over, before anything becomes of it.
// Parsed: aic_tx_result. Known: it is for a client.
struct AIC_ENTRY_VALUES {
    ULONG Queue, Fragments, Length, EtherType;
    int Parsed;
    BOOLEAN Ignored, Linked, ToAll, Known, Dozing;
};
VOID AicTraceEntry(const AIC_ENTRY_VALUES *Values);
// The transmit queues of a group since its adapter came.
VOID AicTraceQueues(PCSTR When, ULONG Advances, ULONG Packets, ULONG Skipped);
// The whole beacon or probe response of a group, without names and addresses.
VOID AicTraceAir(PCSTR What, const UCHAR *Frame, ULONG Length);
// Probe requests that a group has heard and answered since its start.
VOID AicTraceProbes(PCSTR When, ULONG Heard, ULONG Answered);
// When the firmware lets our group owner be away from its channel; count 0: never.
VOID AicTraceAbsence(const aic_noa_update *Update);
// What our probe requests or responses have; Has: AIC_P2P_HAS_*.
VOID AicTraceElements(PCSTR What, ULONG Length, unsigned Has);
struct AIC_LINK_VALUES {
    LONG Rssi;
    ULONG TxRate; // kbit/s
    ULONG TxFailed, AckFailed, AckSucceeded, ChannelTime, ChannelBusy;
    ULONG RxRate; // kbit/s of the last frame to us, 0: unknown
    // As in aic_station_info: 4 is VHT, 5 and more are HE; width: AIC_WIDTH_*.
    UCHAR TxFormat, RxFormat, TxWidth, RxWidth;
};
VOID AicTraceLink(const AIC_LINK_VALUES *Values);
struct AIC_DATA_COUNTERS;
// Reasons: indexed by AIC_RX_*.
VOID AicTraceTraffic(const AIC_DATA_COUNTERS *Count, const ULONG *Reasons);
struct AIC_SEND_VALUES;
// The senders' side since the event before this one. The last two are from the
// firmware at the same moment: MPDUs that were acknowledged on the air or not.
// Path 1: a group, where the last two come with each client instead (AicTraceClient).
VOID AicTraceSend(ULONG Path, const AIC_SEND_VALUES *Values, ULONG AckSucceeded, ULONG AckFailed);
// Frames of a group that wait for clients (AIC_HELD_VALUES).
VOID AicTraceHeld(PCSTR When, ULONG Now, ULONG Most, ULONG Dropped, ULONG Back);
// What the firmware says about a client of our group.
VOID AicTraceClient(ULONG Station, const AIC_LINK_VALUES *Values);
// One second of the receiver under load (meter.h).
// Order: since the event before this one.
VOID AicTraceReceive(const aic_meter_values *Values,const aic_rx_order *Order);
// The AP has changed between long and short A-MPDUs (meter.h). Path: 1 is a group.
// Moved: us from the last CHANNEL_SWITCH_IND and CHANNEL_PRE_SWITCH_IND to the first row
// after the change; negative: it came later, AIC_NEVER: there was none for long.
enum : LONG { AIC_NEVER = 0x7fffffff };
VOID AicTraceRowChange(ULONG Path,const aic_meter_change *Change,const LONG Moved[2]);
// Whether the AP sends under a block ack agreement. For the other direction there
// is only a sign: the updates of the transmit credits on this link.
VOID AicTraceAggregation(const AIC_DATA_COUNTERS *Count, ULONG CreditUpdates);
// A step of the recovery (recovery.cpp). Restart: what became of the receives.
VOID AicTraceRecovery(PCSTR Stage, PCSTR Cause, ULONG Number, ULONG Milliseconds, const AIC_RECEIVE_RESTART *Restart, NTSTATUS Status);
// Command: the request that waits for its reply, or 0xffff.
VOID AicTraceBus(PCSTR When, PCSTR Verdict, USHORT Command, ULONG CommandAge, const AIC_PIPE_HEALTH *Message, const AIC_PIPE_HEALTH *Data);
