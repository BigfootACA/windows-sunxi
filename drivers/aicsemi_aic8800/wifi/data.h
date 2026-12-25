/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The data path between the bus stream and the adapter's queues, around
 * core/aic_data (transmit) and core/aic_rx (receive).
 *
 * There is one path for the station and one for a Wi-Fi Direct group, where we
 * are a client or the owner. They share the bus, the reordering and the memory.
 *
 * Lock guards everything. It is never held while a transfer is submitted or
 * the owner is told something, because either may lead back here. The engine
 * thread opens and closes the link; frames that arrive without one are only
 * counted.
 */
#pragma once
#include "../bus/aic_bus.h"
#include "../core/aic_ack.h"
#include "../core/aic_data.h"
#include "../core/aic_msg.h"
#include "../core/aic_p2p.h"
#include "../core/aic_rx.h"
#include "meter.h"

enum {
    AIC_PATHS = 2,
    AIC_READY_FRAMES = 512, // received, and not fetched by the system yet
    AIC_READY_SIZE = 2044,
    AIC_REORDER_SLOTS = 128,
    AIC_REORDER_SIZE = 8192,
    AIC_EAPOL_SLOTS = 16,
    AIC_ANSWER_SLOTS = 4, // so many of them for probe responses
    AIC_QUESTION_SLOTS = 8, // and for questions to clients, see AicDataAsk
    AIC_ETHERTYPE_QUESTION = 0x88b5, // IEEE 802 keeps it for local experiments
    AIC_EAPOL_SIZE = 512,
    AIC_EARLY_FRAMES = 4,
    AIC_EARLY_SIZE = 1024,
    AIC_MANAGEMENT_FRAMES = 8,
    AIC_MANAGEMENT_SIZE = 1024,
    AIC_DEVICE_FRAMES = 8, // for the Wi-Fi Direct device
    AIC_DEVICE_PROBES = 4, // so many of them may be probe requests
    AIC_DEVICE_SIZE = 1536,
    AIC_CLIENTS = 17, // the entries of a group we own; the first is for group frames
    AIC_HELD_OWN = 64, // for a client with a transmit queue of its own, which then waits
    AIC_HELD_FRAMES = 256, // for one that shares the queue: two full TCP windows
    AIC_HELD_ALL = 1024, // for all that share it
    AIC_SEND_TIMES = 6, // <0.25, <0.5, <1, <2, <5 ms and the rest
    // The protected management frames that we make are short: a reason or a question.
    AIC_SHIELD_BODY = 64,
    AIC_SHIELD_PLAIN = 24+AIC_SHIELD_BODY,
    AIC_SHIELD_SIZE = AIC_SHIELD_PLAIN+(int)AIC_TX_SHIELD_SIZE
};

// A part of a frame in the system's memory.
struct AIC_PIECE { const UCHAR *Data; ULONG Length; };

struct AIC_READY { ULONG Length; UCHAR Bytes[AIC_READY_SIZE]; };
struct AIC_PATH;
// A key message on its way out, until the engine has heard of its end.
struct AIC_EAPOL {
    enum STATE : UCHAR { Free, Sending, Confirmed } State;
    BOOLEAN Acknowledged;
    BOOLEAN Management; // not a key message; only holds the place
    BOOLEAN Answer; // a probe response: its end is only counted
    BOOLEAN Question; // to a client of ours, a management frame for everybody else here
    BOOLEAN Done; // the firmware has tried; otherwise it has put the frame off
    ULONG Token; // of a management frame or question whose sender waits for its end
    AIC_PATH *Path; // nullptr: a frame of the Wi-Fi Direct device
    ULONG Number, HostId, Length;
    UCHAR Bytes[AIC_EAPOL_SIZE];
};
// The type is the number of the 802.11 subtype.
enum AIC_FRAME_TYPE : UCHAR { AIC_FRAME_DISASSOCIATION=10, AIC_FRAME_AUTHENTICATION=11,
    AIC_FRAME_DEAUTHENTICATION=12, AIC_FRAME_ACTION=13 };
