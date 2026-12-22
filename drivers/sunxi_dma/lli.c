/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dma.h"

// A733 User Manual v1.00, Table 13-2 and sections 13.1.4.2, 17.1.8.
// SPI clients use byte accesses during bring-up. Only HDMI playback is
// routed to the I2S3 FIFO on A7Z. The array index is the HAL channel.
static const SUNXI_DMA_ENDPOINT Endpoints[] = {
    {23, 0x02540200, 0x02540300, 1},
    {24, 0x02541200, 0x02541300, 1},
    {25, 0x02542200, 0x02542300, 1},
    {26, 0x02543200, 0x02543300, 1},
    {6,  0x02535020, 0,          4},
};

const SUNXI_DMA_ENDPOINT *SunxiDmaFindEndpoint(ULONG request, ULONG channel)
{
    if (channel >= RTL_NUMBER_OF(Endpoints) || Endpoints[channel].Request != request)
        return NULL;
    return &Endpoints[channel];
}

static BOOLEAN RangeFits(ULONGLONG base, ULONG length, ULONGLONG last)
{
    return length && base <= last && length - 1 <= last - base;
}

NTSTATUS SunxiDmaValidateDescriptorTable(const SUNXI_LLI *table,
    ULONGLONG tableAddress, ULONG capacity)
{
    if (!table || ((ULONG_PTR)table & 3u) || !tableAddress ||
        (tableAddress & 3u) || !capacity || capacity > SUNXI_DMA_MAX_LLI)
        return STATUS_INVALID_PARAMETER;

    ULONG bytes = capacity * sizeof(*table);
    if (!RangeFits(tableAddress, bytes, MAXULONG)) return STATUS_INVALID_PARAMETER;

    ULONGLONG end = tableAddress + bytes;
    if (tableAddress < SUNXI_DMA_MMIO + SUNXI_DMA_MMIO_BYTES &&
        end > SUNXI_DMA_MMIO)
        return STATUS_CONFLICTING_ADDRESSES;

    // No slot in the advertised pool can share the hardware end-of-chain value.
    if (tableAddress <= SUNXI_DMA_END && end > SUNXI_DMA_END &&
        (SUNXI_DMA_END - tableAddress) % sizeof(*table) == 0)
        return STATUS_CONFLICTING_ADDRESSES;
    return STATUS_SUCCESS;
}

static ULONG PortConfig(ULONG request, UCHAR width, BOOLEAN io)
{
    ULONG widthField = width == 4 ? 2u : (width == 2 ? 1u : 0u);
    return request | (widthField << 9) | (io ? (1u << 8) : 0u);
}

NTSTATUS SunxiDmaBuildChain(SUNXI_LLI *table, ULONGLONG tableAddress, ULONG capacity,
    PDMA_SCATTER_GATHER_LIST memory, ULONG request, ULONG channel, ULONGLONG device,
    BOOLEAN writeToDevice, BOOLEAN loop, ULONG payloadBits, SUNXI_DMA_TRANSFER *transfer)
{
    const SUNXI_DMA_ENDPOINT *endpoint = SunxiDmaFindEndpoint(request, channel);
    if (!endpoint || !memory || !transfer ||
        !memory->NumberOfElements || memory->NumberOfElements > capacity ||
        (payloadBits != 32 && payloadBits != 35))
        return STATUS_INVALID_PARAMETER;
    NTSTATUS status = SunxiDmaValidateDescriptorTable(table, tableAddress, capacity);
    if (!NT_SUCCESS(status)) return status;

    ULONG fifo = writeToDevice ? endpoint->TxFifo : endpoint->RxFifo;
    ULONG alignment = endpoint->Width - 1u;
    ULONGLONG last = (1ULL << payloadBits) - 1;
    if (!fifo || device != fifo) return STATUS_ACCESS_DENIED;

    ULONG count = 0, total = 0;
    for (ULONG i = 0; i < memory->NumberOfElements; ++i) {
        ULONGLONG address = (ULONGLONG)memory->Elements[i].Address.QuadPart;
        ULONG bytes = memory->Elements[i].Length;
        if (!RangeFits(address, bytes, last) || (address & alignment) ||
            (bytes & alignment) || bytes > MAXULONG - total)
            return STATUS_INVALID_PARAMETER;
        ULONGLONG end = address + bytes - 1;
        if ((address < tableAddress + capacity * sizeof(*table) && end >= tableAddress) ||
            (address < SUNXI_DMA_MMIO + SUNXI_DMA_MMIO_BYTES && end >= SUNXI_DMA_MMIO) ||
            (address < (ULONGLONG)fifo + endpoint->Width && end >= fifo))
            return STATUS_CONFLICTING_ADDRESSES;
        ULONG parts = 1u + (bytes - 1u) / SUNXI_DMA_MAX_BLOCK;
        if (parts > capacity - count) return STATUS_BUFFER_TOO_SMALL;
        total += bytes;
        count += parts;
    }

    // TRM DRQ 1 is DRAM in the CPUX domain; DRQ 0 denotes SRAM.
    ULONG memConfig = PortConfig(1, endpoint->Width, FALSE);
    ULONG ioConfig = PortConfig(request, endpoint->Width, TRUE);
    ULONG config = writeToDevice ? memConfig | (ioConfig << 16) : ioConfig | (memConfig << 16);
    ULONG index = 0;
    for (ULONG i = 0; i < memory->NumberOfElements; ++i) {
        ULONGLONG address = (ULONGLONG)memory->Elements[i].Address.QuadPart;
        ULONG left = memory->Elements[i].Length;
        while (left) {
            ULONG bytes = min(left, SUNXI_DMA_MAX_BLOCK);
            ULONGLONG source = writeToDevice ? address : fifo;
            ULONGLONG destination = writeToDevice ? fifo : address;
            SUNXI_LLI *lli = &table[index++];
            lli->Config = config;
            lli->Source = (ULONG)source;
            lli->Destination = (ULONG)destination;
            lli->Bytes = bytes;
            lli->Parameter = 8u | ((ULONG)(source >> 32) << 11) |
                ((ULONG)(destination >> 32) << 15);
            lli->Next = index < count ? (ULONG)(tableAddress + index * sizeof(*table)) :
                loop ? (ULONG)tableAddress : SUNXI_DMA_END;
            address += bytes;
            left -= bytes;
        }
    }

    KeMemoryBarrier();
    transfer->Count = count;
    transfer->TotalBytes = total;
    transfer->Loop = loop;
    return STATUS_SUCCESS;
}
