/*
 * UFSHCI bring-up for sunxi_dw_ufs: controller enable, UIC commands, link
 * start-up with the DesignWare post-link steps, polled NOP OUT / query
 * requests and the HS power mode change.
 *
 * The sequence follows edk2-sunxi (UfsPassThruDxe + DwUfsPhyLib), which
 * brings the same controller up in firmware. The M-PHY configuration
 * (DwUfsMphyConfig) survives a host controller reset and is not repeated
 * here; the firmware has done it.
 *
 * All waits are bounded register polls (hardware handshakes) with
 * explicit time limits; every expiry is reported.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "sunxi_dw_ufs.h"

#define POLL_STEP_US        10
#define HCE_TIMEOUT_US      100000      /* 100 ms */
#define UIC_TIMEOUT_US      500000      /* 500 ms */
#define PWRMODE_TIMEOUT_US  1000000     /* 1 s */
#define REQUEST_TIMEOUT_US  1000000     /* 1 s */
#define DEVINIT_TIMEOUT_US  5000000     /* 5 s: JESD220 allows long fDeviceInit */
#define DRAIN_TIMEOUT_US    100000      /* 100 ms: requests left by the previous owner */
#define LINKSTARTUP_TRIES   3
#define NOP_TRIES           10

/* Wait until (reg & mask) == value. */
static BOOLEAN UfsPoll(PUFS_ADAPTER a, ULONG off, ULONG mask, ULONG value, ULONG timeoutUs)
{
    ULONG us;

    for (us = 0; us < timeoutUs; us += POLL_STEP_US) {
        if ((UfsRead(a, off) & mask) == value) {
            return TRUE;
        }
        StorPortStallExecution(POLL_STEP_US);
    }
    return (UfsRead(a, off) & mask) == value;
}

/*
 * Run one UIC command. Returns FALSE if the controller does not accept or
 * complete it; *result gets the ConfigResultCode (0 = success).
 */
static BOOLEAN UfsUic(PUFS_ADAPTER a, ULONG cmd, ULONG arg1, ULONG arg3, PULONG result, PULONG arg3Out)
{
    if (!UfsPoll(a, UFS_HCS, UFS_HCS_UCRDY, UFS_HCS_UCRDY, UIC_TIMEOUT_US)) {
        UFS_LOG("UIC 0x%02x: controller not ready (HCS 0x%08x)", cmd, UfsRead(a, UFS_HCS));
        return FALSE;
    }

    UfsWrite(a, UFS_IS, UFS_INT_UCCS);
    UfsWrite(a, UFS_UCMDARG1, arg1);
    UfsWrite(a, UFS_UCMDARG2, 0);
    UfsWrite(a, UFS_UCMDARG3, arg3);
    UfsWrite(a, UFS_UICCMD, cmd);

    if (!UfsPoll(a, UFS_IS, UFS_INT_UCCS, UFS_INT_UCCS, UIC_TIMEOUT_US)) {
        UFS_LOG("UIC 0x%02x: no completion (IS 0x%08x)", cmd, UfsRead(a, UFS_IS));
        return FALSE;
    }

    UfsWrite(a, UFS_IS, UFS_INT_UCCS);
    *result = UfsRead(a, UFS_UCMDARG2) & 0xFF;
    if (arg3Out != NULL) {
        *arg3Out = UfsRead(a, UFS_UCMDARG3);
    }
    return TRUE;
}

static BOOLEAN UfsDme(PUFS_ADAPTER a, ULONG cmd, USHORT attr, USHORT sel, PULONG value)
{
    ULONG result;
    ULONG out = 0;

    if (!UfsUic(a, cmd, ((ULONG)attr << 16) | sel,
                (cmd == UIC_DME_SET || cmd == UIC_DME_PEER_SET) ? *value : 0, &result, &out)) {
        return FALSE;
    }
    if (result != 0) {
        UFS_LOG("DME 0x%02x 0x%04x[%u]: result %u", cmd, attr, sel, result);
        return FALSE;
    }
    if (cmd == UIC_DME_GET || cmd == UIC_DME_PEER_GET) {
        *value = out;
    }
    return TRUE;
}

static BOOLEAN DmeSet(PUFS_ADAPTER a, USHORT attr, ULONG value)
{
    return UfsDme(a, UIC_DME_SET, attr, 0, &value);
}

static BOOLEAN DmeGet(PUFS_ADAPTER a, USHORT attr, PULONG value)
{
    return UfsDme(a, UIC_DME_GET, attr, 0, value);
}

static BOOLEAN DmePeerGet(PUFS_ADAPTER a, USHORT attr, PULONG value)
{
    return UfsDme(a, UIC_DME_PEER_GET, attr, 0, value);
}