enum { AIC_ACTION_SA_QUERY = 8 };
// A management frame from our AP: authentication before the link; its end and
// SA Query with one.
struct AIC_MANAGEMENT {
    AIC_FRAME_TYPE Type;
    BOOLEAN Protected;
    ULONG Length;
    UCHAR Body[AIC_MANAGEMENT_SIZE];
};
// A complete management frame for the Wi-Fi Direct device or a group we own.
struct AIC_DEVICE_FRAME {
    USHORT Frequency;
    ULONG Length;
    UCHAR Bytes[AIC_DEVICE_SIZE];
};
struct AIC_DEVICE_RING {
    ULONG Head, Count, Lost;
    AIC_DEVICE_FRAME Frames[AIC_DEVICE_FRAMES];
};
// A frame for a client in power save, or behind others that have waited.
struct AIC_HELD {
    AIC_HELD *Next;
    ULONG Length;
    UCHAR Priority;
    BOOLEAN Counted; // core/aic_ap knows that it waits
    ULONG Question; // its token, 0: a frame of the system
    UCHAR Bytes[1];
};
// A client of the group that we own.
struct AIC_CLIENT {
    BOOLEAN Used, Dozing;
    UCHAR Mac[6];
    UCHAR Automatic; // its queues with automatic delivery, as in the QoS info field
    aic_tx_route Route;
    AIC_HELD *First, *Last;
    ULONG Count;
    ULONG Release[2]; // may leave now though it dozes; [1]: from those queues
    ULONG Waiting; // a queue goes on when so few frames are left, 0: none waits
    ULONGLONG HeardAt; // us, its last frame to us of whatever kind, and
    USHORT HeardKind;  // the first two bytes of that; for the log
};
// What a path has instead of its one peer when we own the group.
struct AIC_GROUP_DATA {
    AIC_CLIENT Clients[AIC_CLIENTS];
    ULONG Held;
    ULONG HeldMost, Dropped, HeldBack; // for the log
    BOOLEAN Blocked; // one of them could leave, but there is no room
    BOOLEAN Straying;
    UCHAR Stray[6]; // has sent data without being a client
    AIC_DEVICE_RING Frames;
};
struct AIC_DATA_MEMORY {
    aic_rx_peer Peers[AIC_PATHS+AIC_CLIENTS];
    aic_rx_slot Slots[AIC_REORDER_SLOTS];
    UCHAR Reorder[AIC_REORDER_SLOTS][AIC_REORDER_SIZE];
    AIC_GROUP_DATA Group;
};
struct AIC_DATA_COUNTERS {
    ULONGLONG Sent, SentBytes, Received, ReceivedBytes;
    ULONG SendRefused; // closed port, no link, or a frame that cannot be sent
    int LastRefusal;   // aic_tx_result
    ULONG SendFailed;  // the transfer failed
    ULONG Unlinked;    // received without a connection
    ULONG Overrun;     // received, but the system did not fetch in time
    ULONG Confirmed, Unacknowledged;
    // Of the data frames to us: all, those under a block ack agreement, those
    // behind another one in the same transmission, and the longest such row.
    ULONGLONG Unicast, Agreed, Aggregated;
    ULONG LongestRow;
};
// The senders' side since it was last read.
struct AIC_SEND_VALUES {
    ULONG Us; // so long is that
    ULONG Sent;
    ULONGLONG Bytes;
    // TCP acknowledgements without data that the system wanted to send, and what
    // has become of them (core/aic_ack.h).
    ULONG PureAcks, AckSeen, AckDropped, AckTaken;
    // Transfers under way each time one was added, and how often that stopped
    // the queue.
    ULONG FlowMost, FlowCount, FlowStops;
    ULONGLONG FlowSum;
    // From the submission of a transfer to its completion.
    ULONG Completed[AIC_SEND_TIMES], CompletedMostUs;
    ULONG Advances, AdvancePackets; // of the queue that had something to send
};
struct AIC_DATA;
// A transfer under way.
// At: us, 0: free. Key: the number of a key message, or 0.
struct AIC_FLIGHT { AIC_PATH *Path; ULONGLONG At; BOOLEAN Authentication; ULONG Key; };
// One link, or the attempt to get one.
struct AIC_PATH {
    AIC_DATA *Data; // nullptr: not in use
    PVOID Owner;
    AIC_READY *Ready; // a ring of AIC_READY_FRAMES
    ULONG ReadyHead, ReadyCount;
    BOOLEAN Linked, Paused;
    AIC_GROUP_DATA *Group; // nullptr: one peer, that of Route and Expected
    // How the last frame to us was modulated.
    BOOLEAN Vectored;
    UCHAR Vector[AIC_RECEIVE_VECTOR];
    aic_meter Meter;
    UCHAR Local[6];
    aic_tx_route Route;
    // The AP's first key message may overtake the end of the association on the
    // other pipe.
    BOOLEAN Expecting;
    UCHAR Expected[6];
    ULONG EarlyCount;
    struct { ULONG Length; UCHAR Bytes[AIC_EARLY_SIZE]; } Early[AIC_EARLY_FRAMES];
    ULONG ManagementHead, ManagementCount;
    AIC_MANAGEMENT Management[AIC_MANAGEMENT_FRAMES];
    AIC_DATA_COUNTERS Count;
    AIC_SEND_VALUES Sends;
    ULONG KeptTold; // frames of the system that did not leave at once
    ULONG EntryTold; // frames of the system for a group
    ULONGLONG SendsAt; // us, when they were last read
    ULONG Authentications; // frames of this kind under way
    BOOLEAN AuthenticationLost; // the last of them has not reached the device
    // Without the timer nothing is held back.
    aic_ack Acks;
    PEX_TIMER AckTimer;
    BOOLEAN AckArmed;
    ULONGLONG AckAt; // us
};
enum { AIC_DATA_SENDS = 64 }; // at most, whatever the bus allows
struct AIC_DATA {
    const AIC_BUS_LINK *Link;
    const aic_tx_layout *Layout;
    PRKEVENT Wake; // of the engine
    UCHAR StationLimit; // stations have smaller numbers than this
    // Work for the transmit or the receive queue of a path; at most
    // DISPATCH_LEVEL.
    VOID (*Kick)(PVOID owner,BOOLEAN transmit);

