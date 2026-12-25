# `aicsemi_aic8800` — AICSemi AIC8800 Wi-Fi / Bluetooth Chipset Driver Status Matrix

> [中文](../../zh/status/aicsemi_aic8800.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/aicsemi_aic8800/`](../../../drivers/aicsemi_aic8800/) |
| **Hardware ID / Binding** | USB\VID_A69C&PID_8D80 (firmware loader), USB\VID_A69C&PID_8D81&MI_02 (Wi-Fi function) |
| **Windows Setup Class** | System (firmware loader) + Net (Wi-Fi) |
| **Driver Model** | KMDF USB firmware loader + WiFiCx wireless driver |
| **Verification** | Board-verified on the FCU760K module of the Cubie A7Z (AIC8800D80, USB, one antenna); no hardware is available for the other chips and buses |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| USB firmware download (`PID_8D80`) | ✅ | AIC8800D80; all six USB firmware files are fetched and SHA-256 verified at build time (`tools/fetch-aic8800-fw.ps1`) and bundled into `aic8800_usb_boot` |
| Wi-Fi 5 connection (WPA2) | ✅ | Measured on the local network: 16.6–26.8 MB/s down, 13.6–15.2 MB/s up |
| Wi-Fi 6 | 🟡 | Connects; upload is about 15–20 % faster, download is undecided; off by default (`Wifi6`) |
| WPA3 | 🚧 | Connects with WPA3 to a mixed WPA2/WPA3 network on the Cubie A7Z, including about 24 minutes of continuous transfers; a WPA3-only network (2.4 GHz) works as well; a wrong password is refused with 802.11 status 15 and the PC returns to its network by itself (1.0.0.95), but Windows still calls the network "not available"; off by default (`Security`=2) |
| Wi-Fi Direct | 🚧 | Pairing, transfers in both directions and repeated sessions pass with two Android devices, also without a router link and with both connected at once; on in the package (`WifiDirect`=1) |
| Mobile hotspot | 🚧 | WPA2, two devices online at the same time; WPA3 and mixed WPA2/WPA3 (`DirectSae`=1) work on 5 GHz and 2.4 GHz, protected management frames included, and two devices downloaded for an hour without a break; the hotspot is on in the package (`WifiDirect`=1), WPA3 for it is off by default |
| Bluetooth | 🚧 | Pairing, file transfer and receiving music pass; voice calls are not verified |
| SDIO / PCIe buses | 🟡 | Pass simulated tests on the host only, no hardware available |

## Firmware Files and Packaging

The firmware loader and the Wi-Fi driver are one file, `aic8800.sys`, installed by three INFs: `aic8800_usb_boot.inf` (firmware download), `aic8800_wifi.inf` (Wi-Fi) and the optional `aic8800_bt_idle.inf` (only for wake on wireless LAN, without a driver file).

None of the firmware binaries are tracked in git. CI release builds and local source builds run `tools/fetch-aic8800-fw.ps1` to download and SHA-256 verify all six AIC8800D80 USB firmware files and bundle them into `aic8800_usb_boot`: `fw_adid_8800d80_u02.bin` is fetched from `linux-firmware` under `LICENSE.aic` (which applies only to that file), while the five USB runtime/patch blobs (`fmacfw_*`, `fw_patch_*`) are fetched from `radxa-pkg/aic8800` and have no explicit redistribution license found (the files of the same names in `linux-firmware` are a different build with different hashes and are not covered by `LICENSE.aic` for these binaries). If any file is omitted in a custom build, the driver also checks `%DriverData%\ClassFun\AIC8800\usb` (normally `C:\Windows\System32\drivers\DriverData\ClassFun\AIC8800\usb`) every 3 seconds and accepts only files matching the exact sizes and SHA-256 values below.

| File | Bytes | SHA-256 |
|---|---|---|
| `fw_adid_8800d80_u02.bin` | 1708 | `a526cbd02fcdc495f049f3ad6b5933cb08cd984b16790c716a060d582fee1a56` |
| `fmacfw_8800d80_u02.bin` | 358072 | `23f2bed2ac0e8f7bda8f36df7defd30d9b928c97867f6f0f01f28d89dd78d670` |
| `fmacfw_8800d80_h_u02.bin` | 358640 | `c5c8c774dfae93aed71f8da7489e35159192135e4929591ea8a945b76deba6bd` |
| `fw_patch_8800d80_u02.bin` | 32700 | `f0e2f5bbc17bc327ca7f1574ff55370dfd863d931514347bb4abc18a74f6218f` |
| `fw_patch_8800d80_u02_ext0.bin` | 16136 | `ca738f5ea5aca6021c4f48b60ff35e835dfdaf072a8490e3ba8ba0a42440e3e5` |
| `fw_patch_table_8800d80_u02.bin` | 1384 | `9decb77435b7e9713e33e32da483d683b7329ed93b672b2d1b134031d7da5f67` |

A chip needs only one of the two `fmacfw` files (the H variant uses the one with `_h_`); both are bundled. While any required file is missing or invalid, the device stays started and keeps waiting, and the ETW provider `Aic8800Boot` (`{4963009d-9eaa-4da1-878f-70183cef27a2}`) records which file and why.

## Known Limitations & Notes

- Wi-Fi Direct and the mobile hotspot need 5 as `NumberOfNetworkInterfaces`, which the package sets; Windows therefore lists some more WLAN adapters as "Not Present", which is normal. The value applies only when the driver is installed. To turn both off, set the device parameter `WifiDirect` to 0; the package does not change a value that is already there.
- When the router link drops, the hotspot moves from 5 GHz to 2.4 GHz; some devices do not follow and have to reconnect.
- Without a router link the driver does not know the country and never transmits first on 5 GHz; only a 2.4 GHz hotspot starts then, and one that asks for 5 GHz fails to start.
- With the router on 5 GHz and the hotspot set to 2.4 GHz, the chip serves two channels in turns: a client downloads at about 1.0 to 1.3 MB/s. With "Any available" the hotspot uses the channel of the router and reaches about 9 MB/s.
- Use it together with a recent `sunxi_ehci` from this repository (1.0.0.2 or later); older versions stop receiving under heavy traffic.
- With `Security`=2, Windows did not offer a roam from the WPA3 network to the WPA2 one of the same name in our test, although the profile allows it; the cause is not known.
- Roaming is verified on the Cubie A7Z: with the default settings it moves between the 5 GHz and 2.4 GHz networks of the same name, with a gap of about 0.4 s in the traffic. There is no 802.11r fast transition. Roaming also works while the hotspot is on; the hotspot then changes its channel once with each roam. In our test one client kept its connection throughout, while another could not follow the change and had to join again.
- When the chip firmware stops answering, the driver resets the USB port and loads the firmware again; Wi-Fi then reconnects by itself. Bluetooth on the same module is interrupted for a short time too. Verified on the Cubie A7Z by ignoring a firmware reply on purpose: it recovers when idle, during a download and during the start, about 13 to 19 seconds after the fault. There are at most 3 resets per hour; after that the device shows code 43 and has to be restarted by hand.
- A WPA3 hotspot needs `DirectSae`=1, which is off by default; in the mixed mode, a WPA2-only device and a WPA3 device were online at the same time on the Cubie A7Z (5 GHz).
- On USB, the firmware of the AIC8800D80 turns power save off by itself (confirmed on the Cubie A7Z by reading its state), and the driver cannot change that.
- Wake on wireless LAN (magic packet, 1.0.0.103) is off by default. It takes three things: `WakeOnLan`=1 in the device parameters of both the Wi-Fi function (`MI_02`) and the firmware download device (`PID_8D80`), and the extension package `aic8800_bt_idle.inf`, which makes Windows' own Bluetooth driver allow USB suspend as well; then the firmware has to be loaded again (restart the computer). Verified in Modern Standby on the Cubie A7Z: a magic packet wakes the device while the chip is suspended, and the driver recognises it and reports the wake reason to Windows. Remote Desktop and SSH stay reachable from the local network in standby. The display stays off, as Windows does in Modern Standby.
- With wake on wireless LAN enabled, little power is saved: the firmware does not filter packets, so each broadcast frame wakes the device for about 5 seconds. In a lab network with much broadcast the device was suspended for only about 0.2 to 0.3 seconds at a time. Multicast is filtered and the firmware answers ARP requests itself; broadcast cannot be filtered, because the receiver then drops the beacons too and the link ends after some 10 seconds. Only complete magic packets for this adapter are recognised; there are no other wake patterns.
