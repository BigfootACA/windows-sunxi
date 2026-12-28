/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "isp_hw.h"
#include "isp_srgb.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define ISP_MEMSET(dst, val, len) RtlFillMemory((dst), (len), (val))
#define ISP_MEMCPY(dst, src, len) RtlCopyMemory((dst), (src), (len))
#else
#include <string.h>
#define ISP_MEMSET(dst, val, len) memset((dst), (val), (len))
#define ISP_MEMCPY(dst, src, len) memcpy((dst), (src), (len))
#endif

#define ISP600_MIN_WIDTH        192u
#define ISP600_MIN_HEIGHT       128u
#define ISP600_MAX_WIDTH        4224u
#define ISP600_MAX_HEIGHT       4224u

/*
 * Default 4 KiB (1024 x uint32_t) ISP600 register load image for sun60iw2
 * (Allwinner A733), taken verbatim from radxa/allwinner-bsp (GPL-2.0-or-later)
 * drivers/vin/vin-isp/isp_default_tbl.h (ISP600 + CONFIG_ARCH_SUN60IW2 branch).
 */
static const uint32_t g_Isp600DefaultRegSun60iw2[1024] = {
    0x00000005u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000001u, 0x140162f0u, 0x005f0f0cu, 0x00000013u,
    0x00000000u, 0x00000080u, 0x00000000u, 0x14010000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000080u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000080u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000080u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x000c00c7u, 0x00000053u, 0x0fa0002au, 0x00000000u,
    0x00000000u, 0x14011a80u, 0x00000000u, 0x00000000u,
    0x04380780u, 0x04380780u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000080u, 0x00000030u, 0x00100110u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x1e0c1e1eu, 0x00240130u, 0x241e0c1eu, 0x000c0130u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x000180c0u, 0x80008000u, 0x00000000u, 0x00000000u,
    0x1fc01fc0u, 0x1fc01fc0u, 0x000c00c0u, 0x00000000u,
    0x04000400u, 0x04000400u, 0x00000000u, 0x00000000u,
    0x1fc01fc0u, 0x1fc01fc0u, 0x000c00c0u, 0x00000000u,
    0x04000400u, 0x04000400u, 0x00000000u, 0x00000000u,
    0x1fc01fc0u, 0x1fc01fc0u, 0x000c00c0u, 0x00000000u,
    0x04000400u, 0x04000400u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x07033371u, 0x0fffff0fu, 0x00000000u, 0x00000000u,
    0xffff0013u, 0x0f000200u, 0x00400015u, 0x0f000333u,
    0x04000040u, 0x08000010u, 0x08000002u, 0x04000004u,
    0xffff0013u, 0x0f000200u, 0x00400015u, 0x0f000333u,
    0x04000040u, 0x08000010u, 0x08000002u, 0x04000004u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0xa4a0c040u, 0x08004000u, 0x0aaaee0cu, 0x00000000u,
    0x0136003cu, 0x00000106u, 0x00005040u, 0x00000000u,
    0x03bf021bu, 0x0023fb0eu, 0x0008ad60u, 0x0000000au,
    0x00000000u, 0x57310000u, 0x002f0053u, 0x00000000u,
    0x80008000u, 0x0f000200u, 0x0f000200u, 0x00130013u,
    0x00800080u, 0x00000000u, 0x01040609u, 0x202000c3u,
    0x00100010u, 0x01000100u, 0x00100010u, 0x01000100u,
    0xc627a010u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x4000401cu, 0x40040100u, 0x40003024u, 0x40040100u,
    0x40002018u, 0x40040100u, 0x4000181cu, 0x40040100u,
    0x0400008au, 0x40000100u, 0x0020400fu, 0x00000000u,
    0x00d50078u, 0x0a8c3c2du, 0x08000044u, 0x07d2005bu,
    0x50185050u, 0x20401010u, 0x00000001u, 0x00000000u,
    0x02002020u, 0x02002020u, 0x00800080u, 0x00000000u,
    0x010100c0u, 0x011001e0u, 0x011801e8u, 0x012001f0u,
    0x012c01f8u, 0x013801fau, 0x013c01fcu, 0x013f01ffu,
    0x3c244058u, 0x00005678u, 0x20408010u, 0x20408005u,
    0x2a002300u, 0x00000160u, 0x1fc01fc0u, 0x1fc01fc0u,
    0x010001c4u, 0x01a20100u, 0x00000fffu, 0x00000000u,
    0x04000400u, 0x04000400u, 0x00000000u, 0x00000000u,
    0x304383c0u, 0x304383c0u, 0x304383c0u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x800f8000u, 0x000003ffu, 0x0a8c2d3cu, 0x08000044u,
    0x07d2005bu, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00800080u, 0x08010200u, 0xff008020u, 0x00000000u,
    0x00800080u, 0x08010200u, 0xff008020u, 0x00000000u,
    0x00800080u, 0x08010200u, 0xff008020u, 0x00000000u,
    0x00800080u, 0x08010200u, 0xff008020u, 0x00000000u,
    0x00800000u, 0x0024f000u, 0x02000010u, 0x0084c000u,
    0xffffff74u, 0x00001010u, 0x0fa00fffu, 0x01010101u,
    0x03000200u, 0x00600140u, 0x01189200u, 0x0008fb20u,
    0x00000000u, 0x00801000u, 0x16010040u, 0x40100210u,
    0x00000000u, 0x00000000u, 0x00100100u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00100100u, 0x00000000u,
    0x00000000u, 0x00200020u, 0x00018600u, 0x00000000u,
    0x00000000u, 0x00200020u, 0x00018600u, 0x00000000u,
    0x00000000u, 0x00200020u, 0x00018600u, 0x00000000u,
    0x00000100u, 0x00000000u, 0x00000100u, 0x00000000u,
    0x00000100u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00100010u, 0x00100010u, 0x00000000u, 0x00000000u,
    0x00000008u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x02040107u, 0x07680064u, 0x01c206d6u, 0x068701c2u,
    0x004007b7u, 0x02000200u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x003c0050u, 0x00040400u, 0x000012c0u,
    0x00000000u, 0x00000000u, 0x01000100u, 0x01000100u,
    0x01080000u, 0x008600f0u, 0x00000000u, 0x39ccf1acu,
    0x00029391u, 0x00000000u, 0x00000000u, 0x00000035u,
    0x0000027bu, 0x0000009du, 0x00000088u, 0x2fb00511u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x000000f0u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x003c0050u, 0x0fff0004u, 0x0fff0fffu,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000008u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x04380780u, 0x00000004u, 0x00000000u,
    0x00000000u, 0x04380780u, 0x00000004u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00040200u, 0x00100580u, 0x00400880u, 0x02001000u,
    0x00000000u, 0x01800480u, 0x08000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00310057u, 0x00310057u, 0x00310057u, 0x00310057u,
    0x00310057u, 0x00310057u, 0x00310057u, 0x00310057u,
    0x00310057u, 0x00310057u, 0x00310057u, 0x00000000u,
    0x0053002fu, 0x0053002fu, 0x0053002fu, 0x0053002fu,
    0x0053002fu, 0x0053002fu, 0x0053002fu, 0x0053002fu,
    0x0053002fu, 0x0053002fu, 0x0053002fu, 0x0053002fu,
    0x00310057u, 0x00310057u, 0x00310057u, 0x00310057u,
    0x00310057u, 0x00310057u, 0x00310057u, 0x00310057u,
    0x00310057u, 0x00310057u, 0x00310057u, 0x00000000u,
    0x0053002fu, 0x0053002fu, 0x0053002fu, 0x0053002fu,
    0x0053002fu, 0x0053002fu, 0x0053002fu, 0x0053002fu,
    0x0053002fu, 0x0053002fu, 0x0053002fu, 0x0053002fu,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00100010u, 0x00100010u, 0x00100010u,
    0x00100010u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x01010101u, 0x01010101u, 0x01010101u, 0x01010101u,
    0x01010101u, 0x01010101u, 0x01010101u, 0x01010101u,
    0x01010101u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x01010101u, 0x01010101u, 0x01010101u, 0x01010101u,
    0x01010101u, 0x01010101u, 0x01010101u, 0x01010101u,
    0x01010101u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu,
    0x00ff00ffu, 0x00ff00ffu, 0x00ff00ffu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0x00000000u, 0x0f0f0f0fu, 0x0f0f0f0fu,
    0x0f0f0f0fu, 0x0f0f0f0fu, 0x0f0f0f0fu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x0f0f0f0fu, 0x0f0f0f0fu, 0x0f0f0f0fu, 0x0f0f0f0fu,
    0x0f0f0f0fu, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0x00000000u, 0x0ff3fcffu, 0x0ff3fcffu,
    0x0ff3fcffu, 0x0ff3fcffu, 0x0ff3fcffu, 0x0ff3fcffu,
    0x0ff3fcffu, 0x0ff3fcffu, 0x0ff3fcffu, 0x0ff3fcffu,
    0x0ff3fcffu, 0x0ff3fcffu, 0x000f000fu, 0x000f000fu,
    0x000f000fu, 0x000f000fu, 0x000f000fu, 0x000f000fu,
    0x000f000fu, 0x000f000fu, 0x000f000fu, 0x000f000fu,
    0x000f000fu, 0x000f000fu, 0x000f000fu, 0x000f000fu,
    0x000f000fu, 0x000f000fu, 0x000f000fu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u
};

