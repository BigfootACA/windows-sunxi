# Licenses and Third-Party Notices

This document summarizes the licenses and corresponding source locations for
the components distributed in `windows-sunxi` driver packages.

## `windows-sunxi` Kernel Drivers, UMDs, and Tools

- **License**: GNU General Public License v2.0 or later (`GPL-2.0-or-later`),
  see `LICENSE` in the root of this archive / repository.
- **Source**: <https://github.com/BigfootACA/windows-sunxi>

## Mesa Graphics User-Mode Drivers (`mesa-expej-windows`)

Included in `drivers/sunxi_gpu/` (`sunxi_gpu_umd*.dll`, `sunxi_gpu_wgl*.dll`,
`vulkan_powervr_mesa*.dll`):

- **License**: Primarily MIT, with components under Apache-2.0, BSL-1.0,
  SGI-B-2.0, and GPL-1.0-or-later / GPL-2.0-only. See `licenses/mesa/` for
  the full Mesa license overview (`license.rst`) and license texts.
- **Modified source (fork)**: <https://github.com/BigfootACA/mesa-expej-windows>
  (submodule `external/mesa`, commit `118b9f018a5770228c552aad0447257e01d03013`)
- **Upstream Mesa**: <https://gitlab.freedesktop.org/mesa/mesa>

## `dxbc-spirv` and `dxil-spirv` Shader Translators

Statically linked into the Direct3D user-mode graphics drivers:

- **`dxbc-spirv`**: MIT / zlib license, see `licenses/LICENSE.dxbc-spirv`.
  Modified source (fork): <https://github.com/Droid-VM/dxbc-spirv>
  (submodule `external/dxbc-spirv`, commit `33123f8b43315b5c8dd19045a7c939037ec24fa1`;
  upstream: <https://github.com/doitsujin/dxbc-spirv>)
- **`dxil-spirv`**: MIT license, see `licenses/LICENSE.dxil-spirv`.
  Source: <https://github.com/HansKristian-Work/dxil-spirv>
  (submodule `external/dxil-spirv`, commit `5544e4080ad9d13863be6c2809b627a183d99c6e`,
  patches in `patches/external-dxil-spirv/` of `windows-sunxi`)

## PowerVR GPU Firmware (`rogue_36.56.104.183_v1.fw`)

Included in `drivers/sunxi_gpu/`:

- **License**: Imagination Technologies redistributable firmware license, see
  `licenses/LICENSE.powervr` (and `drivers/sunxi_gpu/LICENSE.powervr`).
- **Upstream source**: <https://gitlab.freedesktop.org/imagination/linux-firmware>

## AIC8800D80 USB Firmware (`fw_adid_8800d80_u02.bin` and USB Runtime Blobs)

Included in the `aic8800_usb_boot` driver package, fetched and SHA-256 verified
at build time by `tools/fetch-aic8800-fw.ps1` (not tracked in git):

- **`fw_adid_8800d80_u02.bin`**: AIC semiconductor redistributable firmware
  license, see `drivers/aicsemi_aic8800/firmware/LICENSE.aic`
  (`licenses/LICENSE.aic`). Upstream source:
  <https://gitlab.com/kernel-firmware/linux-firmware> (`aic/aic8800d80/`).
  `LICENSE.aic` applies only to `fw_adid_8800d80_u02.bin`.
- **USB runtime/patch blobs** (`fmacfw_8800d80_u02.bin`,
  `fmacfw_8800d80_h_u02.bin`, `fw_patch_8800d80_u02.bin`,
  `fw_patch_8800d80_u02_ext0.bin`, `fw_patch_table_8800d80_u02.bin`):
  fetched from <https://github.com/radxa-pkg/aic8800>
  (`src/USB/driver_fw/fw/aic8800D80/`). **No explicit redistribution license
  was found** for these five files (`linux-firmware`'s `LICENSE.aic` does not
  cover them; the files of the same names in `linux-firmware` are a different
  build with different SHA-256 digests). See
  `docs/en/status/aicsemi_aic8800.md` for sizes and SHA-256 digests.
