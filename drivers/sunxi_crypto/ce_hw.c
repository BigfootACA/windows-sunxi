/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ce_hw.h"

#ifdef _KERNEL_MODE
#define CE_MEMZERO(p, n) RtlZeroMemory((p), (n))
#else
#include <string.h>
#define CE_MEMZERO(p, n) memset((p), 0, (n))
#endif

#define CE_MAX_ADDR_40BIT  ((uint64_t)0xFFFFFFFFFFULL)
#define CE_MAX_SG_LEN      0x00FFFFFFu

bool SunxiCePackSg(SUNXI_CE_SG_DESC *sg, uint64_t physAddr, uint32_t length)
{
    if (!sg || physAddr == 0ULL || physAddr > CE_MAX_ADDR_40BIT ||
        length == 0u || length > CE_MAX_SG_LEN) {
        return false;
    }
    sg->AddrLo = (uint32_t)(physAddr & 0xFFFFFFFFULL);
    sg->LenAndAddrHi = (length & 0x00FFFFFFu) | ((uint32_t)((physAddr >> 32) & 0xFFu) << 24);
    return true;
}

bool SunxiCePackSgList(SUNXI_CE_SG_DESC dst[SUNXI_CE_MAX_SG], const SUNXI_CE_SG_ENTRY *entries, uint32_t count)
{
    if (!dst || !entries || count == 0u || count > SUNXI_CE_MAX_SG) {
        return false;
    }
    CE_MEMZERO(dst, sizeof(SUNXI_CE_SG_DESC) * SUNXI_CE_MAX_SG);
    for (uint32_t i = 0u; i < count; ++i) {
        if (!SunxiCePackSg(&dst[i], entries[i].PhysAddr, entries[i].Length)) {
            return false;
        }
    }
    return true;
}

bool SunxiCeChainDesc(SUNXI_CE_TASK_DESC *desc, uint64_t nextDescPhys)
{
    if (!desc || nextDescPhys == 0ULL || nextDescPhys > CE_MAX_ADDR_40BIT || (nextDescPhys & 3u) != 0u) {
        return false;
    }
    desc->CommonCtl &= ~(1u << 31); /* only tail descriptor triggers IRQ */
    desc->NextDescLo = (uint32_t)(nextDescPhys & 0xFFFFFFFFULL);
    desc->NextDescHi = (uint32_t)((nextDescPhys >> 32) & 0xFFu);
    return true;
}

uint32_t SunxiCeHashDigestBytes(uint32_t method)
{
    switch (method) {
    case SUNXI_CE_METHOD_SHA1:        return 20u;
    case SUNXI_CE_METHOD_SHA224:      return 28u;
    case SUNXI_CE_METHOD_SHA256:      return 32u;
    case SUNXI_CE_METHOD_SHA384:      return 48u;
    case SUNXI_CE_METHOD_SHA512:      return 64u;
    case SUNXI_CE_METHOD_HMAC_SHA256: return 32u;
    default:                          return 0u;
    }
}

bool SunxiCeBuildAesModeDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint32_t mode,
    bool decrypt,
    uint32_t keyBytes,
    uint64_t keyPhys,
    uint64_t ivPhys,
    uint64_t ctrOutPhys,
    uint64_t srcPhys,
    uint64_t dstPhys,
    uint32_t dataBytes)
{
    if (!desc || chanId >= 4u || keyPhys == 0ULL || keyPhys > CE_MAX_ADDR_40BIT ||
        dataBytes == 0u || (dataBytes & 15u) != 0u) {
        return false;
    }
    if (mode != SUNXI_CE_MODE_ECB && mode != SUNXI_CE_MODE_CBC &&
        mode != SUNXI_CE_MODE_CTR && mode != SUNXI_CE_MODE_XTS) {
        return false;
    }
    if (mode != SUNXI_CE_MODE_ECB && (ivPhys == 0ULL || ivPhys > CE_MAX_ADDR_40BIT)) {
        return false;
    }
    if (ctrOutPhys > CE_MAX_ADDR_40BIT) {
        return false;
    }

    uint32_t keyCode = 0u;
    if (mode == SUNXI_CE_MODE_XTS) {
        /* XTS uses double key: 32 bytes (AES-128-XTS) or 64 bytes (AES-256-XTS) */
        if (keyBytes == 32u)      keyCode = SUNXI_CE_KEYSIZE_128;
        else if (keyBytes == 64u) keyCode = SUNXI_CE_KEYSIZE_256;
        else return false;
    } else {
        if (keyBytes == 16u)      keyCode = SUNXI_CE_KEYSIZE_128;
        else if (keyBytes == 24u) keyCode = SUNXI_CE_KEYSIZE_192;
        else if (keyBytes == 32u) keyCode = SUNXI_CE_KEYSIZE_256;
        else return false;
    }

    CE_MEMZERO(desc, sizeof(*desc));
    desc->ChanId = chanId;
    desc->CommonCtl = SUNXI_CE_METHOD_AES |
                      ((decrypt ? SUNXI_CE_DIR_DECRYPT : SUNXI_CE_DIR_ENCRYPT) << 8) |
                      (1u << 31);
    desc->SymmCtl = keyCode | (mode << 8);
    if (mode == SUNXI_CE_MODE_CTR) {
        desc->SymmCtl |= SUNXI_CE_CTR_WIDTH_128;
    }
    desc->KeyAddrLo = (uint32_t)(keyPhys & 0xFFFFFFFFULL);
    desc->KeyAddrHi = (uint32_t)((keyPhys >> 32) & 0xFFu);
    if (mode != SUNXI_CE_MODE_ECB) {
        desc->IvAddrLo = (uint32_t)(ivPhys & 0xFFFFFFFFULL);
        desc->IvAddrHi = (uint32_t)((ivPhys >> 32) & 0xFFu);
    }
    if (ctrOutPhys != 0ULL) {
        desc->CtrAddrLo = (uint32_t)(ctrOutPhys & 0xFFFFFFFFULL);
        desc->CtrAddrHi = (uint32_t)((ctrOutPhys >> 32) & 0xFFu);
    }
    desc->DataLen = dataBytes / 4u; /* AES length in 32-bit words */

    if (!SunxiCePackSg(&desc->Src[0], srcPhys, dataBytes / 4u) ||
        !SunxiCePackSg(&desc->Dst[0], dstPhys, dataBytes / 4u)) {
        return false;
    }
    return true;
}

bool SunxiCeBuildAesDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    bool decrypt,
    bool cbcMode,
    uint32_t keyBytes,
    uint64_t keyPhys,
    uint64_t ivPhys,
    uint64_t srcPhys,
    uint64_t dstPhys,
    uint32_t dataBytes)
{
    return SunxiCeBuildAesModeDesc(
        desc, chanId,
        cbcMode ? SUNXI_CE_MODE_CBC : SUNXI_CE_MODE_ECB,
        decrypt, keyBytes, keyPhys, ivPhys, 0ULL, srcPhys, dstPhys, dataBytes);
}

bool SunxiCeBuildHashDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint32_t method,
    uint64_t srcPhys,
    uint32_t srcBytes,
    uint64_t digestPhys)
{
    uint32_t digestBytes = SunxiCeHashDigestBytes(method);
    if (!desc || chanId >= 4u || digestBytes == 0u ||
        method == SUNXI_CE_METHOD_HMAC_SHA256 ||
        srcBytes == 0u || srcBytes > CE_MAX_SG_LEN) {
        return false;
    }
    CE_MEMZERO(desc, sizeof(*desc));
    desc->ChanId = chanId;
    /* bit 15 = final block padding in hardware, bit 31 = IRQ enable */
    desc->CommonCtl = method | (1u << 15) | (1u << 31);
    desc->DataLen = srcBytes;
    if (!SunxiCePackSg(&desc->Src[0], srcPhys, srcBytes) ||
        !SunxiCePackSg(&desc->Dst[0], digestPhys, digestBytes)) {
        return false;
    }
    return true;
}

