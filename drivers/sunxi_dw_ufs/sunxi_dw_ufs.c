/*
 * sunxi_dw_ufs: Storport miniport for the DesignWare UFS host controller
 * on Allwinner SoCs.
 *
 * Windows' inbox storufs.sys keeps its request lists in cached memory and
 * so needs IO-coherent DMA. The sunxi UFS master is not coherent (_CCA 0).
 * This driver keeps the request lists and command descriptors in the DMA
 * adapter's common buffer (uncached for a non-coherent adapter) and lets
 * Storport's scatter-gather path do the cache maintenance for data.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "sunxi_dw_ufs.h"
#include <intrin.h>

ULONG DriverEntry(PVOID driverObject, PVOID registryPath);

static HW_FIND_ADAPTER         UfsHwFindAdapter;
static HW_INITIALIZE           UfsHwInitialize;
static HW_PASSIVE_INITIALIZE_ROUTINE UfsHwPassiveInitialize;
static HW_STARTIO              UfsHwStartIo;
static HW_INTERRUPT            UfsHwInterrupt;
static HW_RESET_BUS            UfsHwResetBus;
static HW_ADAPTER_CONTROL      UfsHwAdapterControl;

/*
 * The dump copy (dump_sunxi_dw_ufs.sys, its own globals): StorPortInitialize
 * calls HwFindAdapter right away there, so DriverEntry stops trying the
 * other bus types once the adapter is found.
 */
static BOOLEAN g_DumpAdapterFound;

/*
 * Complete every outstanding request with the given status and forget
 * the slots. The caller has stopped the controller from touching them.
 */
static void UfsFailOutstanding(PUFS_ADAPTER a, UCHAR srbStatus)
{
    ULONG slot;

    for (slot = 0; slot < a->Slots; slot++) {
        PSCSI_REQUEST_BLOCK srb = a->Srb[slot];
        if (srb != NULL) {
            a->Srb[slot] = NULL;
            srb->SrbStatus = srbStatus;
            StorPortNotification(RequestComplete, a, srb);
        }
    }
    a->Outstanding = 0;
    a->Bounced = 0;
}

/*
 * Reset the host, restart the link and fail what was in flight.
 */
static BOOLEAN UfsRecover(PUFS_ADAPTER a, const char *why)
{
    BOOLEAN ok;

    UFS_LOG("recovery (%s): outstanding 0x%08x, IS 0x%08x, HCS 0x%08x",
            why, a->Outstanding, UfsRead(a, UFS_IS), UfsRead(a, UFS_HCS));
    UfsStopController(a);
    UfsWrite(a, UFS_UTRLCLR, 0);
    UfsFailOutstanding(a, SRB_STATUS_BUS_RESET);
    ok = UfsInitController(a, FALSE);
    if (!ok) {
        UFS_LOG("recovery failed; the adapter stays offline");
    }
    return ok;
}

