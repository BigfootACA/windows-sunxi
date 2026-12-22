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
