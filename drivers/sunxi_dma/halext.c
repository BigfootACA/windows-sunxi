/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dma.h"
#include <bugcodes.h>

enum {
    DmaSecure = 0x20,
    DmaStatus = 0x30,
    DmaCpuIrq = 0x34,
    DmaRiscVIrq = 0x38,
    DmaEnable = 0x00,
    DmaPause = 0x04,
    DmaLink = 0x08,
    DmaBytesLeft = 0x18,
    DmaPackages = 0x30,
    DmaIrqEnable = 0x34,
    DmaIrqPending = 0x38,
    DmaLinkHigh = 0x3c,
    DmaIrqPackage = 1u << 1,
    DmaIrqQueue = 1u << 2,
    DmaIrqTimeout = 1u << 3,
    DmaIrqMask = 0xf,
};

typedef struct {
    SUNXI_LLI *Lli;
    ULONG LliAddress;
    SUNXI_DMA_TRANSFER Transfer;
    ULONG LastPackageCount;
    ULONG UnreportedPackages;
    ULONG HardwareIndex;
    BOOLEAN Active;
    BOOLEAN CancelPending;
} SUNXI_DMA_CHANNEL;

typedef struct {
    PUCHAR Registers;
    SUNXI_DMA_CONFIG Config;
    BOOLEAN Initialized;
    SUNXI_DMA_CHANNEL Channels[SUNXI_DMA_CHANNELS];
} SUNXI_DMA_CONTROLLER;

static SUNXI_DMA_CONTROLLER BootController;

static ULONG DmaRead(const SUNXI_DMA_CONTROLLER *controller, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(controller->Registers + reg));
}

static VOID DmaWrite(const SUNXI_DMA_CONTROLLER *controller, ULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(controller->Registers + reg), value);
}

static ULONG ChannelOffset(const SUNXI_DMA_CHANNEL *channel, ULONG offset)
{
    return 0x100u + channel->HardwareIndex * 0x40u + offset;
}

static ULONG ChannelRead(const SUNXI_DMA_CONTROLLER *controller, const SUNXI_DMA_CHANNEL *channel, ULONG offset)
{
    return DmaRead(controller, ChannelOffset(channel, offset));
}

static VOID ChannelWrite(const SUNXI_DMA_CONTROLLER *controller, const SUNXI_DMA_CHANNEL *channel,
    ULONG offset, ULONG value)
{
    DmaWrite(controller, ChannelOffset(channel, offset), value);
}

static BOOLEAN OwnedChannelsReady(const SUNXI_DMA_CONTROLLER *controller)
{
    ULONG mask = controller->Config.OwnedMask;
    return (DmaRead(controller, DmaSecure) & mask) == mask &&
        !(DmaRead(controller, DmaStatus) & mask) &&
        (DmaRead(controller, DmaCpuIrq) & mask) == mask &&
        !(DmaRead(controller, DmaRiscVIrq) & mask);
}

static BOOLEAN IsIdle(const SUNXI_DMA_CONTROLLER *controller, const SUNXI_DMA_CHANNEL *channel)
{
    return !(DmaRead(controller, DmaStatus) & (1u << channel->HardwareIndex)) &&
        !(ChannelRead(controller, channel, DmaEnable) & 1u);
}

// The HAL serializes interrupt and cancel operations. Never release a live DMA
// mapping. Flush has no status return, so a controller that cannot stop is fatal.
static VOID StopChannel(SUNXI_DMA_CONTROLLER *controller, SUNXI_DMA_CHANNEL *channel)
{
    ChannelWrite(controller, channel, DmaPause, 1);
    ChannelWrite(controller, channel, DmaEnable, 0);
    ChannelWrite(controller, channel, DmaPause, 0);
    for (ULONG attempt = 0; attempt < 1024; ++attempt) {
        if (IsIdle(controller, channel)) return;
    }
    KeBugCheckEx(DRIVER_VERIFIER_DMA_VIOLATION, 0x5358444d,
        channel->HardwareIndex, DmaRead(controller, DmaStatus), 0);
}

static VOID MaskAndAck(SUNXI_DMA_CONTROLLER *controller, SUNXI_DMA_CHANNEL *channel)
{
    ChannelWrite(controller, channel, DmaIrqEnable, 0);
    ChannelWrite(controller, channel, DmaIrqPending, DmaIrqMask);
}