    KSPIN_LOCK Lock;
    AIC_DATA_MEMORY *Memory;
    AIC_PATH *Paths[AIC_PATHS];
    ULONG PathCount;
    BOOLEAN Transferring; // between the start and the end of a data transfer
    ULONGLONG TransferAt; // us, when its first frame was looked at; 0: none yet
    ULONGLONG MovedAt[2]; // us, the last messages about another channel: after and before it; 0: none
    aic_rx Receive;
    // The Wi-Fi Direct device, which has no link.
    struct {
        BOOLEAN On;
        UCHAR Local[6];
        AIC_DEVICE_RING Frames;
        ULONG Probes; // all probe requests that the firmware has handed up, for whomever
    } Device;
    aic_tx_flow Flow;
    aic_confirms Confirms;
    ULONG EapolNumber;
    UINT64 Shielded; // the number of the next frame of ours that is encrypted, see aic_tx_shield
    ULONG Strays; // confirmations for nobody since the start, or that of a group
    ULONG Woken; // so many of the next frames go to the log
    UCHAR Own[6]; // the magic packet for this address is looked for in them,
    KEVENT Magic; // and has been there
    AIC_EAPOL Eapol[AIC_EAPOL_SLOTS];
    KTIMER Timer;
    KDPC TimerDpc;
    BOOLEAN TimerArmed;
    ULONGLONG TimerAt;
    // As many as Flow allows.
    AIC_FLIGHT Flights[AIC_DATA_SENDS];
};

VOID AicDataInit(AIC_DATA *d,PRKEVENT wake,VOID (*kick)(PVOID,BOOLEAN));
// Before AicDataOpen. Frames that belong to nobody count for the first one.
VOID AicDataAddPath(AIC_DATA *d,AIC_PATH *p,PVOID owner);
// PASSIVE_LEVEL. Close leaves no timer behind; the stream has been deleted.
NTSTATUS AicDataOpen(AIC_DATA *d,const AIC_BUS_LINK *link,UCHAR stations);
// For a chip that tells its revision late; before the first link.
VOID AicDataSetStations(AIC_DATA *d,UCHAR stations);
VOID AicDataClose(AIC_DATA *d);
// PASSIVE_LEVEL, once, when it is open: up to so many TCP acknowledgements
// become one, and none waits longer than that. 0 or 1: all are sent.
VOID AicDataMergeAcks(AIC_PATH *p,ULONG every,ULONG holdUs);