static uint32_t Rd(const SUNXI_VIN_HW_IO *io, uint32_t off)
{
    return (io && io->Read32) ? io->Read32(io->Context, off) : 0u;
}

static void Wr(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t val)
{
    if (io && io->Write32) io->Write32(io->Context, off, val);
}

static void ClrSet(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t mask, uint32_t val)
{
    const uint32_t cur = Rd(io, off);
    Wr(io, off, (cur & ~mask) | (val & mask));
}

static bool ValidBayerFmt(SUNXI_ISP_BAYER_FMT fmt)
{
    return fmt >= SunxiIspFmtBggr && fmt <= SunxiIspFmtGrbg;
}

static uint32_t ClampGain12(uint32_t g)
{
    if (g < 1u) return 1u;
    if (g > 4095u) return 4095u;
    return g;
}

void SunxiIspDefaultCfg(SUNXI_ISP_CFG *cfg, uint32_t width, uint32_t height)
{
    if (!cfg) return;
    cfg->InputWidth = width;
    cfg->InputHeight = height;
    cfg->ValidWidth = width;
    cfg->ValidHeight = height;
    cfg->ValidHorStart = 0u;
    cfg->ValidVerStart = 0u;
    cfg->BayerFmt = SunxiIspFmtBggr;
    cfg->InputBits = 10u;
    cfg->OutputBits = 12u;
    cfg->ExpandBlcEn = true;
    cfg->ModuleBypass0 = 0u;
    cfg->ModuleBypass1 = ISP600_MOD1_WB_EN;
    cfg->SpeedMode = 3u;
    cfg->LastBlankCycle = 5u;
}

