/* SPDX-License-Identifier: GPL-2.0-or-later */
// RADXA310 board binding. Firmware retains an existing sink contract across handoff.
extern "C" NTSTATUS EtValidateFirmware(WDFDEVICE device, BOOLEAN *passive);
EVT_WDF_DEVICE_D0_EXIT EtD0Exit;

static NTSTATUS EtInitialize(PDEVICE_CONTEXT context)
{
    // radxa/allwinner-bsp 65cfe558, tcpci_et7304.c, et7304_init().
    // Do not issue a software reset: the boot supply can be an active sink.
    // Without a reset the masks are whatever the firmware left (edk2 runs the
    // TCPC polled with all of them 0), so set the TCPCI reset values: with
    // ALERT_MASK 0 the alert line never asserts and UcmTcpciCx times out
    // waiting for e.g. the transmit result of a Hard Reset and fails the device.
    struct Setting { UINT8 reg; UINT8 size; UINT8 data[2]; };
    Setting settings[] = {{0x9b,1,{0x2a,0}}, {0xa1,1,{15,0}},
                          {0xa2,1,{4,0}}, {0xa3,2,{0x4a,0x01}},
                          {ALERT_MASK,2,{0xff,0x7f}},       // TCPCI reset value 0x7FFF
                          {POWER_STATUS_MASK,1,{0xff,0}},
                          {FAULT_STATUS_MASK,1,{0xff,0}}};
    for (auto& setting : settings) {
        NTSTATUS status = I2CWriteSynchronously(context, I2CRequestSourceClient,
            setting.reg, setting.data, setting.size);
        if (!NT_SUCCESS(status)) return status;
    }
    return STATUS_SUCCESS;
}
