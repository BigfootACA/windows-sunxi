# Installation Guide

> English | [中文](../zh/install.md)

Back to [README](../../README.md).

> [!WARNING]
> **Active Development**: Both `edk2-sunxi` and `windows-sunxi` are under active development. Back up important data before modifying onboard storage, and keep USB FEL recovery available.

## Prerequisites

1. **UEFI firmware**: Download the matching board firmware bundle from [edk2-sunxi Releases (`dev`)](https://github.com/BigfootACA/edk2-sunxi/releases/tag/dev) (or build it from source).
2. **Driver bundle**: Download `windows-sunxi-arm64-drivers-<YY.MM.DD.NN>.7z` from [windows-sunxi Releases (`dev`)](https://github.com/BigfootACA/windows-sunxi/releases/tag/dev) and extract it (`drivers/`, `tools/`, `ClassFunRootCA.cer`, `sunxi-test-signing.cer`, `LICENSE`, `licenses/`).
3. **Windows on ARM64 installation media**: An official Windows 11 on ARM64 ISO or WIM (`install.wim` / `install.esd`).
4. **Deployment tool on the host**:
   - **Linux (recommended)**: [Droid-VM/wintool](https://github.com/Droid-VM/wintool) — native tool for deploying Windows images, creating BCD/boot files, injecting drivers, importing certificates, and enabling test signing directly on Linux.
   - **Windows**: Built-in `diskpart`, `DISM`, `bcdboot`, and `bcdedit` (or `pnputil` for online updates).

---

## Method 1: Flashing Directly to the Device (Cable / USB Mass Storage)

Recommended when installing Windows onto onboard UFS or eMMC storage.

### 1. Flash `edk2-sunxi` via USB FEL

Put the device into USB FEL mode and boot or flash `edk2-sunxi` to the target boot medium.

For board-specific FEL commands, boot media offsets, and flashing instructions, follow the **[edk2-sunxi Installation Guide](https://github.com/BigfootACA/edk2-sunxi/blob/main/docs/en/install.md)**.

### 2. Boot into EDK II USB Mass Storage Mode

1. Power on or reset the board into `edk2-sunxi` UEFI.
2. Connect the board's USB OTG port to your host computer.
3. Open **USB Storage Device** in UEFI (press hotkey `m` during boot, select **USB Storage Device** from the UEFI Boot Manager, or run `UsbStorageDeviceApp` from the UEFI Shell) and expose the target onboard storage (UFS / eMMC / SD) to the host.

### 3. Partition the Disk and Install Windows + Drivers on the Host

Once the device appears as a block device on your host:

1. **Create a GPT partition layout**, leaving the reserved firmware region (`0 – 16 MiB`, i.e., start the first partition at **16 MiB / sector 32768** or later) untouched so `BOOT0`, `boot_package.fex`, and optional OP-TEE storage are never overwritten:
   - **EFI System Partition (ESP)**: FAT32 (e.g., 260 MiB – 512 MiB)
   - **Windows system partition**: NTFS (remaining space)
2. **Deploy Windows and inject `windows-sunxi` drivers**:
   - **On Linux (recommended)**: Use **[Droid-VM/wintool](https://github.com/Droid-VM/wintool)** to apply the Windows ARM64 image to the NTFS partition, populate the ESP boot files, inject `drivers/` from the extracted driver archive, import `ClassFunRootCA.cer` (Root CA) and `sunxi-test-signing.cer`, and enable Windows test signing (`testsigning on`) in the BCD store.
   - **On Windows**: Apply `install.wim` via `dism /Apply-Image`, create UEFI boot files via `bcdboot <WinDrive>:\Windows /s <EspDrive>: /f UEFI`, enable test signing (`bcdedit /store <EspDrive>:\EFI\Microsoft\Boot\BCD /set {default} testsigning on`), inject all drivers with `dism /Image:<WinDrive>:\ /Add-Driver /Driver:<extracted>\drivers /Recurse /ForceUnsigned`, and import `ClassFunRootCA.cer` into Local Machine **Trusted Root Certification Authorities** (`Root`) plus `sunxi-test-signing.cer` into **Trusted Publishers** (`TrustedPublisher`).
3. Safely eject the USB Mass Storage device on the host, exit `USB Storage Device` in UEFI, and reboot into Windows.

---

## Method 2: Building an Offline Disk Image

Recommended when preparing a microSD card, removable storage, or a reusable raw `.img` file on a host computer.

### 1. Create the Disk Image and Partition Table

Create a raw image file of the desired size (or target an SD card / block device directly) and write a **GPT** partition table:

- **Important**: Start the first partition at **>= 16 MiB** (sector `32768`, 512-byte sectors) so the firmware slots (`BOOT0` and `boot_package.fex`, occupying offsets within `0 – 15.5 MiB`) remain outside all partitions.
- Create:
  - **Partition 1 (ESP)**: EFI System Partition (`FAT32`, e.g., 260 MiB – 512 MiB)
  - **Partition 2 (Windows)**: Microsoft Basic Data (`NTFS`, remaining space)

### 2. Write `edk2-sunxi` to the Target Disk / Image

Write the board's `edk2-sunxi` firmware slots (`BOOT0` and `boot_package.fex`) to the reserved region at the beginning of the disk or raw image without disturbing the GPT header or partitions (for example using `flash.sh` or the offsets listed in `edk2-sunxi`).

See the **[edk2-sunxi Installation Guide](https://github.com/BigfootACA/edk2-sunxi/blob/main/docs/en/install.md)** for exact per-medium offsets (`sd`, `emmc`, `ufs`, `spinor`) and commands.

### 3. Format Partitions, Deploy Windows, and Install Drivers

1. Format the ESP partition as **FAT32** and the Windows partition as **NTFS** (attach the raw image with `losetup -Pf` on Linux if working on an image file).
2. Deploy Windows on ARM64 and inject `windows-sunxi`:
   - **On Linux (recommended)**: Use **[Droid-VM/wintool](https://github.com/Droid-VM/wintool)** to deploy the Windows ARM64 image, configure UEFI boot files + `testsigning on`, import `ClassFunRootCA.cer` (Root CA) and `sunxi-test-signing.cer`, and inject all `drivers/` from the extracted driver archive.
   - **On Windows**: Mount the partitions, apply `install.wim` with `dism`, generate UEFI boot files with `bcdboot`, set `testsigning on` in the ESP BCD store, inject `drivers/` with `dism /Add-Driver /Recurse /ForceUnsigned`, and ensure `ClassFunRootCA.cer` is trusted in `LocalMachine\Root` (and `sunxi-test-signing.cer` in `LocalMachine\TrustedPublisher`).
3. Sync and detach the image / eject the card, flash the `.img` to your target medium if built as a file, and boot the board.

---

## Updating Drivers on an Already-Running System

Once Windows is running (with `testsigning on`, `ClassFunRootCA.cer` trusted in Local Machine **Trusted Root Certification Authorities**, and `sunxi-test-signing.cer` in **Trusted Publishers**), you can import certificates if needed and update drivers online from an elevated terminal:

```powershell
certutil -addstore -f Root <extracted>\ClassFunRootCA.cer
certutil -addstore -f TrustedPublisher <extracted>\sunxi-test-signing.cer
pnputil /add-driver <extracted>\drivers\*.inf /subdirs /install
```