bool SunxiIspBuildLoadBuf(
    uint32_t *loadBuf,
    uint32_t bufBytes,
    const SUNXI_ISP_CFG *cfg)
{
    if (!loadBuf || !cfg || bufBytes < VIN_ISP600_IMAGE_BYTES) return false;
    if (!ValidBayerFmt(cfg->BayerFmt)) return false;
    if (cfg->InputWidth < ISP600_MIN_WIDTH || cfg->InputWidth > ISP600_MAX_WIDTH ||
        cfg->InputHeight < ISP600_MIN_HEIGHT || cfg->InputHeight > ISP600_MAX_HEIGHT) {
        return false;
    }
    if (cfg->ValidWidth == 0u || cfg->ValidHeight == 0u ||
        ((cfg->ValidHorStart | cfg->ValidVerStart | cfg->ValidWidth | cfg->ValidHeight) & 1u) != 0u ||
        cfg->ValidHorStart > cfg->InputWidth || cfg->ValidVerStart > cfg->InputHeight ||
        cfg->ValidWidth > cfg->InputWidth - cfg->ValidHorStart ||
        cfg->ValidHeight > cfg->InputHeight - cfg->ValidVerStart) {
        return false;
    }
    if (cfg->InputBits != 8u && cfg->InputBits != 10u && cfg->InputBits != 12u &&
        cfg->InputBits != 14u && cfg->InputBits != 16u) {
        return false;
    }
    if (cfg->OutputBits < 8u || cfg->OutputBits > 16u) return false;
    if ((cfg->ModuleBypass1 & ISP600_MOD1_GAMMA_EN) &&
        ((cfg->ModuleBypass1 & ISP600_MOD1_DRC_EN) || cfg->InputBits != 10u || !cfg->ExpandBlcEn))
        return false;

    /* Copy the 4 KiB sun60iw2 default register image and zero all DRAM LUTs (0x1000..0x76FF). */
    ISP_MEMCPY(loadBuf, g_Isp600DefaultRegSun60iw2, ISP600_LOAD_REG_BYTES);
    ISP_MEMSET((uint8_t *)loadBuf + ISP600_LOAD_REG_BYTES, 0,
               VIN_ISP600_IMAGE_BYTES - ISP600_LOAD_REG_BYTES);

    if (cfg->ModuleBypass1 & ISP600_MOD1_GAMMA_EN) {
        /* Identical RGB10 lanes. IMX214 black level is 64, hence
         * 959 maps to white. Fill through the final saturation entry. */
        uint32_t *gamma = loadBuf + ISP600_LOAD_GAMMA_OFFSET / 4u;
        for (uint32_t i = 0u; i < ISP600_LOAD_GAMMA_WORDS; ++i) {
            const uint32_t linear = i >= 959u ? 1023u : (i * 1023u + 479u) / 959u;
            const uint32_t v = ((uint32_t)g_SrgbLut[linear] * 1023u + 127u) / 255u;
            gamma[i] = v | (v << 10u) | (v << 20u);
        }
    }

    /* GLOBAL_CFG0 (+0x100): input_fmt [2:0] */
    loadBuf[ISP600_LOAD_GLOBAL_CFG0 / 4u] =
        (loadBuf[ISP600_LOAD_GLOBAL_CFG0 / 4u] & ~0x7u) | ((uint32_t)cfg->BayerFmt & 0x7u);

    /* GLOBAL_CFG1 (+0x104): speed_mode [2:0], last_blank_cycle [6:4] */
    loadBuf[ISP600_LOAD_GLOBAL_CFG1 / 4u] =
        (loadBuf[ISP600_LOAD_GLOBAL_CFG1 / 4u] & ~0x77u) |
        (cfg->SpeedMode & 0x7u) |
        ((cfg->LastBlankCycle & 0x7u) << 4u);

    /* Geometry (+0x120, +0x124, +0x128) via validated crop helper. */
    if (!SunxiVinIsp600Crop(loadBuf, bufBytes,
                            cfg->InputWidth, cfg->InputHeight,
                            cfg->ValidHorStart, cfg->ValidVerStart,
                            cfg->ValidWidth, cfg->ValidHeight)) {
        return false;
    }

    /* MODULE_BYPASS0/1 (+0x130, +0x134): force safe module enables (D3D/LUTs off by default). */
    loadBuf[ISP600_LOAD_MODULE_BYPASS0 / 4u] = cfg->ModuleBypass0;
    loadBuf[ISP600_LOAD_MODULE_BYPASS1 / 4u] = cfg->ModuleBypass1;

    /* CH0_EXPAND_CFG0 (+0x198): blc_en [0], input_bit [8:4], output_bit [20:16]. */
    loadBuf[ISP600_LOAD_CH0_EXPAND_CFG0 / 4u] =
        (loadBuf[ISP600_LOAD_CH0_EXPAND_CFG0 / 4u] & ~(1u | (0x1Fu << 4u) | (0x1Fu << 16u))) |
        (cfg->ExpandBlcEn ? 1u : 0u) |
        ((cfg->InputBits & 0x1Fu) << 4u) |
        ((cfg->OutputBits & 0x1Fu) << 16u);

    /* Ensure D3D recursive reference bit is cleared when D3D is not active. */
    loadBuf[ISP600_LOAD_D3D_CFG0 / 4u] &= ~1u;
    return true;
}

