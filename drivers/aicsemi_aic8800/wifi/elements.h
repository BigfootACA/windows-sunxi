/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The information elements and SAE frames that a WPA2- or WPA3-Personal
 * connection depends on. No allocation and no OS calls; the host tests use it
 * as it is.
 */
#pragma once
#include "../core/aic_types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_ELEMENT_COUNTRY = 7,
    AIC_ELEMENT_RSN = 48,
    AIC_ELEMENT_HT = 45,
    AIC_ELEMENT_CLASSES = 59, /* the operating classes */
    AIC_ELEMENT_CAPABILITIES = 127, /* the extended ones */
    AIC_ELEMENT_VHT = 191,
    AIC_ELEMENT_RSNX = 244,
    AIC_ELEMENT_EXTENSION = 255
};
enum { AIC_EXTENSION_HE = 35, AIC_EXTENSION_HE_OPERATION = 36 };
enum { AIC_RSN_SIZE = 22, AIC_RSNX_SIZE = 3 };

/* The body of the first element with this number, or NULL. */
const uint8_t *aic_element(const uint8_t *elements, size_t length, uint8_t id,
                           size_t *body_length);
/* The same for an extended element: the body behind the extension number. */
const uint8_t *aic_extension(const uint8_t *elements, size_t length,
                             uint8_t id, size_t *body_length);
/* Which well-formed HE elements there are: AIC_HE_*. */
enum { AIC_HE_CAPABILITIES = 1, AIC_HE_OPERATION = 2 };
unsigned aic_he_elements(const uint8_t *elements, size_t length);

typedef struct {
    uint8_t group_ccmp;    /* group frames use CCMP */
    uint8_t pairwise_ccmp; /* CCMP is offered */
    uint8_t psk;           /* the pre-shared key method is offered */
    uint8_t sae;           /* SAE is offered */
    uint8_t mfp_capable;   /* protected management frames */
    uint8_t mfp_required;
    uint8_t bip_cmac;      /* group management frames use BIP-CMAC-128 */
} aic_rsn;
/* 0: malformed, or not version 1. Fields left out have their defaults. */
int aic_rsn_get(const uint8_t *body, size_t length, aic_rsn *rsn);
/* The element for our association request: CCMP, CCMP, PSK or SAE. */
void aic_rsn_put(uint8_t out[AIC_RSN_SIZE], int sae, int mfp,
                 int mfp_required);
/* Whether the AP knows the hash-to-element method of SAE; and the element
 * that says so of us. */
int aic_rsnx_h2e(const uint8_t *elements, size_t length);
void aic_rsnx_put(uint8_t out[AIC_RSNX_SIZE]);

/*
 * SAE: the bodies of authentication frames. The numbers in them come from the
 * system, which does the arithmetic. The put functions return the length, 0
 * when something is missing or does not fit.
 */
enum { AIC_SAE_COMMIT = 1, AIC_SAE_CONFIRM = 2 };
enum {
    AIC_STATUS_TRY_LATER = 30,
    AIC_STATUS_SAE_TOKEN = 76, /* once more, with this token */
    AIC_STATUS_SAE_GROUP = 77, /* not this group */
    AIC_STATUS_SAE_H2E = 126
};
typedef struct {
    uint16_t group;
    uint8_t h2e; /* hash to element, else hunting and pecking */
    const uint8_t *scalar, *element, *token, *rejected;
    size_t scalar_length, element_length, token_length, rejected_length;
} aic_sae_commit;
size_t aic_sae_put_commit(uint8_t *out, size_t capacity,
                          const aic_sae_commit *commit);
size_t aic_sae_put_confirm(uint8_t *out, size_t capacity, uint16_t number,
                           const uint8_t *confirm, size_t length);
/* An access point's answer to a commit that it does not go into: any status
 * but 0 and 126. The token belongs to AIC_STATUS_SAE_TOKEN only; h2e: the
 * commit was made with that method, which wants it in an element. */
size_t aic_sae_put_refusal(uint8_t *out, size_t capacity, uint16_t status,
                           uint16_t group, int h2e, const uint8_t *token,
                           size_t length);
/* 0: not an SAE frame. */
int aic_sae_get(const uint8_t *body, size_t length, uint16_t *sequence,
                uint16_t *status);

/* AIC_MODE_HE, AIC_MODE_VHT, AIC_MODE_HT or 0, from the elements of the AP's
 * response; modes: what we offer. */
uint8_t aic_link_mode(const uint8_t *elements, size_t length, int band_5g,
                      uint8_t modes);
/*
 * What the body of a Country element allows on a 20 MHz channel: the power in
 * dBm, 0 when the channel is not listed, or when the element names no country or
 * only the outdoors.
 */
uint8_t aic_country_power(const uint8_t *country, size_t length,
                          uint16_t frequency);
/* The highest rate in kbit/s of one stream; width: AIC_WIDTH_*. */
uint32_t aic_link_rate(uint8_t mode, uint8_t width);

/*
 * The last packet number of a group key, as the system hands it over. The
 * byte order is not documented. The smaller reading is the right one unless
 * the key is older than 2^40 frames, and a number that is too small only
 * weakens the replay check, while one that is too large stops all traffic.
 */
uint64_t aic_sequence_count(const uint8_t bytes[6]);

#ifdef __cplusplus
}
#endif