/* Engine thread. */
// A connection to this AP is being made; nullptr: no more.
VOID AicDataExpect(AIC_PATH *p,const UCHAR *local,const UCHAR *bssid);
VOID AicDataLinkUp(AIC_PATH *p,UCHAR vif,const UCHAR *local,const aic_connect_result *link);
VOID AicDataLinkDown(AIC_PATH *p);
VOID AicDataLinksDown(AIC_DATA *d);
VOID AicDataSetKey(AIC_PATH *p,BOOLEAN pairwise,UCHAR index,UINT64 lastPacket);
VOID AicDataSetPort(AIC_PATH *p,BOOLEAN open);
// The radio is on another channel. Key messages still go out.
VOID AicDataPause(AIC_PATH *p,BOOLEAN paused);
// The firmware has told that the radio changes its channel (AIC_MM_CHANNEL_*); for the log.
VOID AicDataRadioMoved(AIC_DATA *d,BOOLEAN before);
// The oldest key message of any path, or management frame with a token, whose
// transmission has ended; FALSE: none.
BOOLEAN AicDataTakeEapol(AIC_DATA *d,AIC_EAPOL *eapol);
// The oldest management frame; FALSE: none.
BOOLEAN AicDataTakeManagement(AIC_PATH *p,AIC_MANAGEMENT *frame);
// To the AP of the connection or attempt. With a link it is encrypted, except authentication
// frames; so not before the keys are there. With clients of a group as well, it may get the
// key of the last one that joined (aic_ap_ops.choose_key): the AP then drops it.
BOOLEAN AicDataSendManagement(AIC_PATH *p,UCHAR vif,AIC_FRAME_TYPE type,const UCHAR *body,ULONG length);
// TRUE when no authentication frame is on its way to the device any more; the
// engine is woken when that comes true.
BOOLEAN AicDataAuthenticationLeft(AIC_PATH *p,BOOLEAN *lost);
// Takes action frames to this address and searches for Wi-Fi Direct devices;
// nullptr: no more.
VOID AicDataSetDevice(AIC_DATA *d,const UCHAR *address);
BOOLEAN AicDataTakeFrame(AIC_DATA *d,AIC_DEVICE_FRAME *frame);
// Since the device was made: probe requests received, and frames for the Wi-Fi
// Direct device that found no room.
VOID AicDataHeard(AIC_DATA *d,ULONG *probes,ULONG *lost);
BOOLEAN AicDataSendFrame(AIC_DATA *d,const aic_p2p_frame *frame);

// A group we own. Up lasts until AicDataLinkDown.
VOID AicDataGroupUp(AIC_PATH *p,const UCHAR *local);
// mac nullptr: the entry for group frames.
VOID AicDataAddClient(AIC_PATH *p,UCHAR vif,UCHAR station,const UCHAR *mac,BOOLEAN qos,UCHAR automatic,BOOLEAN dozing);
VOID AicDataRemoveClient(AIC_PATH *p,UCHAR station);
// A new pairwise key, before the first frame can come with it.
VOID AicDataClientKey(AIC_PATH *p,UCHAR station);
VOID AicDataClientPort(AIC_PATH *p,UCHAR station,BOOLEAN open);
VOID AicDataDoze(AIC_PATH *p,UCHAR station,BOOLEAN dozing);
VOID AicDataRelease(AIC_PATH *p,UCHAR station,BOOLEAN automatic,ULONG count);
// The next frame for a dozing client that has not been counted yet.
BOOLEAN AicDataCountHeld(AIC_PATH *p,UCHAR *station,UCHAR *priority);
// Sends what may leave. take: for a client that dozes, the flags of the frame.
VOID AicDataServe(AIC_PATH *p,USHORT (*take)(PVOID owner,UCHAR station,UCHAR priority));
BOOLEAN AicDataTakeGroupFrame(AIC_PATH *p,AIC_DEVICE_FRAME *frame);
BOOLEAN AicDataTakeStray(AIC_PATH *p,UCHAR *mac);
// An EAPOL frame that the client ignores: the firmware then encrypts management frames
// with its key. The end of it comes like that of a frame with a token.
BOOLEAN AicDataChooseKey(AIC_PATH *p,UCHAR vif,UCHAR station,const UCHAR *mac,ULONG token);
// robust: encrypted (after AicDataChooseKey); or signed, if it is for everybody.
BOOLEAN AicDataSendGroupFrame(AIC_PATH *p,UCHAR vif,UCHAR station,BOOLEAN noCck,BOOLEAN robust,ULONG token,
    const UCHAR *frame,ULONG length);

