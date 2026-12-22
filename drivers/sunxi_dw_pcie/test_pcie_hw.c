/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pcie_hw.h"

typedef struct {
    uint32_t dbi[0x400];
    uint32_t atu[0x40];
    uint32_t app[0x10];
} MOCK_PCIE;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_PCIE *m = (MOCK_PCIE *)ctx;
    if (off < 0x1000u) return m->dbi[off / 4u];
    if (off >= SUNXI_PCIE_IATU_OFFSET && off < SUNXI_PCIE_IATU_OFFSET + 0x100u)
        return m->atu[(off - SUNXI_PCIE_IATU_OFFSET) / 4u];
    if (off >= SUNXI_PCIE_APP_OFFSET && off < SUNXI_PCIE_APP_OFFSET + 0x40u)
        return m->app[(off - SUNXI_PCIE_APP_OFFSET) / 4u];
    return 0u;
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_PCIE *m = (MOCK_PCIE *)ctx;
    if (off >= DWC_MSI_INTR0_STATUS && off < DWC_MSI_INTR0_STATUS + DWC_MSI_BANKS * DWC_MSI_STRIDE &&
        (off - DWC_MSI_INTR0_STATUS) % DWC_MSI_STRIDE == 0) m->dbi[off / 4u] &= ~val;
    else if (off < 0x1000u) m->dbi[off / 4u] = val;
    else if (off >= SUNXI_PCIE_IATU_OFFSET && off < SUNXI_PCIE_IATU_OFFSET + 0x100u)
        m->atu[(off - SUNXI_PCIE_IATU_OFFSET) / 4u] = val;
    else if (off >= SUNXI_PCIE_APP_OFFSET && off < SUNXI_PCIE_APP_OFFSET + 0x40u)
        m->app[(off - SUNXI_PCIE_APP_OFFSET) / 4u] = val;
}

int main(void)
{
    MOCK_PCIE m;
    memset(&m, 0, sizeof(m));
    m.dbi[DWC_PCI_VENDOR_DEVICE_ID / 4u] = 0x55AA1F35u;
    m.dbi[DWC_PCI_CAP_PTR / 4u] = 0x40u;
    m.dbi[0x40u / 4u] = 0x00007001u; /* PM cap (0x01), next=0x70 */
    m.dbi[0x70u / 4u] = 0x0000B010u; /* PCIe cap (0x10), next=0xB0 */
    m.dbi[0xB0u / 4u] = 0x00000005u; /* MSI cap (0x05), next=0x00 */
    m.dbi[DWC_PCIE_LINK_CTL_STATUS / 4u] = ((1u << 4) | 2u) << 16; /* Gen2 x1 */
    m.app[(SUNXI_PCIE_APP_LINK_STAT - SUNXI_PCIE_APP_OFFSET) / 4u] =
        SUNXI_PCIE_LINK_STAT_RDLH_UP | SUNXI_PCIE_LINK_STAT_XMLH_UP;

    SUNXI_PCIE_HW_IO io = { &m, MockRead, MockWrite };
    SunxiPcieHwInitRootComplex(&io);
    assert(m.dbi[DWC_PCI_BUS_NUMBERS / 4u] == 0x00FF0100u);
    assert((m.dbi[DWC_PCI_COMMAND / 4u] & DWC_PCI_CMD_BUS_MASTER) != 0u);
    assert((m.app[0] & SUNXI_PCIE_APP_LTSSM_EN) != 0u);

    SUNXI_PCIE_LINK_INFO li;
    SunxiPcieHwQueryLink(&io, &li);
    assert(li.LinkUp && li.LinkSpeed == 2u && li.LinkWidth == 1u);
    assert(SunxiPcieHwFindCap(&io, 0x10u) == 0x70u);
    assert(SunxiPcieHwFindCap(&io, 0x05u) == 0xB0u);
    assert(SunxiPcieHwFindCap(&io, 0x11u) == 0u);

    assert(SunxiPcieHwValidMsiRange(256, 32));
    assert(SunxiPcieHwValidMsiRange(248, 40));
    assert(!SunxiPcieHwValidMsiRange(0, 32));
    assert(!SunxiPcieHwValidMsiRange(992, 32));
    assert(!SunxiPcieHwValidMsiRange(256, 257));
    assert(!SunxiPcieHwValidMsiRange(256, 0));
    assert(SunxiPcieHwMsiMask(248, 40, 7) == 0xff000000u);
    assert(SunxiPcieHwMsiMask(248, 40, 0) == 0xffffffffu);
    assert(SunxiPcieHwMsiMask(248, 40, 1) == 0);
    for (unsigned id = 248; id <= 287; ++id)
        assert(SunxiPcieHwMsiId(248, (id / 32) % 8, id % 32) == id);
    unsigned last = (DWC_MSI_INTR0_STATUS + 7 * DWC_MSI_STRIDE) / 4;
    m.dbi[last] = 0x81000001u;
    assert(SunxiPcieHwAckBank(&io, 7, 0xff000000u) == 0x81000000u);
    assert(m.dbi[last] == 1);
    SunxiPcieHwSetupMsi(&io, 0x150004000ULL, 0x0000FFFFu);
    assert(m.dbi[DWC_MSI_ADDR_LO / 4u] == 0x50004000u);
    assert(m.dbi[DWC_MSI_ADDR_HI / 4u] == 0x00000001u);
    assert(m.dbi[DWC_MSI_INTR0_ENABLE / 4u] == 0x0000FFFFu);
    m.dbi[DWC_MSI_INTR0_STATUS / 4u] = 0x8001u;
    assert(SunxiPcieHwAckMsi(&io) == 0x8001u);
    assert(SunxiPcieHwAckMsi(&io) == 0);
    SunxiPcieHwQuiesceMsi(&io);
    assert(m.dbi[DWC_MSI_INTR0_ENABLE / 4u] == 0u);

    SunxiPcieHwProgramOutboundAtu(&io, 0u, DWC_IATU_TYPE_CFG0, 0x30000000ULL,
                                  SunxiPcieHwMakeCfgTarget(1u, 0u, 0u), 0x1000u);
    assert(m.atu[DWC_IATU_REGION_CTRL2 / 4u] == DWC_IATU_CTRL2_ENABLE);

    printf("test_pcie_hw PASS\n");
    return 0;
}
