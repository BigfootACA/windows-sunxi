/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pcie_hw.h"

bool SunxiPcieHwValidMsiRange(uint64_t base, uint64_t count)
{
    return count && count <= DWC_MSI_BANKS * 32 && base >= 32 && base <= 1020 - count;
}

/* The receiver decodes the low byte. Expand the slot back into the MADT
 * range, including frames that cross a 256-ID boundary. */
uint32_t SunxiPcieHwMsiId(uint32_t first, uint32_t bank, uint32_t bit)
{
    return first + ((32u * bank + bit - first) & 255u);
}

uint32_t SunxiPcieHwMsiMask(uint32_t first, uint32_t count, uint32_t bank)
{
    uint32_t mask = 0;
    if (bank >= DWC_MSI_BANKS || !SunxiPcieHwValidMsiRange(first, count)) return 0;
    for (uint32_t bit = 0; bit < 32; ++bit)
        if (SunxiPcieHwMsiId(first, bank, bit) - first < count) mask |= 1u << bit;
    return mask;
}

void SunxiPcieHwInitRootComplex(const SUNXI_PCIE_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;

    /* Enable DBI RO write-enable briefly to configure root port bus numbers */
    uint32_t misc = io->Read32(io->Context, DWC_MISC_CONTROL_1);
    io->Write32(io->Context, DWC_MISC_CONTROL_1, misc | DWC_MISC_DBI_RO_WR_EN);

    /* Primary=0, Secondary=1, Subordinate=255 */
    io->Write32(io->Context, DWC_PCI_BUS_NUMBERS, 0x00FF0100u);

    /* Enable IO + Memory + Bus Master */
    uint32_t cmd = io->Read32(io->Context, DWC_PCI_COMMAND);
    io->Write32(io->Context, DWC_PCI_COMMAND,
                cmd | DWC_PCI_CMD_IO_EN | DWC_PCI_CMD_MEM_EN | DWC_PCI_CMD_BUS_MASTER);

    io->Write32(io->Context, DWC_MISC_CONTROL_1, misc & ~DWC_MISC_DBI_RO_WR_EN);

    /* Start LTSSM link training */
    uint32_t ltssm = io->Read32(io->Context, SUNXI_PCIE_APP_LTSSM_CTRL);
    io->Write32(io->Context, SUNXI_PCIE_APP_LTSSM_CTRL, ltssm | SUNXI_PCIE_APP_LTSSM_EN);
}

void SunxiPcieHwSetupMsi(const SUNXI_PCIE_HW_IO *io, uint64_t msiTargetPhys, uint32_t enableMask)
{
    if (!io || !io->Write32) return;
    io->Write32(io->Context, DWC_MSI_ADDR_LO, (uint32_t)(msiTargetPhys & 0xFFFFFFFFULL));
    io->Write32(io->Context, DWC_MSI_ADDR_HI, (uint32_t)(msiTargetPhys >> 32));
    io->Write32(io->Context, DWC_MSI_INTR0_STATUS, 0xFFFFFFFFu);
    io->Write32(io->Context, DWC_MSI_INTR0_MASK, ~enableMask);
    io->Write32(io->Context, DWC_MSI_INTR0_ENABLE, enableMask);
}

void SunxiPcieHwQuiesceMsi(const SUNXI_PCIE_HW_IO *io)
{
    if (!io || !io->Write32) return;
    io->Write32(io->Context, DWC_MSI_INTR0_ENABLE, 0u);
    io->Write32(io->Context, DWC_MSI_INTR0_MASK, 0xFFFFFFFFu);
    io->Write32(io->Context, DWC_MSI_INTR0_STATUS, 0xFFFFFFFFu);
}

