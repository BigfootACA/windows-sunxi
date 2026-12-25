/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include "aic_usb_transport.h"
#include "chip/aic_load.h"
#ifdef __cplusplus
extern "C" {
#endif
/*
 * Firmware files, for every bus. PASSIVE_LEVEL. Each file is looked for in the
 * directory of the calling driver's own package, and then in the folder of its
 * bus below AIC_FIRMWARE_FOLDER: usb, sdio or pcie, because the buses have
 * different files of the same name. That folder is created when it is missing,
 * and an administrator may copy files into it at any time. Only a file with the
 * size and the SHA-256 of the chip table is accepted, wherever it is.
 */
#define AIC_FIRMWARE_FOLDER "%DriverData%\\ClassFun\\AIC8800\\"
PCSTR AicFirmwareBus(UCHAR Bus);        // aic_bus; the name of its folder
PCSTR AicFirmwareState(NTSTATUS Status); // of a file, for a message

// The files for one aic_load(). Zero it first. Image is the callback of
// aic_load_ops with the set as its context; the bytes last until Close.
typedef struct {
    HANDLE Directories[2]; // package, folder; NULL when it cannot be opened
    NTSTATUS Folder;       // why the folder cannot
    UCHAR *Files[AIC_LOAD_IMAGE_MAX];
    ULONG Count;
    BOOLEAN Refused;       // a file is missing or not the right one
} AIC_FIRMWARE_SET;
VOID AicFirmwareOpen(WDFDEVICE Device, UCHAR Bus, AIC_FIRMWARE_SET *Set);
int AicFirmwareImage(void *Set, const aic_firmware *Firmware, const uint8_t **Bytes, uint32_t *Size, uint8_t Sha256[AIC_SHA256_SIZE]);
VOID AicFirmwareClose(AIC_FIRMWARE_SET *Set);

// What a chip needs. Count is 0 unless a load has ended for want of a file; then
// the chip has not been changed, and it can be loaded once Check returns TRUE.
typedef struct {
    UCHAR Bus;
    ULONG Count;
    struct {
        const aic_firmware *File;
        NTSTATUS Status;
        BOOLEAN Changed; // by the last look
    } Files[AIC_LOAD_IMAGE_MAX];
} AIC_FIRMWARE_LIST;
// Fills the list from a loader that has failed, and looks at the files.
VOID AicFirmwareList(WDFDEVICE Device, const aic_loader *Loader, AIC_FIRMWARE_LIST *List);
// Looks again at the files that were not good yet, without the chip. A changed
// state is reported to the debugger. The load itself reads and checks every file
// once more, so a file that is taken away after this only leads to a new list.
BOOLEAN AicFirmwareCheck(WDFDEVICE Device, AIC_FIRMWARE_LIST *List);

// The rest: PASSIVE_LEVEL, while nothing else uses the bus.

// For the driver of the running device. Some chips keep their product number and
// wait there for the firmware, or for settings after it; the others are not
// touched. Call it once per PrepareHardware, after AicUsbOpen and before a stream
// starts or the first message is sent. Each reply has AIC_LOAD_REPLY_MS, longer
// than the vendor's 4 s, and the whole at most two minutes. A failure may leave
// a chip that has to lose its power before the next try, except when Missing
// has files.
typedef struct {
    const aic_device_id *Id;
    UCHAR Revision;   // aic_loader.chip_id; 0 when nothing had to be loaded
    BOOLEAN HVariant; // for aic_start_radio
    AIC_FIRMWARE_LIST Missing;
} AIC_USB_CHIP;
NTSTATUS AicUsbPrepareChip(WDFDEVICE Device, AIC_USB *Bus, AIC_USB_CHIP *Chip);

// The common part. The caller provides the loader, which is large for a kernel
// stack, and finds the chip's revision in it afterwards.
NTSTATUS AicUsbLoad(WDFDEVICE Device, AIC_USB *Bus, const aic_device_id *Id, aic_loader *Loader, AIC_FIRMWARE_LIST *Missing);

// For the boot driver.
NTSTATUS AicBootSelected(WDFDEVICE Device, BOOLEAN *Selected);
NTSTATUS AicBootLoad(WDFDEVICE Device, AIC_USB *Bus, BOOLEAN *Attempted, AIC_FIRMWARE_LIST *Missing);
#ifdef __cplusplus
}
#endif