static DMA_INITIALIZE_CONTROLLER InitializeController;
static DMA_VALIDATE_REQUEST_LINE_BINDING ValidateRequest;
static DMA_QUERY_MAX_FRAGMENTS QueryFragments;
static DMA_PROGRAM_CHANNEL ProgramChannel;
static DMA_CONFIGURE_CHANNEL ConfigureChannel;
static DMA_FLUSH_CHANNEL FlushChannel;
static DMA_HANDLE_INTERRUPT HandleInterrupt;
static DMA_READ_DMA_COUNTER ReadCounter;
static DMA_REPORT_COMMON_BUFFER ReportBuffer;
static DMA_CANCEL_TRANSFER CancelTransfer;

static DMA_FUNCTION_TABLE Operations = {
    InitializeController, ValidateRequest, QueryFragments, ProgramChannel,
    ConfigureChannel, FlushChannel, HandleInterrupt, ReadCounter, ReportBuffer, CancelTransfer
};

_Use_decl_annotations_
static VOID InitializeController(PVOID context)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    controller->Initialized = FALSE;
    if (!OwnedChannelsReady(controller)) return;

    for (ULONG i = 0; i < controller->Config.ChannelCount; ++i) {
        SUNXI_DMA_CHANNEL *channel = &controller->Channels[i];
        if (!IsIdle(controller, channel)) return;
    }
    for (ULONG i = 0; i < controller->Config.ChannelCount; ++i) {
        MaskAndAck(controller, &controller->Channels[i]);
    }
    controller->Initialized = TRUE;
}

_Use_decl_annotations_
static BOOLEAN ValidateRequest(PVOID context, PDMA_REQUEST_LINE_BINDING_DESCRIPTION binding)
{
    const SUNXI_DMA_CONTROLLER *controller = context;
    return controller->Initialized && binding->ChannelNumber < controller->Config.ChannelCount &&
        SunxiDmaFindEndpoint(binding->RequestLine, binding->ChannelNumber) != NULL;
}

_Use_decl_annotations_
static ULONG QueryFragments(PVOID context, ULONG number, ULONG maximum)
{
    const SUNXI_DMA_CONTROLLER *controller = context;
    if (!controller->Initialized || number >= controller->Config.ChannelCount ||
        !controller->Channels[number].Lli) return 0;
    return min(maximum, SUNXI_DMA_MAX_LLI);
}

_Use_decl_annotations_
static VOID ProgramChannel(PVOID context, ULONG number, ULONG request,
    PDMA_SCATTER_GATHER_LIST memory, PHYSICAL_ADDRESS device, BOOLEAN writeToDevice, BOOLEAN loop)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    if (!controller->Initialized || number >= controller->Config.ChannelCount) return;
    SUNXI_DMA_CHANNEL *channel = &controller->Channels[number];
    ULONG mask = 1u << channel->HardwareIndex;
    if (!channel->Lli || channel->Active || !IsIdle(controller, channel)) return;
    if (!(DmaRead(controller, DmaSecure) & mask) || !(DmaRead(controller, DmaCpuIrq) & mask) ||
        (DmaRead(controller, DmaRiscVIrq) & mask)) return;

    // ProgramChannel is void. A malformed or unsupported mapping must never arm DMA.
    SUNXI_DMA_TRANSFER transfer;
    NTSTATUS status = SunxiDmaBuildChain(channel->Lli, channel->LliAddress, SUNXI_DMA_MAX_LLI,
        memory, request, number, (ULONGLONG)device.QuadPart, writeToDevice, loop, 32, &transfer);
    if (!NT_SUCCESS(status)) return;

    MaskAndAck(controller, channel);
    channel->Transfer = transfer;
    channel->LastPackageCount = 0;
    channel->UnreportedPackages = 0;
    channel->Active = TRUE;
    channel->CancelPending = FALSE;
    ChannelWrite(controller, channel, DmaLinkHigh, 0);
    ChannelWrite(controller, channel, DmaLink, channel->LliAddress);
    ChannelWrite(controller, channel, DmaIrqEnable,
        (loop ? DmaIrqPackage : DmaIrqQueue) | DmaIrqTimeout);
    ChannelWrite(controller, channel, DmaEnable, 1);
}

_Use_decl_annotations_
static NTSTATUS ConfigureChannel(PVOID context, ULONG number, ULONG function, PVOID buffer)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(number);
    UNREFERENCED_PARAMETER(function);
    UNREFERENCED_PARAMETER(buffer);
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID FlushChannel(PVOID context, ULONG number)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    if (!controller->Initialized || number >= controller->Config.ChannelCount) return;
    SUNXI_DMA_CHANNEL *channel = &controller->Channels[number];
    MaskAndAck(controller, channel);
    if (!IsIdle(controller, channel)) StopChannel(controller, channel);
    MaskAndAck(controller, channel);
    channel->Active = FALSE;
    channel->CancelPending = FALSE;
    channel->UnreportedPackages = 0;
}

