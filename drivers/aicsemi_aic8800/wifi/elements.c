/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "elements.h"
#include "../core/aic_msg.h"
#include <string.h>

enum {
    SUITE_CCMP = 4,
    SUITE_BIP_CMAC = 6,
    SUITE_PSK = 2,
    SUITE_SAE = 8,
    MFP_REQUIRED = 0x40, /* RSN capabilities, first byte */
    MFP_CAPABLE = 0x80,
    RSNX_H2E = 0x20,
    PMKID_SIZE = 16,
    SAE_ALGORITHM = 3,
    EXTENSION = 255,
    EXTENSION_REJECTED_GROUPS = 92,
    EXTENSION_TOKEN = 93
};
static const uint8_t suite_oui[3] = {0x00, 0x0f, 0xac};

const uint8_t *aic_element(const uint8_t *elements, size_t length, uint8_t id,
                           size_t *body_length)
{
    size_t at = 0;

    while (elements && length - at >= 2) {
        size_t size = elements[at + 1];

        if (size > length - at - 2)
            break;
        if (elements[at] == id) {
            *body_length = size;
            return elements + at + 2;
        }
        at += 2 + size;
    }
    *body_length = 0;
    return NULL;
}

static int is_suite(const uint8_t *suite, uint8_t type)
{
    return !memcmp(suite, suite_oui, 3) && suite[3] == type;
}

/* A counted list of suites. 0: malformed. */
static int has_suite(const uint8_t *body, size_t length, size_t *at,
                     uint8_t type, uint8_t *found)
{
    size_t count, i;

    if (length - *at < 2)
        return 0;
    count = (size_t)body[*at] | ((size_t)body[*at + 1] << 8);
    *at += 2;
    if (!count || count > (length - *at) / 4)
        return 0;
    *found = 0;
    for (i = 0; i < count; i++, *at += 4)
        if (is_suite(body + *at, type))
            *found = 1;
    return 1;
}

int aic_rsn_get(const uint8_t *body, size_t length, aic_rsn *rsn)
{
    size_t at = 6, methods, count;

    /* CCMP, 802.1X and BIP-CMAC-128 are the defaults. */
    memset(rsn, 0, sizeof(*rsn));
    rsn->group_ccmp = rsn->pairwise_ccmp = rsn->bip_cmac = 1;
    if (!body || length < 2 || body[0] != 1 || body[1])
        return 0;
    if (length == 2)
        return 1;
    if (length < 6)
        return 0;
    rsn->group_ccmp = is_suite(body + 2, SUITE_CCMP) ? 1 : 0;
    if (length == at)
        return 1;
    if (!has_suite(body, length, &at, SUITE_CCMP, &rsn->pairwise_ccmp))
        return 0;
    if (length == at)
        return 1;
    methods = at;
    if (!has_suite(body, length, &at, SUITE_PSK, &rsn->psk) ||
        !has_suite(body, length, &methods, SUITE_SAE, &rsn->sae))
        return 0;
    if (length - at < 2)
        return 1;
    rsn->mfp_required = (body[at] & MFP_REQUIRED) ? 1 : 0;
    /* One bit without the other makes no sense; take it as both. */
    rsn->mfp_capable = (body[at] & (MFP_CAPABLE | MFP_REQUIRED)) ? 1 : 0;
    at += 2;
    if (length - at < 2)
        return 1;
    count = (size_t)body[at] | ((size_t)body[at + 1] << 8);
    at += 2;
    if (count > (length - at) / PMKID_SIZE)
        return 0;
    at += count * PMKID_SIZE;
    if (length - at >= 4)
        rsn->bip_cmac = is_suite(body + at, SUITE_BIP_CMAC) ? 1 : 0;
    return 1;
}

void aic_rsn_put(uint8_t out[AIC_RSN_SIZE], int sae, int mfp, int mfp_required)
{
    static const uint8_t element[AIC_RSN_SIZE] = {
        AIC_ELEMENT_RSN, AIC_RSN_SIZE - 2, 1, 0,
        0x00, 0x0f, 0xac, SUITE_CCMP,
        1, 0, 0x00, 0x0f, 0xac, SUITE_CCMP,
        1, 0, 0x00, 0x0f, 0xac, SUITE_PSK,
        0, 0 /* capabilities */
    };

    memcpy(out, element, sizeof(element));
    if (sae)
        out[AIC_RSN_SIZE - 3] = SUITE_SAE;
    /* The cipher of group management frames is the default, so it is left
     * out. */
    if (mfp)
        out[AIC_RSN_SIZE - 2] = mfp_required ? MFP_CAPABLE | MFP_REQUIRED
                                             : MFP_CAPABLE;
}