void SunxiPcieHwQueryLink(const SUNXI_PCIE_HW_IO *io, SUNXI_PCIE_LINK_INFO *info)
{
    if (!io || !io->Read32 || !info) return;
    info->VendorDeviceId = io->Read32(io->Context, DWC_PCI_VENDOR_DEVICE_ID);
    info->ClassRevision  = io->Read32(io->Context, DWC_PCI_CLASS_REVISION);

    uint32_t appStat = io->Read32(io->Context, SUNXI_PCIE_APP_LINK_STAT);
    info->LinkUp = ((appStat & (SUNXI_PCIE_LINK_STAT_RDLH_UP | SUNXI_PCIE_LINK_STAT_XMLH_UP)) ==
                    (SUNXI_PCIE_LINK_STAT_RDLH_UP | SUNXI_PCIE_LINK_STAT_XMLH_UP));

    uint32_t lnk = io->Read32(io->Context, DWC_PCIE_LINK_CTL_STATUS) >> 16;
    info->LinkSpeed = lnk & 0xFu;
    info->LinkWidth = (lnk >> 4) & 0x3Fu;
}

void SunxiPcieHwProgramOutboundAtu(
    const SUNXI_PCIE_HW_IO *io,
    uint32_t region,
    uint32_t type,
    uint64_t cpuBase,
    uint64_t pciTarget,
    uint32_t sizeBytes)
{
    if (!io || !io->Write32 || region >= 16u || sizeBytes == 0u) return;
    uint32_t base = DWC_IATU_OUTBOUND_BASE(region);
    uint64_t limit = cpuBase + (uint64_t)sizeBytes - 1ULL;

    io->Write32(io->Context, base + DWC_IATU_LOWER_BASE, (uint32_t)(cpuBase & 0xFFFFFFFFULL));
    io->Write32(io->Context, base + DWC_IATU_UPPER_BASE, (uint32_t)(cpuBase >> 32));
    io->Write32(io->Context, base + DWC_IATU_LIMIT, (uint32_t)(limit & 0xFFFFFFFFULL));
    io->Write32(io->Context, base + DWC_IATU_LOWER_TARGET, (uint32_t)(pciTarget & 0xFFFFFFFFULL));
    io->Write32(io->Context, base + DWC_IATU_UPPER_TARGET, (uint32_t)(pciTarget >> 32));
    io->Write32(io->Context, base + DWC_IATU_REGION_CTRL1, type & 0x1Fu);
    io->Write32(io->Context, base + DWC_IATU_REGION_CTRL2, DWC_IATU_CTRL2_ENABLE);
}

uint32_t SunxiPcieHwMakeCfgTarget(uint8_t bus, uint8_t dev, uint8_t func)
{
    return ((uint32_t)bus << 24) | ((uint32_t)(dev & 0x1Fu) << 19) | ((uint32_t)(func & 0x7u) << 16);
}

uint32_t SunxiPcieHwAckMsi(const SUNXI_PCIE_HW_IO *io)
{
    return SunxiPcieHwAckBank(io, 0, 0xffffffffu);
}

uint32_t SunxiPcieHwAckBank(const SUNXI_PCIE_HW_IO *io, uint32_t bank, uint32_t mask)
{
    if (!io || !io->Read32 || !io->Write32 || bank >= DWC_MSI_BANKS) return 0u;
    uint32_t reg = DWC_MSI_INTR0_STATUS + bank * DWC_MSI_STRIDE;
    uint32_t st = io->Read32(io->Context, reg) & mask;
    if (st != 0u) {
        io->Write32(io->Context, reg, st);
        (void)io->Read32(io->Context, reg);
    }
    return st;
}

uint8_t SunxiPcieHwFindCap(const SUNXI_PCIE_HW_IO *io, uint8_t capId)
{
    if (!io || !io->Read32 || capId == 0u) return 0u;
    uint8_t ptr = (uint8_t)(io->Read32(io->Context, DWC_PCI_CAP_PTR) & 0xFCu);
    for (uint32_t guard = 0u; guard < 48u && ptr >= 0x40u; ++guard) {
        uint32_t hdr = io->Read32(io->Context, ptr);
        uint8_t id = (uint8_t)(hdr & 0xFFu);
        if (id == capId) return ptr;
        ptr = (uint8_t)((hdr >> 8) & 0xFCu);
    }
    return 0u;
}