bool SunxiIspBuildSaveLoadBuf(
    uint32_t *saveLoadBuf,
    uint32_t bufBytes,
    SUNXI_ISP_BAYER_FMT bayerFmt)
{
    if (!saveLoadBuf || bufBytes < VIN_ISP600_SHARED_BYTES || !ValidBayerFmt(bayerFmt)) {
        return false;
    }
    ISP_MEMSET(saveLoadBuf, 0, VIN_ISP600_SHARED_BYTES);
    /* RANDOM_SEED (+0x030): input_fmt [30:28] (matches bsp_isp_set_input_fmt). */
    saveLoadBuf[ISP600_SAVE_LOAD_RANDOM_SEED / 4u] = ((uint32_t)bayerFmt & 0x7u) << 28u;
    return true;
}

bool SunxiIspSetWbGains(
    uint32_t *loadBuf,
    uint32_t bufBytes,
    uint32_t gainR,
    uint32_t gainGr,
    uint32_t gainGb,
    uint32_t gainB)
{
    if (!loadBuf || bufBytes < VIN_ISP600_IMAGE_BYTES) return false;
    /* Layout verified with IMX214 solid colors and manual WB sweeps. */
    loadBuf[ISP600_LOAD_WB_GAIN0 / 4u] =
        (ClampGain12(gainGr) << 16u) | ClampGain12(gainR);
    loadBuf[ISP600_LOAD_WB_GAIN1 / 4u] =
        (ClampGain12(gainB) << 16u) | ClampGain12(gainGb);
    return true;
}

