/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_PCIE_HW_H
#define SUNXI_PCIE_HW_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#endif
#else
#include <stdbool.h>
#include <stdint.h>
#endif

/* Allwinner A733 (sun60iw2) DesignWare PCIe v300 RC (DBI 0x06000000/0x480000) */
#define SUNXI_PCIE_DBI_SIZE            0x480000u
#define SUNXI_PCIE_IATU_OFFSET         0x300000u
#define SUNXI_PCIE_APP_OFFSET          0x400000u

/* Standard PCIe DBI config registers (offset 0x000..0xFFF) */
#define DWC_PCI_VENDOR_DEVICE_ID       0x0000u
#define DWC_PCI_COMMAND                0x0004u
#define DWC_PCI_CLASS_REVISION         0x0008u
#define DWC_PCI_BUS_NUMBERS            0x0018u
#define DWC_PCI_CAP_PTR                0x0034u
#define DWC_PCIE_LINK_CAP              0x007Cu
#define DWC_PCIE_LINK_CTL_STATUS       0x0080u
#define DWC_PORT_LINK_CTRL             0x0710u
#define DWC_MISC_CONTROL_1             0x08BCu
#define DWC_MSI_ADDR_LO                0x0820u
#define DWC_MSI_ADDR_HI                0x0824u
#define DWC_MSI_INTR0_ENABLE           0x0828u
#define DWC_MSI_INTR0_MASK             0x082Cu
#define DWC_MSI_INTR0_STATUS           0x0830u

#define DWC_MISC_DBI_RO_WR_EN          (1u << 0)
#define DWC_PCI_CMD_IO_EN              (1u << 0)
#define DWC_PCI_CMD_MEM_EN             (1u << 1)
#define DWC_PCI_CMD_BUS_MASTER         (1u << 2)

/* Unrolled iATU outbound region registers (+0x300000 + region*0x200) */
#define DWC_IATU_OUTBOUND_BASE(r)      (SUNXI_PCIE_IATU_OFFSET + ((r) * 0x200u))
#define DWC_IATU_REGION_CTRL1          0x00u
#define DWC_IATU_REGION_CTRL2          0x04u
#define DWC_IATU_LOWER_BASE            0x08u
#define DWC_IATU_UPPER_BASE            0x0Cu
#define DWC_IATU_LIMIT                 0x10u
#define DWC_IATU_LOWER_TARGET          0x14u
#define DWC_IATU_UPPER_TARGET          0x18u

#define DWC_IATU_TYPE_MEM              0x00u
#define DWC_IATU_TYPE_IO               0x02u
#define DWC_IATU_TYPE_CFG0             0x04u
#define DWC_IATU_TYPE_CFG1             0x05u
#define DWC_IATU_CTRL2_ENABLE          (1u << 31)

/* Allwinner App registers (+0x400000) */
#define SUNXI_PCIE_APP_LTSSM_CTRL      (SUNXI_PCIE_APP_OFFSET + 0x000u)
#define SUNXI_PCIE_APP_LINK_STAT       (SUNXI_PCIE_APP_OFFSET + 0x004u)
#define SUNXI_PCIE_APP_INT_STS         (SUNXI_PCIE_APP_OFFSET + 0x010u)
#define SUNXI_PCIE_APP_LTSSM_EN        (1u << 0)
#define SUNXI_PCIE_LINK_STAT_RDLH_UP   (1u << 4)
#define SUNXI_PCIE_LINK_STAT_XMLH_UP   (1u << 0)

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t value);
} SUNXI_PCIE_HW_IO;

typedef struct {
    uint32_t VendorDeviceId;
    uint32_t ClassRevision;
    uint32_t LinkSpeed;   /* Gen1=1, Gen2=2, Gen3=3 */
    uint32_t LinkWidth;   /* x1, x2, x4 */
    bool     LinkUp;
} SUNXI_PCIE_LINK_INFO;

void SunxiPcieHwInitRootComplex(const SUNXI_PCIE_HW_IO *io);
bool SunxiPcieHwValidMsiRange(uint64_t base, uint64_t count);
#define DWC_MSI_BANKS 8u
#define DWC_MSI_STRIDE 12u
uint32_t SunxiPcieHwMsiMask(uint32_t first, uint32_t count, uint32_t bank);
uint32_t SunxiPcieHwMsiId(uint32_t first, uint32_t bank, uint32_t bit);
uint32_t SunxiPcieHwAckBank(const SUNXI_PCIE_HW_IO *io, uint32_t bank, uint32_t mask);
void SunxiPcieHwSetupMsi(const SUNXI_PCIE_HW_IO *io, uint64_t msiTargetPhys, uint32_t enableMask);
void SunxiPcieHwQuiesceMsi(const SUNXI_PCIE_HW_IO *io);
void SunxiPcieHwQueryLink(const SUNXI_PCIE_HW_IO *io, SUNXI_PCIE_LINK_INFO *info);
void SunxiPcieHwProgramOutboundAtu(
    const SUNXI_PCIE_HW_IO *io,
    uint32_t region,
    uint32_t type,
    uint64_t cpuBase,
    uint64_t pciTarget,
    uint32_t sizeBytes);
uint32_t SunxiPcieHwMakeCfgTarget(uint8_t bus, uint8_t dev, uint8_t func);
uint32_t SunxiPcieHwAckMsi(const SUNXI_PCIE_HW_IO *io);
/* Walks standard PCI capability list in DBI and returns offset (0 if not found). */
uint8_t SunxiPcieHwFindCap(const SUNXI_PCIE_HW_IO *io, uint8_t capId);

#endif