static void UfsCompleteSlot(PUFS_ADAPTER a, ULONG slot)
{
    PSCSI_REQUEST_BLOCK srb = a->Srb[slot];
    PUTP_TRD trd = UfsTrd(a, slot);
    UPIU_RESPONSE_T *rsp = (UPIU_RESPONSE_T *)(UfsUcd(a, slot) + UCD_RESPONSE_OFFSET);
    ULONG ocs = trd->Ocs & 0xFF;
    BOOLEAN bounced = (a->Bounced & (1u << slot)) != 0;
    UPIU_HEADER header;

    a->Srb[slot] = NULL;
    a->Outstanding &= ~(1u << slot);
    a->Bounced &= ~(1u << slot);
    if (srb == NULL) {
        UFS_LOG("completion for idle slot %u", slot);
        return;
    }

    /* Fetch the status bytes together from uncached DMA memory. Only
     * residual and sense paths need anything after the first 8 bytes. */
    RtlCopyMemory(&header, &rsp->Header, FIELD_OFFSET(UPIU_HEADER, EhsLength));
    if (ocs != OCS_SUCCESS) {
        UFS_LOG("slot %u CDB 0x%02x LUN %u: OCS 0x%x", slot, srb->Cdb[0], srb->Lun, ocs);
        srb->SrbStatus = SRB_STATUS_ERROR;
    } else if (header.TransactionType != UPIU_RESPONSE || header.Response != 0) {
        UFS_LOG("slot %u CDB 0x%02x LUN %u: response UPIU 0x%02x, response %u",
                slot, srb->Cdb[0], srb->Lun, header.TransactionType, header.Response);
        srb->SrbStatus = SRB_STATUS_ERROR;
    } else {
        srb->ScsiStatus = header.Status;
        if (header.Status == SCSISTAT_GOOD) {
            /*
             * GOOD status means the data is valid. Overflow: the device had
             * more than the allocation length (REPORT LUNS, INQUIRY with a
             * short buffer) and sent the first DataTransferLength bytes.
             * Underflow: it sent fewer; report the bytes actually moved.
             * Both complete with SUCCESS: Storport's own enumeration
             * requests (REPORT LUNS, INQUIRY) accept nothing else.
             */
            srb->SrbStatus = SRB_STATUS_SUCCESS;
            if (header.Flags & (UPIU_FLAG_U | UPIU_FLAG_O)) {
                ULONG residual = UfsBe32(rsp->ResidualTransferCount);
                if (srb->Cdb[0] != SCSIOP_READ && srb->Cdb[0] != SCSIOP_WRITE &&
                    srb->Cdb[0] != SCSIOP_READ16 && srb->Cdb[0] != SCSIOP_WRITE16) {
                    UFS_LOG("CDB 0x%02x LUN %u: residual %u (%s), length %u",
                            srb->Cdb[0], srb->Lun, residual,
                            (header.Flags & UPIU_FLAG_U) ? "under" : "over",
                            srb->DataTransferLength);
                }
                if ((header.Flags & UPIU_FLAG_U) && residual <= srb->DataTransferLength) {
                    srb->DataTransferLength -= residual;
                }
            }
            if (bounced && (srb->SrbFlags & SRB_FLAGS_DATA_IN) && srb->DataTransferLength != 0) {
                RtlCopyMemory(srb->DataBuffer, UfsBounce(a, slot), srb->DataTransferLength);
            }
            if (srb->Cdb[0] == SCSIOP_REPORT_LUNS && srb->DataBuffer != NULL && srb->DataTransferLength >= 16) {
                const UCHAR *d = (const UCHAR *)srb->DataBuffer;
                UFS_LOG("REPORT LUNS %u bytes: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                        srb->DataTransferLength, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
                        d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
            }
        } else {
            srb->SrbStatus = SRB_STATUS_ERROR;
            if (header.Status == SCSISTAT_CHECK_CONDITION &&
                srb->SenseInfoBuffer != NULL && srb->SenseInfoBufferLength != 0 &&
                !(srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE)) {
                /* Sense bytes are optional. Never read past the segment
                 * delivered for this command when a slot is recycled. */
                ULONG segment = UfsBe16(rsp->Header.DataSegmentLength);
                ULONG len = segment >= 2 ? UfsBe16(rsp->SenseDataLength) : 0;
                if (segment >= 2) len = min(len, segment - 2);
                len = min(len, sizeof(rsp->SenseData));
                len = min(len, (ULONG)srb->SenseInfoBufferLength);
                if (len != 0) {
                    RtlCopyMemory(srb->SenseInfoBuffer, rsp->SenseData, len);
                    srb->SenseInfoBufferLength = (UCHAR)len;
                    srb->SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
                }
            }
        }
    }

    StorPortNotification(RequestComplete, a, srb);
}

static void UfsProcessCompletions(PUFS_ADAPTER a)
{
    ULONG done;
    ULONG slot;

    done = a->Outstanding & ~UfsRead(a, UFS_UTRLDBR);
    if (done == 0) {
        return;
    }
    UfsBarrier();
    while (_BitScanForward(&slot, done)) {
        done &= done - 1;
        UfsCompleteSlot(a, slot);
    }
}

/*
 * Fill the slot's PRDT from the request's scatter-gather list.
 * Returns the number of entries, or -1 if the list does not fit.
 */
static LONG UfsBuildPrdt(PUFS_ADAPTER a, PSCSI_REQUEST_BLOCK srb, ULONG slot)
{
    PSTOR_SCATTER_GATHER_LIST sg = StorPortGetScatterGatherList(a, srb);
    PUFS_PRDT prdt = (PUFS_PRDT)(UfsUcd(a, slot) + UCD_PRDT_OFFSET);
    ULONG n = 0;
    ULONG i;

    if (sg == NULL) {
        return -1;
    }
    /* A page-sized I/O normally maps to one entry. Construct its complete
     * descriptor locally, avoiding the merge and split loops. */
    if (sg->NumberOfElements == 1) {
        ULONG bytes = sg->List[0].Length;
        ULONG64 addr = (ULONG64)sg->List[0].PhysicalAddress.QuadPart;
        if (bytes && bytes <= UFS_PRDT_MAX_BYTES &&
            (addr >> 32) == ((addr + bytes - 1) >> 32)) {
            UFS_PRDT entry = {(ULONG)addr, (ULONG)(addr >> 32), 0, bytes - 1};
            *prdt = entry;
            return 1;
        }
    }
    for (i = 0; i < sg->NumberOfElements; i++) {
        ULONG64 pa = (ULONG64)sg->List[i].PhysicalAddress.QuadPart;
        ULONG len = sg->List[i].Length;

        /*
         * Coalesce adjacent bus addresses before writing uncached memory.
         * Keep the device's 18-bit size limit and retain any 4 GiB split.
         * The mapped scatter/gather list and data cache policy stay intact.
         */
        while (len < UFS_PRDT_MAX_BYTES && i + 1 < sg->NumberOfElements) {
            ULONG64 addr = (ULONG64)sg->List[i + 1].PhysicalAddress.QuadPart;
            ULONG bytes = sg->List[i + 1].Length;
            if (addr != pa + len || bytes > UFS_PRDT_MAX_BYTES - len ||
                (pa >> 32) != ((addr + bytes - 1) >> 32) || bytes == 0) {
                break;
            }
            len += bytes;
            ++i;
        }

        while (len != 0) {
            ULONG chunk = min(len, UFS_PRDT_MAX_BYTES);
            /* A single large mapping can itself cross a 4 GiB boundary. */
            if ((ULONG)pa != 0) chunk = min(chunk, 0u - (ULONG)pa);
            if (n == UFS_MAX_PRDT) {
                return -1;
            }
            prdt[n].AddrLo = (ULONG)pa;
            prdt[n].AddrHi = (ULONG)(pa >> 32);
            prdt[n].Reserved = 0;
            prdt[n].ByteCount = chunk - 1;
            n++;
            pa += chunk;
            len -= chunk;
        }
    }
    return (LONG)n;
}

static BOOLEAN UfsIsReadWrite(UCHAR op)
{
    switch (op) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
    case SCSIOP_READ:
    case SCSIOP_WRITE:
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * Data of commands other than READ / WRITE goes through the slot's bounce
 * buffer (see sunxi_dw_ufs.h); Storport maps those buffers
 * (STOR_MAP_NON_READ_WRITE_BUFFERS), so DataBuffer is a usable address.
 * In dump mode all data does (STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE).
 */
static BOOLEAN UfsUseBounce(PUFS_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    if (srb->DataBuffer == NULL || srb->DataTransferLength > a->BounceSize) {
        if (a->DumpMode && a->DumpErrors++ < 8) {
            UFS_LOG("dump: CDB 0x%02x not bounced (buffer %p, %u bytes, bounce %u)",
                    srb->Cdb[0], srb->DataBuffer, srb->DataTransferLength, a->BounceSize);
        }
        return FALSE;
    }
    return a->DumpMode || !UfsIsReadWrite(srb->Cdb[0]);
}

static UCHAR UfsStartScsi(PUFS_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    UPIU_COMMAND_T cmd = {0};
    ULONG free;
    ULONG slot;
    ULONG dd = UTRD_DD_NONE;
    UCHAR flags = 0;
    LONG prdt = 0;

    if (srb->PathId != 0 || srb->TargetId != 0) {
        return SRB_STATUS_INVALID_TARGET_ID;
    }
    if (srb->Lun >= UFS_MAX_LUNS) {
        return SRB_STATUS_INVALID_LUN;
    }
    if (!a->Ready) {
        return SRB_STATUS_NO_HBA;
    }
    if (srb->CdbLength > sizeof(cmd.Cdb)) {
        return SRB_STATUS_INVALID_REQUEST;
    }

    free = ~a->Outstanding & ((a->Slots == 32) ? 0xFFFFFFFFu : ((1u << a->Slots) - 1));
    if (!_BitScanForward(&slot, free)) {
        StorPortBusy(a, 1);
        return SRB_STATUS_BUSY;
    }

    if (srb->DataTransferLength != 0) {
        if (srb->SrbFlags & SRB_FLAGS_DATA_IN) {
            dd = UTRD_DD_READ;
            flags = UPIU_FLAG_READ;
        } else if (srb->SrbFlags & SRB_FLAGS_DATA_OUT) {
            dd = UTRD_DD_WRITE;
            flags = UPIU_FLAG_WRITE;
        }
        if (dd != UTRD_DD_NONE && UfsUseBounce(a, srb)) {
            /* See the uncached layout in sunxi_dw_ufs.h. */
            PUFS_PRDT p = (PUFS_PRDT)(UfsUcd(a, slot) + UCD_PRDT_OFFSET);
            ULONG64 pa = UfsBouncePa(a, slot);

            if (dd == UTRD_DD_WRITE) {
                RtlCopyMemory(UfsBounce(a, slot), srb->DataBuffer, srb->DataTransferLength);
            } else {
                RtlZeroMemory(UfsBounce(a, slot), srb->DataTransferLength);
            }
            p->AddrLo = (ULONG)pa;
            p->AddrHi = (ULONG)(pa >> 32);
            p->Reserved = 0;
            p->ByteCount = ((srb->DataTransferLength + 3) & ~3u) - 1;   /* dword granularity */
            prdt = 1;
            a->Bounced |= 1u << slot;
        } else if (dd != UTRD_DD_NONE) {
            prdt = UfsBuildPrdt(a, srb, slot);
            if (prdt < 0) {
                UFS_LOG("CDB 0x%02x: scatter-gather list does not fit (%u bytes)", srb->Cdb[0], srb->DataTransferLength);
                return SRB_STATUS_INVALID_REQUEST;
            }
        }
    }

    /* Stage the entire command before touching the uncached slot. */
    cmd.Header.TransactionType = UPIU_COMMAND;
    cmd.Header.Flags = flags;                  /* task attribute: simple */
    cmd.Header.Lun = srb->Lun;
    cmd.Header.TaskTag = (UCHAR)slot;
    UfsPutBe32(cmd.ExpectedDataTransferLength, (dd == UTRD_DD_NONE) ? 0 : srb->DataTransferLength);
    RtlCopyMemory(cmd.Cdb, srb->Cdb, srb->CdbLength);
    RtlCopyMemory(UfsUcd(a, slot) + UCD_REQUEST_OFFSET, &cmd, sizeof(cmd));
    /* Invalidate the response header and residual count. The remaining
     * bytes are only consumed for CHECK CONDITION with a sense segment. */
    RtlZeroMemory(UfsUcd(a, slot) + UCD_RESPONSE_OFFSET, FIELD_OFFSET(UPIU_RESPONSE_T, Reserved));

    UfsBuildTrd(a, slot, dd, (ULONG)prdt);
    a->Srb[slot] = srb;
    a->Outstanding |= 1u << slot;
    if (a->DumpMode && a->DumpIo++ == 0) {
        UFS_LOG("dump: first request CDB 0x%02x LUN %u, %u bytes", srb->Cdb[0], srb->Lun, srb->DataTransferLength);
    }
    UfsBarrier();
    UfsWrite(a, UFS_UTRLDBR, 1u << slot);
    return SRB_STATUS_PENDING;
}

static BOOLEAN UfsHwStartIo(PVOID ext, PSCSI_REQUEST_BLOCK srb)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;
    UCHAR status;

    switch (srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        status = UfsStartScsi(a, srb);
        break;
    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        status = UfsRecover(a, "reset request") ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
        break;
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
    case SRB_FUNCTION_PNP:
    case SRB_FUNCTION_POWER:
        status = SRB_STATUS_SUCCESS;
        break;
    default:
        status = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    if (status != SRB_STATUS_PENDING) {
        srb->SrbStatus = status;
        StorPortNotification(RequestComplete, a, srb);
    }
    return TRUE;
}

static BOOLEAN UfsHwInterrupt(PVOID ext)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;
    ULONG is = UfsRead(a, UFS_IS);

    if (is == 0) {
        /*
         * Dump mode has no interrupts: the dump port polls this routine,
         * so look at the doorbell whatever IS says.
         */
        if (a->DumpMode && a->Ready) {
            UfsProcessCompletions(a);
            return TRUE;
        }
        return FALSE;
    }
    UfsWrite(a, UFS_IS, is);

    if (is & UFS_INT_UE) {
        ULONG pa = UfsRead(a, UFS_UECPA);
        ULONG dl = UfsRead(a, UFS_UECDL);
        ULONG n = UfsRead(a, UFS_UECN);
        ULONG t = UfsRead(a, UFS_UECT);
        ULONG dme = UfsRead(a, UFS_UECDME);
        if (a->UicErrorCount++ < 32) {
            UFS_LOG("UIC error: PA 0x%08x DL 0x%08x N 0x%08x T 0x%08x DME 0x%08x", pa, dl, n, t, dme);
        }
    }

    if (is & UFS_INT_FATAL) {
        a->FatalCount++;
        UfsRecover(a, "fatal error interrupt");
        return TRUE;
    }

    UfsProcessCompletions(a);
    return TRUE;
}

static BOOLEAN UfsHwResetBus(PVOID ext, ULONG pathId)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;

    UNREFERENCED_PARAMETER(pathId);
    return UfsRecover(a, "bus reset");
}