uint32_t *SunxiIspStageWb(SUNXI_ISP_WB_STATE *state, void *workspace, uint32_t bytes,
                          uint32_t red, uint32_t green, uint32_t blue)
{
    if (!state || !workspace || bytes < VIN_ISP600_WORKSPACE_BYTES) return NULL;
    if (state->Red == red && state->Green == green && state->Blue == blue) return NULL;

    const uint32_t offset = state->LoadIndex ? VIN_ISP600_LOAD0_OFFSET : VIN_ISP600_LOAD1_OFFSET;
    uint32_t *page = (uint32_t *)((uint8_t *)workspace + offset);
    if (!SunxiIspSetWbGains(page, VIN_ISP600_IMAGE_BYTES, red, green, green, blue)) return NULL;
    state->Red = red;
    state->Green = green;
    state->Blue = blue;
    state->Pending = true;
    return page + ISP600_LOAD_WB_GAIN0 / 4u;
}

uint32_t SunxiIspAdvanceLoad(SUNXI_ISP_WB_STATE *state)
{
    if (state->Pending) {
        state->LoadIndex ^= 1u;
        state->Pending = false;
        /* One load consumes the new page. Allow another frame to reach DMA
         * before using output chroma to close the AWB loop. */
        state->SettleLoads = 2u;
    } else if (state->SettleLoads) {
        --state->SettleLoads;
    }
    return state->LoadIndex;
}

uint32_t SunxiIspDefaultTableCount(void)
{
    return (uint32_t)(sizeof(g_Isp600DefaultRegSun60iw2) / sizeof(g_Isp600DefaultRegSun60iw2[0]));
}

uint32_t SunxiIspDefaultTableWord(uint32_t index)
{
    if (index >= SunxiIspDefaultTableCount()) return 0u;
    return g_Isp600DefaultRegSun60iw2[index];
}

/* ISP602 reports packed decimal dimensions. On the A733, 0x42243328
 * means 3328 by 4224. Treating the low half as a binary 13096 accepts
 * 3840-wide input but the last 512 columns then contain invalid data. */
static uint32_t DecodeDimension(uint32_t bcd)
{
    uint32_t value = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t digit = (bcd >> (12u - 4u * i)) & 15u;
        if (digit > 9u) return 0u;
        value = value * 10u + digit;
    }
    return value;
}

bool SunxiIspFitsOnline(const SUNXI_ISP_VERSION *ver, uint32_t width, uint32_t height)
{
    return ver && ver->RawVer != 0u && ver->RawVer != 0xffffffffu &&
        width >= ISP600_MIN_WIDTH && width <= ISP600_MAX_WIDTH && width <= ver->MaxWidth &&
        height >= ISP600_MIN_HEIGHT && height <= ISP600_MAX_HEIGHT && height <= ver->MaxHeight &&
        ((width | height) & 1u) == 0u;
}

bool SunxiIspReadVersion(const SUNXI_VIN_HW_IO *io, SUNXI_ISP_VERSION *out)
{
    if (!io || !io->Read32 || !io->Write32 || !out) return false;
    ClrSet(io, ISP600_TOP_CFG0_REG, ISP600_TOP_VER_RD_EN, ISP600_TOP_VER_RD_EN);
    const uint32_t ver = Rd(io, ISP600_VER_CFG_REG);
    const uint32_t maxSz = Rd(io, ISP600_MAX_WIDTH_REG);
    const uint32_t fet = Rd(io, ISP600_MODULE_FET_REG);
    ClrSet(io, ISP600_TOP_CFG0_REG, ISP600_TOP_VER_RD_EN, 0u);

    out->RawVer = ver;
    out->SmallVer = ver & 0xFFFu;
    out->BigVer = (ver >> 12u) & 0xFFFu;
    out->MaxWidth = DecodeDimension(maxSz);
    out->MaxHeight = DecodeDimension(maxSz >> 16u);
    out->Features = fet;
    return true;
}

