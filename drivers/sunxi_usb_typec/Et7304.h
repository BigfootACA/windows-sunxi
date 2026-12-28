/* SPDX-License-Identifier: GPL-2.0-or-later */
// RADXA310 board binding. Firmware retains an existing sink contract across handoff.
extern "C" NTSTATUS EtValidateFirmware(WDFDEVICE device, BOOLEAN *passive);
EVT_WDF_DEVICE_D0_EXIT EtD0Exit;

static NTSTATUS EtInitialize(PDEVICE_CONTEXT context)
{
    // radxa/allwinner-bsp 65cfe558, tcpci_et7304.c, et7304_init().
    // Do not issue a software reset: the boot supply can be an active sink.
    // Keep ALERT_MASK muted until EvtInterruptEnable runs after
    // UcmTcpciPortControllerStart so a pending boot alert cannot enter
    // OnInterruptPassiveIsr with a NULL or unstarted PortController.
    // W1C stale latched event bits (excluding live CC/Power status) before
    // unmasking so pre-Dx TX/RX/fault alerts do not reach a fresh PortController.
    struct Setting { UINT8 reg; UINT8 size; UINT8 data[2]; };
    Setting settings[] = {{0x9b,1,{0x2a,0}}, {0xa1,1,{15,0}},
                          {0xa2,1,{4,0}}, {0xa3,2,{0x4a,0x01}},
                          {ALERT_MASK,2,{0x00,0x00}},
                          {ALERT,2,{static_cast<UINT8>(TCPCI_ALERT_STALE_CLEAR_MASK & 0xFFu),
                                    static_cast<UINT8>(TCPCI_ALERT_STALE_CLEAR_MASK >> 8)}},
                          {POWER_STATUS_MASK,1,{TCPCI_POWER_STATUS_MASK_ENABLED,0}},
                          {FAULT_STATUS_MASK,1,{TCPCI_FAULT_STATUS_MASK_ENABLED,0}}};
    for (auto& setting : settings) {
        NTSTATUS status = I2CWriteSynchronously(context, I2CRequestSourceClient,
            setting.reg, setting.data, setting.size);
        if (!NT_SUCCESS(status)) return status;
    }
    return STATUS_SUCCESS;
}