/*
 * HCE 0 -> 1, as storufs!UfsHostControllerEnable and edk2 UfsPassThru do.
 */
static BOOLEAN UfsEnableHost(PUFS_ADAPTER a)
{
    UfsWrite(a, UFS_HCE, 0);
    if (!UfsPoll(a, UFS_HCE, 1, 0, HCE_TIMEOUT_US)) {
        UFS_LOG("HCE did not clear");
        return FALSE;
    }
    UfsWrite(a, UFS_HCE, 1);
    if (!UfsPoll(a, UFS_HCE, 1, 1, HCE_TIMEOUT_US)) {
        UFS_LOG("HCE did not set");
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN UfsLinkStartup(PUFS_ADAPTER a)
{
    ULONG attempt;
    ULONG result;

    for (attempt = 0; attempt < LINKSTARTUP_TRIES; attempt++) {
        UfsWrite(a, UFS_IS, UfsRead(a, UFS_IS));
        if (!UfsUic(a, UIC_DME_LINKSTARTUP, 0, 0, &result, NULL)) {
            return FALSE;
        }
        if (result == 0 && (UfsRead(a, UFS_HCS) & UFS_HCS_DP) != 0) {
            return TRUE;
        }
        UFS_LOG("link start-up attempt %u: result %u, HCS 0x%08x", attempt, result, UfsRead(a, UFS_HCS));
    }
    return FALSE;
}

/*
 * DesignWare UniPro: CPort 0 set-up after link start-up (edk2-sunxi
 * DwUfsPostLinkStartup, Linux ufshcd-dwc).
 */
static BOOLEAN DwPostLinkStartup(PUFS_ADAPTER a)
{
    ULONG v;

    if (!DmeGet(a, DW_VS_POWERSTATE, &v)) {
        return FALSE;
    }
    if (v != DW_VS_POWERSTATE_LINK_UP) {
        UFS_LOG("link not up (VS_PowerState %u)", v);
        return FALSE;
    }
    if (!DmeSet(a, T_CONNECTIONSTATE, 0) ||
        !DmeSet(a, T_CPORTFLAGS, 6) ||
        !DmeSet(a, T_CONNECTIONSTATE, 1) ||
        !DmeGet(a, T_CONNECTIONSTATE, &v)) {
        return FALSE;
    }
    if (v != 1) {
        UFS_LOG("CPort 0 did not connect");
        return FALSE;
    }
    return TRUE;
}

/*
 * Point the controller at the driver's lists and start them. The list
 * base registers may only change while the run-stop bits are clear.
 */
static BOOLEAN UfsStartLists(PUFS_ADAPTER a)
{
    ULONG64 utrl = (ULONG64)a->UncachedPa.QuadPart + UNCACHED_UTRL_OFFSET;
    ULONG64 utmrl = (ULONG64)a->UncachedPa.QuadPart + UNCACHED_UTMRL_OFFSET;
    ULONG hcs = UfsRead(a, UFS_HCS);

    if ((hcs & (UFS_HCS_UTRLRDY | UFS_HCS_UTMRLRDY)) != (UFS_HCS_UTRLRDY | UFS_HCS_UTMRLRDY)) {
        UFS_LOG("lists not ready (HCS 0x%08x)", hcs);
        return FALSE;
    }

    UfsWrite(a, UFS_UTRLRSR, 0);
    UfsWrite(a, UFS_UTMRLRSR, 0);
    RtlZeroMemory(a->Uncached, UNCACHED_UCD_OFFSET);
    /* These fields are constant for the life of the lists. Rebuild them
     * here on every start, including recovery and the single dump slot. */
    for (ULONG slot = 0; slot < a->Slots; ++slot) {
        PUTP_TRD trd = UfsTrd(a, slot);
        ULONG64 ucd = UfsUcdPa(a, slot);
        trd->UcdBaLo = (ULONG)ucd;
        trd->UcdBaHi = (ULONG)(ucd >> 32);
        trd->Response = ((UCD_RESPONSE_OFFSET / 4) << 16) | (UCD_RESPONSE_SIZE / 4);
    }
    UfsBarrier();

    UfsWrite(a, UFS_UTRLBA, (ULONG)utrl);
    UfsWrite(a, UFS_UTRLBAU, (ULONG)(utrl >> 32));
    UfsWrite(a, UFS_UTMRLBA, (ULONG)utmrl);
    UfsWrite(a, UFS_UTMRLBAU, (ULONG)(utmrl >> 32));

    /*
     * A controller that ignored the stop request keeps the firmware's
     * (now freed) lists; never start it on those.
     */
    if (UfsRead(a, UFS_UTRLBA) != (ULONG)utrl || UfsRead(a, UFS_UTRLBAU) != (ULONG)(utrl >> 32) ||
        UfsRead(a, UFS_UTMRLBA) != (ULONG)utmrl || UfsRead(a, UFS_UTMRLBAU) != (ULONG)(utmrl >> 32)) {
        UFS_LOG("list base registers did not take the new lists (UTRLBA 0x%08x, RSR %u)",
                UfsRead(a, UFS_UTRLBA), UfsRead(a, UFS_UTRLRSR) & 1);
        return FALSE;
    }

    UfsWrite(a, UFS_UTRIACR, 0);                /* no interrupt aggregation */
    UfsWrite(a, UFS_UTRLRSR, 1);
    UfsWrite(a, UFS_UTMRLRSR, 1);
    UfsWrite(a, UFS_IS, UfsRead(a, UFS_IS));
    a->Outstanding = 0;
    a->Bounced = 0;
    return TRUE;
}

void UfsBuildTrd(PUFS_ADAPTER a, ULONG slot, ULONG dd, ULONG prdtEntries)
{
    PUTP_TRD trd = UfsTrd(a, slot);

    trd->Dw0 = UTRD_CT_UFS_STORAGE | dd | UTRD_INTERRUPT;
    trd->Ocs = OCS_INVALID;
    trd->Prdt = ((UCD_PRDT_OFFSET / 4) << 16) | prdtEntries;
}

/*
 * Send the UPIU already placed in slot 0's request area and wait for it.
 * Only used while no other request is outstanding (bring-up, recovery).
 * Returns the response UPIU, or NULL.
 */
static PUCHAR UfsPolledRequest(PUFS_ADAPTER a, UCHAR expectedResponse)
{
    PUCHAR ucd = UfsUcd(a, 0);
    PUCHAR rsp = ucd + UCD_RESPONSE_OFFSET;
    ULONG ocs;

    RtlZeroMemory(rsp, UCD_RESPONSE_SIZE);
    UfsBuildTrd(a, 0, UTRD_DD_NONE, 0);
    UfsBarrier();
    UfsWrite(a, UFS_UTRLDBR, 1);

    if (!UfsPoll(a, UFS_UTRLDBR, 1, 0, REQUEST_TIMEOUT_US)) {
        UFS_LOG("polled request 0x%02x: doorbell did not clear (IS 0x%08x)", ucd[0], UfsRead(a, UFS_IS));
        UfsWrite(a, UFS_UTRLCLR, ~1u);
        return NULL;
    }
    UfsBarrier();
    UfsWrite(a, UFS_IS, UFS_INT_UTRCS);

    ocs = UfsTrd(a, 0)->Ocs & 0xFF;
    if (ocs != OCS_SUCCESS || rsp[0] != expectedResponse) {
        UFS_LOG("polled request 0x%02x: OCS 0x%x, response 0x%02x", ucd[0], ocs, rsp[0]);
        return NULL;
    }
    return rsp;
}

static BOOLEAN UfsNopOut(PUFS_ADAPTER a)
{
    PUCHAR req = UfsUcd(a, 0) + UCD_REQUEST_OFFSET;
    ULONG attempt;

    for (attempt = 0; attempt < NOP_TRIES; attempt++) {
        RtlZeroMemory(req, sizeof(UPIU_COMMAND_T));
        req[0] = UPIU_NOP_OUT;
        if (UfsPolledRequest(a, UPIU_NOP_IN) != NULL) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Query flag: opcode QUERY_OP_READ_FLAG or QUERY_OP_SET_FLAG. */
static BOOLEAN UfsQueryFlag(PUFS_ADAPTER a, UCHAR opcode, UCHAR idn, PBOOLEAN value)
{
    UPIU_QUERY_T *req = (UPIU_QUERY_T *)(UfsUcd(a, 0) + UCD_REQUEST_OFFSET);
    UPIU_QUERY_T *rsp;

    RtlZeroMemory(req, sizeof(*req));
    req->Header.TransactionType = UPIU_QUERY_REQ;
    req->Header.Function = (opcode == QUERY_OP_READ_FLAG) ? QUERY_FUNC_STD_READ : QUERY_FUNC_STD_WRITE;
    req->Opcode = opcode;
    req->Idn = idn;

    rsp = (UPIU_QUERY_T *)UfsPolledRequest(a, UPIU_QUERY_RSP);
    if (rsp == NULL) {
        return FALSE;
    }
    if (rsp->Header.Response != 0) {
        UFS_LOG("query flag op %u idn %u: response %u", opcode, idn, rsp->Header.Response);
        return FALSE;
    }
    if (value != NULL) {
        *value = (rsp->Value[3] & 1) != 0;
    }
    return TRUE;
}

/*
 * fDeviceInit: set it, then wait for the device to clear it (JESD220
 * §14.2.8). A device that is already initialised clears it at once.
 */
static BOOLEAN UfsDeviceInit(PUFS_ADAPTER a)
{
    BOOLEAN busy = TRUE;
    ULONG us;

    if (!UfsQueryFlag(a, QUERY_OP_SET_FLAG, QUERY_FLAG_DEVICE_INIT, NULL)) {
        return FALSE;
    }
    for (us = 0; us < DEVINIT_TIMEOUT_US; us += 1000) {
        if (!UfsQueryFlag(a, QUERY_OP_READ_FLAG, QUERY_FLAG_DEVICE_INIT, &busy)) {
            return FALSE;
        }
        if (!busy) {
            return TRUE;
        }
        StorPortStallExecution(1000);
    }
    UFS_LOG("fDeviceInit still set after %u ms", DEVINIT_TIMEOUT_US / 1000);
    return FALSE;
}

/*
 * HS power mode change (edk2-sunxi DwUfsChangePowerMode). The HS rate
 * series follows the M-PHY clock block the firmware configured.
 */
static BOOLEAN UfsChangePowerMode(PUFS_ADAPTER a)
{
    ULONG rxLanes, txLanes, rxGear, txGear, ratesel, hcs;

    if (!DmeGet(a, PA_CONNECTEDRXDATALANES, &rxLanes) ||
        !DmeGet(a, PA_CONNECTEDTXDATALANES, &txLanes) ||
        !DmeGet(a, PA_MAXRXHSGEAR, &rxGear) ||
        !DmePeerGet(a, PA_MAXRXHSGEAR, &txGear)) {
        return FALSE;
    }
    if (!DmeGet(a, DW_CBRATSEL, &ratesel)) {
        ratesel = 1;
    }
    rxGear = min(rxGear, a->MaxGear);
    txGear = min(txGear, a->MaxGear);
    if (rxLanes == 0 || txLanes == 0 || rxGear == 0 || txGear == 0) {
        UFS_LOG("no HS capability (lanes %u/%u, gear %u/%u)", rxLanes, txLanes, rxGear, txGear);
        return FALSE;
    }

    if (!DmeSet(a, PA_TXHSADAPTTYPE, (txGear >= 4) ? PA_INITIAL_ADAPT : PA_NO_ADAPT) ||
        !DmeSet(a, PA_RXGEAR, rxGear) ||
        !DmeSet(a, PA_ACTIVERXDATALANES, rxLanes) ||
        !DmeSet(a, PA_RXTERMINATION, 1) ||
        !DmeSet(a, PA_TXGEAR, txGear) ||
        !DmeSet(a, PA_ACTIVETXDATALANES, txLanes) ||
        !DmeSet(a, PA_TXTERMINATION, 1) ||
        !DmeSet(a, PA_HSSERIES, (ratesel == 0) ? PA_HS_MODE_A : PA_HS_MODE_B) ||
        !DmeSet(a, PA_PWRMODEUSERDATA0 + 0, 8191) ||
        !DmeSet(a, PA_PWRMODEUSERDATA0 + 1, 65535) ||
        !DmeSet(a, PA_PWRMODEUSERDATA0 + 2, 32767) ||
        !DmeSet(a, PA_PWRMODEUSERDATA0 + 3, 8191) ||
        !DmeSet(a, PA_PWRMODEUSERDATA0 + 4, 65535) ||
        !DmeSet(a, PA_PWRMODEUSERDATA0 + 5, 32767) ||
        !DmeSet(a, DME_LOCALFC0PROTTIMEOUT, 8191) ||
        !DmeSet(a, DME_LOCALTC0REPLAYTIMEOUT, 65535) ||
        !DmeSet(a, DME_LOCALAFC0REQTIMEOUT, 32767)) {
        return FALSE;
    }

    UfsWrite(a, UFS_IS, UFS_INT_UPMS);
    if (!DmeSet(a, PA_PWRMODE, (PA_FAST_MODE << 4) | PA_FAST_MODE)) {
        return FALSE;
    }
    if (!UfsPoll(a, UFS_IS, UFS_INT_UPMS, UFS_INT_UPMS, PWRMODE_TIMEOUT_US)) {
        UFS_LOG("power mode change: no completion");
        return FALSE;
    }
    UfsWrite(a, UFS_IS, UFS_INT_UPMS);
    hcs = UfsRead(a, UFS_HCS);
    if (UFS_HCS_UPMCRS(hcs) != UFS_UPMCRS_LOCAL) {
        UFS_LOG("power mode change failed (UPMCRS %u)", UFS_HCS_UPMCRS(hcs));
        return FALSE;
    }

    UFS_LOG("HS-G%u/G%u rate %c, %u/%u lanes (RX/TX)", rxGear, txGear,
            (ratesel == 0) ? 'A' : 'B', rxLanes, txLanes);
    return TRUE;
}

static void UfsLogMode(PUFS_ADAPTER a, const char *how)
{
    ULONG mode = 0, rx = 0, tx = 0;

    DmeGet(a, PA_PWRMODE, &mode);
    DmeGet(a, PA_RXGEAR, &rx);
    DmeGet(a, PA_TXGEAR, &tx);
    UFS_LOG("%s: PA_PWRMODE 0x%02x, gear RX %u / TX %u", how, mode, rx, tx);
}

/*
 * Firmware hand-over: the firmware leaves the controller enabled with the
 * link up in HS mode. Keep that link and only move the lists, if the
 * device answers a NOP OUT afterwards.
 */
static BOOLEAN UfsReuseFirmwareLink(PUFS_ADAPTER a)
{
    ULONG need = UFS_HCS_DP | UFS_HCS_UTRLRDY | UFS_HCS_UTMRLRDY | UFS_HCS_UCRDY;
    ULONG hcs = UfsRead(a, UFS_HCS);
    BOOLEAN busy = TRUE;

    if ((UfsRead(a, UFS_HCE) & 1) == 0 || (hcs & need) != need) {
        UFS_LOG("firmware link not usable (HCE %u, HCS 0x%08x)", UfsRead(a, UFS_HCE) & 1, hcs);
        return FALSE;
    }
    /*
     * The previous owner (the firmware, or the live driver when the dump
     * copy takes over at a crash) may still have requests in flight; the
     * controller finishes them on its own. Give them a moment.
     */
    if (!UfsPoll(a, UFS_UTRLDBR, 0xFFFFFFFF, 0, DRAIN_TIMEOUT_US)) {
        UFS_LOG("previous owner left requests pending (UTRLDBR 0x%08x)", UfsRead(a, UFS_UTRLDBR));
        return FALSE;
    }
    if (!UfsStartLists(a) || !UfsNopOut(a)) {
        return FALSE;
    }
    if (!UfsQueryFlag(a, QUERY_OP_READ_FLAG, QUERY_FLAG_DEVICE_INIT, &busy) || busy) {
        UFS_LOG("device not initialised after hand-over");
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN UfsFullStartup(PUFS_ADAPTER a)
{
    if (!UfsEnableHost(a)) {
        return FALSE;
    }
    if (!UfsLinkStartup(a)) {
        UFS_LOG("link start-up failed");
        return FALSE;
    }
    if (!DwPostLinkStartup(a)) {
        return FALSE;
    }
    if (!UfsStartLists(a)) {
        return FALSE;
    }
    if (!UfsNopOut(a)) {
        UFS_LOG("device does not answer NOP OUT");
        return FALSE;
    }
    if (!UfsDeviceInit(a)) {
        return FALSE;
    }
    if (!UfsChangePowerMode(a)) {
        UFS_LOG("staying in the start-up power mode");
    }
    return TRUE;
}

/*
 * Bring the controller to the point where SCSI requests can be issued.
 * Interrupts stay masked; the caller enables them.
 */
BOOLEAN UfsInitController(PUFS_ADAPTER a, BOOLEAN AllowReuse)
{
    a->Ready = FALSE;
    UfsWrite(a, UFS_IE, 0);

    if (AllowReuse && UfsReuseFirmwareLink(a)) {
        UfsLogMode(a, "kept the firmware link");
    } else if (UfsFullStartup(a)) {
        UfsLogMode(a, "link started");
    } else {
        UFS_LOG("controller start-up failed (HCS 0x%08x, IS 0x%08x)", UfsRead(a, UFS_HCS), UfsRead(a, UFS_IS));
        return FALSE;
    }

    UfsWrite(a, UFS_IS, UfsRead(a, UFS_IS));
    UfsWrite(a, UFS_IE, UFS_INT_UTRCS | UFS_INT_UE | UFS_INT_FATAL);
    a->Ready = TRUE;
    return TRUE;
}

void UfsStopController(PUFS_ADAPTER a)
{
    a->Ready = FALSE;
    UfsWrite(a, UFS_IE, 0);
    UfsWrite(a, UFS_IS, UfsRead(a, UFS_IS));
}
