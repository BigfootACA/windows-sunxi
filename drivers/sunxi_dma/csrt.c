/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dma.h"

#pragma pack(push, 1)
typedef struct {
    USHORT Version;
    USHORT Length;
    ULONG Flags;
    ULONGLONG MmioBase;
    ULONG MmioBytes;
    ULONG Gsiv;
    USHORT OwnedMask;
    UCHAR Channels;
    UCHAR Requests;
    UCHAR PayloadBits;
    UCHAR LliBits;
    UCHAR Trigger;
    UCHAR Polarity;
    ULONG MaxBlock;
    ULONG IpRevision;
} SUNXI_DMA_SHARED;
#pragma pack(pop)

C_ASSERT(sizeof(CSRT_RESOURCE_GROUP_HEADER) == 24);
C_ASSERT(sizeof(CSRT_RESOURCE_DESCRIPTOR_HEADER) == 12);
C_ASSERT(sizeof(SUNXI_DMA_SHARED) == 40);

NTSTATUS SunxiDmaReadResources(const CSRT_RESOURCE_GROUP_HEADER *group,
    SIZE_T bytes, SUNXI_DMA_CONFIG *config)
{
    SUNXI_DMA_SHARED shared;
    CSRT_RESOURCE_DESCRIPTOR_HEADER descriptor;
    if (!group || !config || bytes != sizeof(*group) + sizeof(shared) + sizeof(descriptor) ||
        group->Length != bytes || group->SharedInfoLength != sizeof(shared) ||
        group->VendorId != SUNXI_DMA_VENDOR || group->DeviceId != SUNXI_DMA_DEVICE ||
        group->SubvendorId || group->SubdeviceId || group->Revision != 1 || group->Instance)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    const UCHAR *raw = (const UCHAR *)(group + 1);
    RtlCopyMemory(&shared, raw, sizeof(shared));
    RtlCopyMemory(&descriptor, raw + sizeof(shared), sizeof(descriptor));

    if (shared.Version != 1 || shared.Length != sizeof(shared) || shared.Flags ||
        shared.MmioBase != SUNXI_DMA_MMIO || shared.MmioBytes != SUNXI_DMA_MMIO_BYTES ||
        shared.Gsiv != SUNXI_DMA_GSIV || !shared.OwnedMask || shared.Channels != SUNXI_DMA_CHANNELS ||
        shared.Requests != SUNXI_DMA_DRQ_COUNT || shared.PayloadBits != 32 || shared.LliBits != 32 ||
        shared.Trigger || shared.Polarity || shared.MaxBlock != SUNXI_DMA_MAX_BLOCK ||
        shared.IpRevision != SUNXI_DMA_IP || descriptor.Length != sizeof(descriptor) ||
        descriptor.Type != CSRT_RD_TYPE_DMA || descriptor.Subtype != CSRT_RD_SUBTYPE_DMA_CONTROLLER ||
        descriptor.Uid)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    config->OwnedMask = shared.OwnedMask;
    config->ChannelCount = 0;
    for (ULONG index = 0; index < SUNXI_DMA_CHANNELS; ++index) {
        if (shared.OwnedMask & (1u << index)) ++config->ChannelCount;
    }
    return STATUS_SUCCESS;
}