_Use_decl_annotations_
static BOOLEAN HandleInterrupt(PVOID context, PULONG number, PDMA_INTERRUPT_TYPE type)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    *number = MAXULONG;
    *type = InterruptTypeError;
    if (!controller->Initialized) return FALSE;

    for (ULONG i = 0; i < controller->Config.ChannelCount; ++i) {
        SUNXI_DMA_CHANNEL *channel = &controller->Channels[i];
        ULONG pending = ChannelRead(controller, channel, DmaIrqPending) &
            ChannelRead(controller, channel, DmaIrqEnable) & DmaIrqMask;
        if (pending) ChannelWrite(controller, channel, DmaIrqPending, pending);
        if (!channel->Active) continue;

        if (pending & (DmaIrqQueue | DmaIrqTimeout)) {
            FlushChannel(controller, i);
            *type = (pending & DmaIrqTimeout) ? InterruptTypeError : InterruptTypeCompletion;
        } else if (channel->CancelPending && pending) {
            FlushChannel(controller, i);
            *type = InterruptTypeCancelled;
        } else if (channel->Transfer.Loop) {
            if (pending & DmaIrqPackage) {
                ULONG packages = ChannelRead(controller, channel, DmaPackages);
                ULONG delta = packages - channel->LastPackageCount;
                if (delta > SUNXI_DMA_MAX_LLI || delta > MAXULONG - channel->UnreportedPackages) {
                    FlushChannel(controller, i);
                    *number = i;
                    *type = InterruptTypeError;
                    return TRUE;
                }
                channel->UnreportedPackages += delta;
                channel->LastPackageCount = packages;
            }
            if (channel->UnreportedPackages < channel->Transfer.Count) continue;
            channel->UnreportedPackages -= channel->Transfer.Count;
            *type = InterruptTypeCompletion;
        } else {
            continue;
        }
        *number = i;
        return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
static ULONG ReadCounter(PVOID context, ULONG number)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    if (!controller->Initialized || number >= controller->Config.ChannelCount) return 0;
    const SUNXI_DMA_CHANNEL *channel = &controller->Channels[number];
    if (!channel->Active) return 0;

    // DESC_ADDR indicates the next descriptor while the byte counter describes
    // the running descriptor. Read it twice to reject a descriptor transition.
    for (ULONG attempt = 0; attempt < 4; ++attempt) {
        ULONG next = ChannelRead(controller, channel, DmaLink);
        ULONG bytes = ChannelRead(controller, channel, DmaBytesLeft) & 0x01ffffffu;
        if (ChannelRead(controller, channel, DmaLink) != next) continue;
        if (bytes > channel->Transfer.TotalBytes) break;
        if (next == SUNXI_DMA_END || (channel->Transfer.Loop && next == channel->LliAddress))
            return bytes;
        if (next >= channel->LliAddress) {
            ULONG offset = next - channel->LliAddress;
            ULONG index = offset / sizeof(SUNXI_LLI);
            if (offset % sizeof(SUNXI_LLI) || index >= channel->Transfer.Count) break;
            if (index == 0) return channel->Transfer.TotalBytes;
            for (; index < channel->Transfer.Count; ++index) {
                ULONG length = channel->Lli[index].Bytes;
                if (length > channel->Transfer.TotalBytes - bytes) return channel->Transfer.TotalBytes;
                bytes += length;
            }
            return bytes;
        }
        break;
    }
    return channel->Transfer.TotalBytes;
}

_Use_decl_annotations_
static VOID ReportBuffer(PVOID context, ULONG number, PVOID buffer, PHYSICAL_ADDRESS logical)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    if (number >= controller->Config.ChannelCount) return;
    SUNXI_DMA_CHANNEL *channel = &controller->Channels[number];
    if (channel->Active) return;

    ULONGLONG address = (ULONGLONG)logical.QuadPart;
    if (!NT_SUCCESS(SunxiDmaValidateDescriptorTable(buffer, address, SUNXI_DMA_MAX_LLI))) {
        channel->Lli = NULL;
        channel->LliAddress = 0;
        return;
    }
    channel->Lli = buffer;
    channel->LliAddress = (ULONG)address;
}