static BOOLEAN UfsHwPassiveInitialize(PVOID ext)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;

    return UfsInitController(a, TRUE);
}

static BOOLEAN UfsHwInitialize(PVOID ext)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;
    BOOLEAN ok;

    if (!a->DumpMode && StorPortEnablePassiveInitialization(a, UfsHwPassiveInitialize)) {
        return TRUE;
    }
    if (a->DumpKind == DUMP_MODE_MARK_MEMORY) {
        /* Memory marking only (hibernation): the hardware is not used. */
        return TRUE;
    }
    ok = UfsInitController(a, TRUE);
    if (a->DumpMode) {
        UFS_LOG("dump mode %u: controller %s (bounce %u bytes)", a->DumpKind, ok ? "ready" : "FAILED", a->BounceSize);
    }
    return ok;
}

static SCSI_ADAPTER_CONTROL_STATUS UfsHwAdapterControl(PVOID ext, SCSI_ADAPTER_CONTROL_TYPE type, PVOID param)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;

    switch (type) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)param;
        if (list->MaxControlType > ScsiStopAdapter) {
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (list->MaxControlType > ScsiRestartAdapter) {
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        if (list->MaxControlType > ScsiQuerySupportedControlTypes) {
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }
        return ScsiAdapterControlSuccess;
    }
    case ScsiStopAdapter:
        UfsStopController(a);
        return ScsiAdapterControlSuccess;
    case ScsiRestartAdapter:
        return UfsInitController(a, TRUE) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

static ULONG UfsHwFindAdapter(PVOID ext, PVOID hwContext, PVOID busInfo, PCHAR args,
                              PPORT_CONFIGURATION_INFORMATION ci, PBOOLEAN again)
{
    PUFS_ADAPTER a = (PUFS_ADAPTER)ext;
    PACCESS_RANGE range;
    ULONG length;

    UNREFERENCED_PARAMETER(hwContext);
    UNREFERENCED_PARAMETER(busInfo);
    UNREFERENCED_PARAMETER(args);
    UNREFERENCED_PARAMETER(again);

    RtlZeroMemory(a, sizeof(*a));
    a->DumpKind = ci->DumpMode;
    a->DumpMode = (ci->DumpMode != 0) || (ci->DumpRegion.VirtualBase != NULL);
    a->MaxGear = UFS_DEFAULT_MAX_GEAR;

    if (ci->NumberOfAccessRanges < 1) {
        UFS_LOG("no register range");
        return SP_RETURN_NOT_FOUND;
    }
    range = &(*ci->AccessRanges)[0];
    if (range->RangeLength < 0x100 || !range->RangeInMemory) {
        UFS_LOG("unexpected register range (length 0x%x)", range->RangeLength);
        return SP_RETURN_BAD_CONFIG;
    }
    a->Regs = (PUCHAR)StorPortGetDeviceBase(a, ci->AdapterInterfaceType, ci->SystemIoBusNumber,
                                            range->RangeStart, range->RangeLength, FALSE);
    if (a->Regs == NULL) {
        UFS_LOG("cannot map the registers");
        return SP_RETURN_ERROR;
    }

    a->Cap = UfsRead(a, UFS_CAP);
    a->Version = UfsRead(a, UFS_VER);
    a->Slots = min(UFS_CAP_NUTRS(a->Cap), UFS_MAX_SLOTS);
    a->Addr64 = (a->Cap & UFS_CAP_64AS) != 0;
    UfsWrite(a, UFS_IE, 0);

    ci->MaximumTransferLength = UFS_MAX_TRANSFER;
    ci->NumberOfPhysicalBreaks = UFS_MAX_PRDT - 1;
    ci->AlignmentMask = 3;
    ci->NumberOfBuses = 1;
    ci->MaximumNumberOfTargets = 1;
    ci->MaximumNumberOfLogicalUnits = UFS_MAX_LUNS;
    ci->InitiatorBusId[0] = 1;
    ci->ScatterGather = TRUE;
    ci->Master = TRUE;
    ci->CachesData = FALSE;
    ci->NeedPhysicalAddresses = TRUE;
    ci->TaggedQueuing = TRUE;
    ci->MultipleRequestPerLu = TRUE;
    ci->AutoRequestSense = TRUE;
    ci->MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    ci->Dma32BitAddresses = TRUE;
    ci->Dma64BitAddresses = a->Addr64 ? SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED : 0;
    ci->SynchronizationModel = StorSynchronizeHalfDuplex;

    if (a->DumpMode) {
        /*
         * Dump mode: one slot, everything in the dump region the live
         * driver requested (see UFS_DUMP_BUFFER_SIZE). Use what Storport
         * gave, down to a one-page bounce buffer.
         */
        ULONG avail = ci->DumpRegion.Length;

        a->Slots = 1;
        a->BounceOffset = UNCACHED_BOUNCE_OFFSET_FOR(1);
        if (ci->DumpRegion.VirtualBase == NULL || avail < a->BounceOffset + PAGE_SIZE) {
            UFS_LOG("dump mode %u: dump region %p is 0x%x bytes, need 0x%x",
                    a->DumpKind, ci->DumpRegion.VirtualBase, avail, UFS_DUMP_BUFFER_SIZE);
            return SP_RETURN_ERROR;
        }
        a->BounceSize = min(avail - a->BounceOffset, UFS_DUMP_BOUNCE_SIZE) & ~(PAGE_SIZE - 1);
        a->Uncached = (PUCHAR)ci->DumpRegion.VirtualBase;
        a->UncachedPa = ci->DumpRegion.PhysicalBase;
        length = avail;
        ci->MaximumTransferLength = a->BounceSize;
        ci->NumberOfPhysicalBreaks = a->BounceSize / PAGE_SIZE;
        ci->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    } else {
        /* Let Storport hold excess requests instead of bouncing them back
         * as BUSY when the last hardware tag is in use. */
        ci->MaxNumberOfIO = a->Slots;
        ci->MaxIOsPerLun = a->Slots;
        ci->InitialLunQueueDepth = a->Slots;
        /*
         * Common buffer from the DMA adapter: uncached for a _CCA 0 device,
         * page aligned (the lists need 1 KiB, the descriptors 128 bytes).
         * Also ask Storport to keep a dump region for the dump copy.
         */
        a->BounceOffset = UNCACHED_BOUNCE_OFFSET;
        a->BounceSize = UFS_BOUNCE_SIZE;
        ci->RequestedDumpBufferSize = UFS_DUMP_BUFFER_SIZE;
        a->Uncached = (PUCHAR)StorPortGetUncachedExtension(a, ci, UNCACHED_SIZE);
        if (a->Uncached == NULL) {
            UFS_LOG("cannot allocate %u bytes of DMA memory", UNCACHED_SIZE);
            return SP_RETURN_ERROR;
        }
        a->UncachedPa = StorPortGetPhysicalAddress(a, NULL, a->Uncached, &length);
        if (length < UNCACHED_SIZE) {
            UFS_LOG("DMA memory at 0x%I64x not contiguous (0x%x)", a->UncachedPa.QuadPart, length);
            return SP_RETURN_ERROR;
        }
    }
    if ((a->UncachedPa.QuadPart & 0x3FF) != 0 || (!a->Addr64 && (a->UncachedPa.QuadPart >> 32) != 0)) {
        UFS_LOG("unusable DMA memory at 0x%I64x", a->UncachedPa.QuadPart);
        return SP_RETURN_ERROR;
    }
    RtlZeroMemory(a->Uncached, a->BounceOffset + a->Slots * a->BounceSize);

    UFS_LOG("UFSHCI %x.%x at 0x%I64x: CAP 0x%08x (%u slots, %s DMA), lists at 0x%I64x%s",
            (a->Version >> 8) & 0xFF, (a->Version >> 4) & 0xF, range->RangeStart.QuadPart, a->Cap,
            a->Slots, a->Addr64 ? "64-bit" : "32-bit", a->UncachedPa.QuadPart,
            a->DumpMode ? " (dump mode)" : "");
    if (a->DumpMode) {
        UFS_LOG("dump mode %u: region 0x%x bytes, bounce %u bytes", a->DumpKind, length, a->BounceSize);
        g_DumpAdapterFound = TRUE;
    }
    return SP_RETURN_FOUND;
}

ULONG DriverEntry(PVOID driverObject, PVOID registryPath)
{
    /*
     * ACPIBus first: the A7Z enumerates RADXA200 with LegacyBusType 17
     * (ACPIBus). The dump copy must find the adapter on its first
     * StorPortInitialize: with Internal first, dump_diskdump bugchecked
     * inside StorPortInitialize (DriverEntry -> StorPortInitialize+0x474 ->
     * KeBugCheck2), so no crash dump was ever written (task 45).
     */
    static const INTERFACE_TYPE busTypes[] = { ACPIBus, Internal, PNPBus };
    HW_INITIALIZATION_DATA init;
    ULONG status = (ULONG)STATUS_UNSUCCESSFUL;
    ULONG i;

    for (i = 0; i < ARRAYSIZE(busTypes); i++) {
        ULONG s;

        RtlZeroMemory(&init, sizeof(init));
        init.HwInitializationDataSize = sizeof(init);
        init.AdapterInterfaceType = busTypes[i];
        init.HwInitialize = UfsHwInitialize;
        init.HwStartIo = UfsHwStartIo;
        init.HwInterrupt = UfsHwInterrupt;
        init.HwFindAdapter = (PVOID)(ULONG_PTR)UfsHwFindAdapter;    /* PVOID in HW_INITIALIZATION_DATA */
        init.HwResetBus = UfsHwResetBus;
        init.HwAdapterControl = UfsHwAdapterControl;
        init.DeviceExtensionSize = sizeof(UFS_ADAPTER);
        init.NumberOfAccessRanges = 1;
        init.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
        init.NeedPhysicalAddresses = TRUE;
        init.TaggedQueuing = TRUE;
        init.AutoRequestSense = TRUE;
        init.MultipleRequestPerLu = TRUE;

        s = StorPortInitialize(driverObject, registryPath, &init, NULL);
        if (s == STATUS_SUCCESS) {
            status = STATUS_SUCCESS;
        }
        if (g_DumpAdapterFound) {
            status = s;
            break;
        }
    }
    return status;
}