bool SunxiIspStart(
    const SUNXI_VIN_HW_IO *io,
    const SUNXI_VIN_ISP600_ADDRS *addrs,
    uint32_t tableUpdateMask)
{
    if (!io || !io->Read32 || !io->Write32 || !addrs) return false;
    if (addrs->SaveWords == 0u || addrs->SharedWords == 0u ||
        addrs->LoadWords[0] == 0u || addrs->LoadWords[1] == 0u) {
        return false;
    }

    /* Stop channel & top before programming addresses (BSP sunxi_isp_subdev_init + s_stream). */
    Wr(io, ISP600_AHB0_CFG0_REG, 0u);
    Wr(io, ISP600_AHB0_INT_BYPASS_REG, 0u);
    Wr(io, ISP600_AHB0_INT_STATUS_REG, 0xFFFFFFFFu);

    Wr(io, ISP600_AHB0_SAVE_ADDR_REG, addrs->SaveWords);
    Wr(io, ISP600_AHB0_SAVE_LOAD_ADDR_REG, addrs->SharedWords);
    Wr(io, ISP600_AHB0_LOAD_ADDR_REG, addrs->LoadWords[0]);

    /* ONLINE mode (isp_mode=0): isp_enable=1, isp_top_cap_en=1. */
    ClrSet(io, ISP600_TOP_CFG0_REG,
           ISP600_TOP_ISP_ENABLE | ISP600_TOP_ISP_MODE_OFFLINE | ISP600_TOP_CAP_EN,
           ISP600_TOP_ISP_ENABLE | ISP600_TOP_CAP_EN);

    /* Clear & enable IRQs. */
    Wr(io, ISP600_AHB0_INT_STATUS_REG, 0xFFFFFFFFu);
    Wr(io, ISP600_AHB0_INT_BYPASS_REG, ISP600_INT_ENABLE_DEFAULT);

    /* Program table update flags, mark para_ready=1, then cap_en=1. */
    const uint32_t upd = tableUpdateMask & 0x001FE700u;
    Wr(io, ISP600_AHB0_CFG0_REG, upd | ISP600_AHB_PARA_READY);
    Wr(io, ISP600_AHB0_CFG0_REG, upd | ISP600_AHB_PARA_READY | ISP600_AHB_CAP_EN);
    return true;
}

void SunxiIspStop(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;
    Wr(io, ISP600_AHB0_CFG0_REG, 0u);
    Wr(io, ISP600_AHB0_INT_BYPASS_REG, 0u);
    Wr(io, ISP600_AHB0_INT_STATUS_REG, 0xFFFFFFFFu);
    ClrSet(io, ISP600_TOP_CFG0_REG, ISP600_TOP_CAP_EN | ISP600_TOP_ISP_ENABLE, 0u);
}

uint32_t SunxiIspAckIrq(
    const SUNXI_VIN_HW_IO *io,
    uint32_t *inter0Out,
    uint32_t *inter1Out,
    uint32_t *inter2Out)
{
    if (inter0Out) *inter0Out = 0u;
    if (inter1Out) *inter1Out = 0u;
    if (inter2Out) *inter2Out = 0u;
    if (!io || !io->Read32 || !io->Write32) return 0u;

    const uint32_t sta = Rd(io, ISP600_AHB0_INT_STATUS_REG);
    if (sta != 0u) {
        Wr(io, ISP600_AHB0_INT_STATUS_REG, sta);
    }
    if ((sta & ISP600_INT_ERRORS) != 0u) {
        const uint32_t i0 = Rd(io, ISP600_AHB0_INTER_STATUS0_REG);
        const uint32_t i1 = Rd(io, ISP600_AHB0_INTER_STATUS1_REG);
        const uint32_t i2 = Rd(io, ISP600_AHB0_INTER_STATUS2_REG);
        if (i0 != 0u) Wr(io, ISP600_AHB0_INTER_STATUS0_REG, i0);
        if (i2 != 0u) Wr(io, ISP600_AHB0_INTER_STATUS2_REG, i2);
        if (inter0Out) *inter0Out = i0;
        if (inter1Out) *inter1Out = i1;
        if (inter2Out) *inter2Out = i2;
    }
    return sta;
}

void SunxiIspRearmParaLoad(
    const SUNXI_VIN_HW_IO *io,
    uint32_t nextLoadWords,
    uint32_t tableUpdateMask)
{
    if (!io || !io->Read32 || !io->Write32) return;
    if (nextLoadWords != 0u) {
        Wr(io, ISP600_AHB0_LOAD_ADDR_REG, nextLoadWords);
    }
    const uint32_t upd = tableUpdateMask & 0x001FE700u;
    ClrSet(io, ISP600_AHB0_CFG0_REG, 0x001FE700u | ISP600_AHB_PARA_READY, upd | ISP600_AHB_PARA_READY);
}