_Use_decl_annotations_
static BOOLEAN CancelTransfer(PVOID context, ULONG number)
{
    SUNXI_DMA_CONTROLLER *controller = context;
    if (!controller->Initialized || number >= controller->Config.ChannelCount) return FALSE;

    SUNXI_DMA_CHANNEL *channel = &controller->Channels[number];
    if (!channel->Active) return FALSE;
    StopChannel(controller, channel);
    ULONG pending = ChannelRead(controller, channel, DmaIrqPending) &
        ChannelRead(controller, channel, DmaIrqEnable) & DmaIrqMask;

    // Preserve an already asserted terminal interrupt for the HAL's ISR.
    if (pending & (DmaIrqQueue | DmaIrqTimeout)) return FALSE;
    if (pending) {
        channel->CancelPending = TRUE;
        return FALSE;
    }
    MaskAndAck(controller, channel);
    channel->Active = FALSE;
    channel->UnreportedPackages = 0;
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AddResourceGroup(ULONG handle, PCSRT_RESOURCE_GROUP_HEADER group)
{
    if (!group) return STATUS_INVALID_PARAMETER;
    if (BootController.Registers) return STATUS_DEVICE_ALREADY_ATTACHED;
    SUNXI_DMA_CONFIG config;
    NTSTATUS status = SunxiDmaReadResources(group, group->Length, &config);
    if (!NT_SUCCESS(status)) return status;

    PCSRT_RESOURCE_DESCRIPTOR_HEADER descriptor = GetNextResourceDescriptor(handle, group, NULL,
        CSRT_RD_TYPE_DMA, CSRT_RD_SUBTYPE_DMA_CONTROLLER, 0);
    if (!descriptor) return STATUS_DEVICE_CONFIGURATION_ERROR;

    PHYSICAL_ADDRESS mmio;
    mmio.QuadPart = SUNXI_DMA_MMIO;
    BootController.Registers = HalMapIoSpace(mmio, SUNXI_DMA_MMIO_BYTES, MmNonCached);
    if (!BootController.Registers) return STATUS_INSUFFICIENT_RESOURCES;
    BootController.Config = config;
    if (!OwnedChannelsReady(&BootController)) {
        HalUnmapIoSpace(BootController.Registers, SUNXI_DMA_MMIO_BYTES);
        BootController.Registers = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ULONG number = 0;
    for (ULONG index = 0; index < SUNXI_DMA_CHANNELS; ++index) {
        if (config.OwnedMask & (1u << index))
            BootController.Channels[number++].HardwareIndex = index;
    }

    status = HalRegisterPermanentAddressUsage(mmio, SUNXI_DMA_MMIO_BYTES);
    if (!NT_SUCCESS(status)) {
        HalUnmapIoSpace(BootController.Registers, SUNXI_DMA_MMIO_BYTES);
        BootController.Registers = NULL;
        return status;
    }

    DMA_INITIALIZATION_BLOCK init = {0};
    INITIALIZE_DMA_HEADER(&init);
    init.ChannelCount = config.ChannelCount;
    init.CacheCoherent = FALSE;
    init.DmaAddressWidth = 32;
    init.SupportedPortWidths = DMA_8_BIT_PORT_WIDTH | DMA_16_BIT_PORT_WIDTH | DMA_32_BIT_PORT_WIDTH;
    init.MinimumTransferUnit = 1;
    init.MinimumRequestLine = 6;
    init.MaximumRequestLine = 26;
    init.GeneratesInterrupt = TRUE;
    init.Gsi = SUNXI_DMA_GSIV;
    init.InterruptPolarity = InterruptActiveHigh;
    init.InterruptMode = LevelSensitive;
    init.InternalData = &BootController;
    init.InternalDataSize = sizeof(BootController);
    init.Operations = &Operations;
    status = RegisterResourceDescriptor(handle, group, descriptor, &init);

    for (ULONG i = 0; NT_SUCCESS(status) && i < config.ChannelCount; ++i) {
        CSRT_RESOURCE_DESCRIPTOR_HEADER channelDescriptor = {
            sizeof(channelDescriptor), CSRT_RD_TYPE_DMA, CSRT_RD_SUBTYPE_DMA_CHANNEL, 1024u + i
        };
        DMA_CHANNEL_INITIALIZATION_BLOCK channelInit = {0};
        INITIALIZE_DMA_CHANNEL_HEADER(&channelInit);
        channelInit.ControllerId = init.ControllerId;
        channelInit.ChannelNumber = i;
        channelInit.CommonBufferLength = SUNXI_DMA_MAX_LLI * sizeof(SUNXI_LLI);
        status = RegisterResourceDescriptor(handle, group, &channelDescriptor, &channelInit);
    }
    return status;
}