int aic_rsnx_h2e(const uint8_t *elements, size_t length)
{
    size_t size;
    const uint8_t *body = aic_element(elements, length, AIC_ELEMENT_RSNX,
                                      &size);

    return body && size && (body[0] & RSNX_H2E);
}

void aic_rsnx_put(uint8_t out[AIC_RSNX_SIZE])
{
    out[0] = AIC_ELEMENT_RSNX;
    out[1] = AIC_RSNX_SIZE - 2;
    out[2] = RSNX_H2E; /* the low bits: one byte long */
}

/* ---- SAE ---- */

static void put16(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

static size_t put_bytes(uint8_t *out, size_t at, const uint8_t *bytes,
                        size_t length)
{
    if (length)
        memcpy(out + at, bytes, length);
    return at + length;
}

/* An extended element, which may come complete or as its contents only. */
static size_t put_extension(uint8_t *out, size_t at, uint8_t id,
                            const uint8_t *bytes, size_t length)
{
    if (!length)
        return at;
    if (length < 3 || bytes[0] != EXTENSION || bytes[1] != length - 2 ||
        bytes[2] != id) {
        out[at++] = EXTENSION;
        out[at++] = (uint8_t)(length + 1);
        out[at++] = id;
    }
    return put_bytes(out, at, bytes, length);
}

size_t aic_sae_put_commit(uint8_t *out, size_t capacity,
                          const aic_sae_commit *commit)
{
    const size_t fixed = 8 + commit->scalar_length + commit->element_length;
    const size_t rest = commit->token_length + commit->rejected_length;
    size_t at = 8;

    if (!commit->scalar_length || !commit->element_length ||
        commit->scalar_length > capacity || commit->element_length > capacity ||
        commit->token_length > capacity || commit->rejected_length > capacity ||
        fixed + rest + 6 > capacity)
        return 0;
    if (commit->h2e &&
        (commit->token_length > 254 || commit->rejected_length > 254))
        return 0;
    put16(out, SAE_ALGORITHM);
    put16(out + 2, AIC_SAE_COMMIT);
    put16(out + 4, commit->h2e ? AIC_STATUS_SAE_H2E : 0);
    put16(out + 6, commit->group);
    if (!commit->h2e)
        at = put_bytes(out, at, commit->token, commit->token_length);
    at = put_bytes(out, at, commit->scalar, commit->scalar_length);
    at = put_bytes(out, at, commit->element, commit->element_length);
    if (commit->h2e) {
        at = put_extension(out, at, EXTENSION_REJECTED_GROUPS,
                           commit->rejected, commit->rejected_length);
        at = put_extension(out, at, EXTENSION_TOKEN, commit->token,
                           commit->token_length);
    }
    return at;
}

size_t aic_sae_put_refusal(uint8_t *out, size_t capacity, uint16_t status,
                           uint16_t group, int h2e, const uint8_t *token,
                           size_t length)
{
    const size_t most = h2e ? 254 : capacity;

    if (!status || status == AIC_STATUS_SAE_H2E ||
        (status == AIC_STATUS_SAE_TOKEN) != (length != 0) || length > most ||
        capacity < 8 || capacity - 8 < length + (length && h2e ? 3 : 0))
        return 0;
    put16(out, SAE_ALGORITHM);
    put16(out + 2, AIC_SAE_COMMIT);
    put16(out + 4, status);
    put16(out + 6, group);
    if (h2e)
        return put_extension(out, 8, EXTENSION_TOKEN, token, length);
    return put_bytes(out, 8, token, length);
}

size_t aic_sae_put_confirm(uint8_t *out, size_t capacity, uint16_t number,
                           const uint8_t *confirm, size_t length)
{
    if (!length || length > capacity || capacity - length < 8)
        return 0;
    put16(out, SAE_ALGORITHM);
    put16(out + 2, AIC_SAE_CONFIRM);
    put16(out + 4, 0);
    put16(out + 6, number);
    return put_bytes(out, 8, confirm, length);
}

int aic_sae_get(const uint8_t *body, size_t length, uint16_t *sequence,
                uint16_t *status)
{
    if (!body || length < 6 || body[0] != SAE_ALGORITHM || body[1])
        return 0;
    *sequence = (uint16_t)(body[2] | body[3] << 8);
    *status = (uint16_t)(body[4] | body[5] << 8);
    return *sequence == AIC_SAE_COMMIT || *sequence == AIC_SAE_CONFIRM;
}

const uint8_t *aic_extension(const uint8_t *elements, size_t length,
                             uint8_t id, size_t *body_length)
{
    size_t at = 0;

    while (elements && length - at >= 2) {
        size_t size = elements[at + 1];

        if (size > length - at - 2)
            break;
        if (elements[at] == AIC_ELEMENT_EXTENSION && size &&
            elements[at + 2] == id) {
            *body_length = size - 1;
            return elements + at + 3;
        }
        at += 2 + size;
    }
    *body_length = 0;
    return NULL;
}

unsigned aic_he_elements(const uint8_t *elements, size_t length)
{
    size_t size;
    unsigned found = 0;

    /* At least the fields that are always there: 6 bytes MAC, 11 bytes PHY
     * and 4 bytes MCS sets; 6 bytes of the operation. */
    if (aic_extension(elements, length, AIC_EXTENSION_HE, &size) && size >= 21)
        found |= AIC_HE_CAPABILITIES;
    if (aic_extension(elements, length, AIC_EXTENSION_HE_OPERATION, &size) &&
        size >= 6)
        found |= AIC_HE_OPERATION;
    return found;
}

uint8_t aic_link_mode(const uint8_t *elements, size_t length, int band_5g,
                      uint8_t modes)
{
    size_t size;

    if ((modes & AIC_MODE_HE) &&
        (aic_he_elements(elements, length) & AIC_HE_CAPABILITIES))
        return AIC_MODE_HE;
    if (band_5g && aic_element(elements, length, AIC_ELEMENT_VHT, &size))
        return AIC_MODE_VHT;
    if (aic_element(elements, length, AIC_ELEMENT_HT, &size))
        return AIC_MODE_HT;
    return 0;
}

uint8_t aic_country_power(const uint8_t *country, size_t length,
                          uint16_t frequency)
{
    size_t i;
    int j, channel, step;
    uint8_t power = 0;

    if (!country || length < 6 || country[2] == 'X' || country[2] == 'O')
        return 0;
    for (i = 0; i < 2; i++) {
        if (country[i] < 'A' || country[i] > 'Z')
            return 0;
    }
    if (country[0] == 'X' && country[1] == 'X')
        return 0;
    if (frequency >= 5000) {
        channel = (frequency - 5000) / 5;
        step = 4;
    } else {
        channel = (frequency - 2407) / 5;
        step = 1;
    }
    for (i = 3; i + 3 <= length; i += 3) {
        const uint8_t *p = country + i;

        if (p[0] > 200) /* an operating class, not channels */
            continue;
        for (j = 0; j < p[1]; j++) {
            /* Listed twice: the lower one. */
            if (p[0] + j * step == channel && p[2] < 0x80 &&
                (!power || p[2] < power))
                power = p[2];
        }
    }
    return power;
}

uint32_t aic_link_rate(uint8_t mode, uint8_t width)
{
    if (mode == AIC_MODE_HE)
        return width >= AIC_WIDTH_80 ? 600400
                                     : width == AIC_WIDTH_40 ? 286700 : 143300;
    if (mode == AIC_MODE_VHT)
        return width >= AIC_WIDTH_80 ? 433300
                                     : width == AIC_WIDTH_40 ? 200000 : 86700;
    if (mode == AIC_MODE_HT)
        return width >= AIC_WIDTH_40 ? 150000 : 72200;
    return 54000;
}

uint64_t aic_sequence_count(const uint8_t bytes[6])
{
    uint64_t little = 0, big = 0;
    int i;

    for (i = 0; i < 6; i++) {
        little |= (uint64_t)bytes[i] << (8 * i);
        big = (big << 8) | bytes[i];
    }
    return little < big ? little : big;
}