VOID AicDataRead(AIC_PATH *p,AIC_DATA_COUNTERS *count,ULONG reasons[AIC_RX_REASONS]);
// Whether transfers are under way.
BOOLEAN AicDataFlying(AIC_DATA *d);
// The device is back in D0: its first frames tell what may have woken it.
// The system was in standby: what do the next frames look like?
VOID AicDataAwoke(AIC_DATA *d,ULONG frames,const UCHAR *own);
// Whether enough is sent for a look at it every second.
BOOLEAN AicDataBusy(AIC_PATH *p);
// Starts again from zero.
VOID AicDataReadSends(AIC_PATH *p,AIC_SEND_VALUES *values);
// Frames that wait for clients: now and at most, thrown away, and how often a queue
// had to wait.
struct AIC_HELD_VALUES { ULONG Now, Most, Dropped, Back; };
BOOLEAN AicDataReadHeld(AIC_PATH *p,AIC_HELD_VALUES *values);
// Asks a client whether it is there: with a small data frame that every system ignores,
// and that the client's radio has to acknowledge. The answer comes from AicDataTakeEapol,
// with this token. A client that dozes gets it as it gets every other frame. FALSE: it
// could not be asked now.
BOOLEAN AicDataAsk(AIC_PATH *p,UCHAR station,ULONG token);
// Nobody waits for the answers of this client any longer.
VOID AicDataAskNoMore(AIC_PATH *p,UCHAR station);
// When a frame of the client came last, in ms before now, and its first two bytes; FALSE:
// there is no such client. Only for the log: it says nothing about where the client is.
BOOLEAN AicDataHeardLast(AIC_PATH *p,UCHAR station,ULONG *ago,USHORT *kind);
// The rate of the last frame to us on this link in kbit/s, 0: unknown.
ULONG AicDataReceiveRate(AIC_PATH *p,aic_station_info *how);

/* The stream's callbacks. */
VOID AicDataFrame(AIC_DATA *d,const UCHAR *data,ULONG length);
VOID AicDataConfirm(AIC_DATA *d,const UCHAR *body,ULONG length);
// Around the frames of a transfer on the data pipe: what is missing may be
// further back in it, so nothing is given up in between.
VOID AicDataTransferStart(AIC_DATA *d);
VOID AicDataTransferEnd(AIC_DATA *d);
VOID AicDataSent(AIC_FLIGHT *flight,NTSTATUS status);

/* The adapter's queues, one caller each. */
// FALSE: no room now; the owner is kicked when there is. A frame that cannot be
// sent at all is taken and counted.
// own: the queue is that of one client and may wait for it. full: set when it does,
// or when frames for one that is awake again have to leave first; for AicDataFull.
BOOLEAN AicDataSend(AIC_PATH *p,const AIC_PIECE *pieces,ULONG count,UCHAR priority,BOOLEAN own=FALSE,ULONG *full=nullptr);
BOOLEAN AicDataFull(AIC_PATH *p,ULONG full);
BOOLEAN AicDataCanSend(AIC_PATH *p);
// So many frames were sent at a stretch.
VOID AicDataAdvanced(AIC_PATH *p,ULONG packets);
VOID AicDataTellEntry(AIC_PATH *p,const AIC_PIECE *pieces,ULONG count,BOOLEAN ignored,ULONG queue);
// The length of the next frame, copied to the buffer; 0: none.
ULONG AicDataFetch(AIC_PATH *p,UCHAR *buffer,ULONG capacity);
BOOLEAN AicDataPending(AIC_PATH *p);
VOID AicDataFlush(AIC_PATH *p);