bool SunxiCeBuildHmacSha256Desc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint64_t keyPhys,
    uint32_t keyBytes,
    uint64_t srcPhys,
    uint32_t srcBytes,
    uint64_t digestPhys)
{
    if (!desc || chanId >= 4u || keyPhys == 0ULL || keyPhys > CE_MAX_ADDR_40BIT ||
        keyBytes == 0u || keyBytes > 64u || srcBytes == 0u || srcBytes > CE_MAX_SG_LEN) {
        return false;
    }
    CE_MEMZERO(desc, sizeof(*desc));
    desc->ChanId = chanId;
    desc->CommonCtl = SUNXI_CE_METHOD_HMAC_SHA256 | (1u << 15) | (1u << 31);
    desc->KeyAddrLo = (uint32_t)(keyPhys & 0xFFFFFFFFULL);
    desc->KeyAddrHi = (uint32_t)((keyPhys >> 32) & 0xFFu);
    desc->DataLen = srcBytes;
    if (!SunxiCePackSg(&desc->Src[0], srcPhys, srcBytes) ||
        !SunxiCePackSg(&desc->Dst[0], digestPhys, 32u)) {
        return false;
    }
    return true;
}

bool SunxiCeBuildSha256Desc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint64_t srcPhys,
    uint32_t srcBytes,
    uint64_t digestPhys)
{
    return SunxiCeBuildHashDesc(desc, chanId, SUNXI_CE_METHOD_SHA256, srcPhys, srcBytes, digestPhys);
}

bool SunxiCeBuildTrngDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint64_t dstPhys,
    uint32_t dstBytes)
{
    if (!desc || chanId >= 4u || dstBytes == 0u || (dstBytes & 31u) != 0u || dstBytes > CE_MAX_SG_LEN) {
        return false;
    }
    CE_MEMZERO(desc, sizeof(*desc));
    desc->ChanId = chanId;
    desc->CommonCtl = SUNXI_CE_METHOD_TRNG | (1u << 31);
    desc->DataLen = dstBytes;
    if (!SunxiCePackSg(&desc->Dst[0], dstPhys, dstBytes)) {
        return false;
    }
    return true;
}

void SunxiCeHwSubmit(const SUNXI_CE_HW_IO *io, uint32_t chanId, uint64_t descPhys, uint32_t tlrType)
{
    if (!io || !io->Read32 || !io->Write32 || chanId >= 4u) return;
    const uint32_t flowBit = (1u << chanId);

    io->Write32(io->Context, SUNXI_CE_REG_ISR, flowBit);
    uint32_t icr = io->Read32(io->Context, SUNXI_CE_REG_ICR);
    io->Write32(io->Context, SUNXI_CE_REG_ICR, icr | flowBit);

    io->Write32(io->Context, SUNXI_CE_REG_TSK0, (uint32_t)(descPhys & 0xFFFFFFFFULL));
    io->Write32(io->Context, SUNXI_CE_REG_TSK1, (uint32_t)((descPhys >> 32) & 0xFFu));
    io->Write32(io->Context, SUNXI_CE_REG_TLR, tlrType | (chanId << 8));
}

uint32_t SunxiCeHwAckFlow(const SUNXI_CE_HW_IO *io, uint32_t chanId)
{
    if (!io || !io->Read32 || !io->Write32 || chanId >= 4u) return 0xFu;
    const uint32_t flowBit = (1u << chanId);
    io->Write32(io->Context, SUNXI_CE_REG_ISR, flowBit);
    uint32_t esr = io->Read32(io->Context, SUNXI_CE_REG_ESR);
    return (esr >> (chanId * 4u)) & 0xFu;
}

void SunxiCeHwQuiesce(const SUNXI_CE_HW_IO *io)
{
    if (!io || !io->Write32) return;
    io->Write32(io->Context, SUNXI_CE_REG_ICR, 0u);
    io->Write32(io->Context, SUNXI_CE_REG_ISR, 0x0Fu);
}
