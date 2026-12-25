/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of wifi/elements.c. */
#undef NDEBUG
#include "../wifi/elements.h"
#include "../core/aic_msg.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The input ends where the sanitizer sees the end. */
static int parse(const uint8_t *body, size_t length, aic_rsn *rsn)
{
    uint8_t *copy = malloc(length ? length : 1);
    int ok;

    assert(copy);
    memcpy(copy, body, length);
    ok = aic_rsn_get(copy, length, rsn);
    free(copy);
    return ok;
}

/* What we put, and what of an AP's element we read. */
static void test_country(void)
{
    const uint8_t c[] = {'S', 'G', ' ', 1, 13, 20, 36, 4, 23, 201, 1, 0,
                         52, 4, 17, 149, 1, 30, 149, 4, 27};
    uint8_t d[sizeof(c)];

    assert(aic_country_power(c, sizeof(c), 2412) == 20);
    assert(aic_country_power(c, sizeof(c), 2472) == 20);
    assert(!aic_country_power(c, sizeof(c), 2484));
    assert(aic_country_power(c, sizeof(c), 5180) == 23);
    assert(aic_country_power(c, sizeof(c), 5240) == 23);
    assert(aic_country_power(c, sizeof(c), 5260) == 17);
    assert(!aic_country_power(c, sizeof(c), 5500));
    assert(!aic_country_power(c, sizeof(c), 5190)); /* between two */
    assert(aic_country_power(c, sizeof(c), 5745) == 27);
    assert(aic_country_power(c, sizeof(c), 5805) == 27);
    assert(!aic_country_power(c, 17, 5745)); /* cut off */
    assert(!aic_country_power(c, 5, 2412) && !aic_country_power(NULL, 0, 2412));
    memcpy(d, c, sizeof(c));
    d[2] = 'O';
    assert(!aic_country_power(d, sizeof(d), 5180));
    d[2] = 'I';
    assert(aic_country_power(d, sizeof(d), 5180) == 23);
    d[0] = d[1] = 'X';
    assert(!aic_country_power(d, sizeof(d), 5180));
    d[0] = 0;
    assert(!aic_country_power(d, sizeof(d), 5180));
}

static void test_rsn(void)
{
    /* Two PMKIDs, SAE and PSK, capable, then the group management cipher. */
    uint8_t full[22 + 4 + 2 + 32 + 4] = {
        1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
        2, 0, 0, 0x0f, 0xac, 8, 0, 0x0f, 0xac, 2, 0x80, 0, 2, 0};
    static const uint8_t h2e[] = {48, 0, 244, 1, 0x20}, no_h2e[] = {244, 1, 0x01};
    uint8_t own[AIC_RSN_SIZE], rsnx[AIC_RSNX_SIZE];
    const size_t cipher = 26 + 32;
    aic_rsn rsn;
    size_t i;

    aic_rsn_put(own, 0, 0, 0);
    assert(own[19] == 2 && !own[20] && !own[21]);
    aic_rsn_put(own, 0, 1, 0);
    assert(own[19] == 2 && own[20] == 0x80);
    aic_rsn_put(own, 1, 1, 1);
    assert(own[19] == 8 && own[20] == 0xc0 && !own[21]);
    assert(parse(own + 2, own[1], &rsn));
    assert(rsn.sae && !rsn.psk && rsn.mfp_capable && rsn.mfp_required && rsn.bip_cmac);

    memcpy(full + cipher, "\x00\x0f\xac\x06", 4);
    assert(parse(full, cipher + 4, &rsn));
    assert(rsn.sae && rsn.psk && rsn.mfp_capable && !rsn.mfp_required && rsn.bip_cmac);
    full[cipher + 3] = 11; /* BIP-GMAC-128 */
    assert(parse(full, cipher + 4, &rsn) && !rsn.bip_cmac);
    assert(parse(full, cipher, &rsn) && rsn.bip_cmac); /* the default */
    for (i = 26; i < cipher; i++)
        assert(!parse(full, i, &rsn)); /* cut off in a PMKID */

    aic_rsnx_put(rsnx);
    assert(rsnx[0] == AIC_ELEMENT_RSNX && rsnx[1] == 1 && rsnx[2] == 0x20);
    assert(aic_rsnx_h2e(h2e, sizeof(h2e)) && aic_rsnx_h2e(rsnx, sizeof(rsnx)));
    assert(!aic_rsnx_h2e(no_h2e, sizeof(no_h2e)));
    assert(!aic_rsnx_h2e(h2e, 4) && !aic_rsnx_h2e(NULL, 0));
}

static void test_sae(void)
{
    static const uint8_t scalar[32] = {1}, element[64] = {2}, token[3] = {7, 8, 9};
    static const uint8_t groups[2] = {20, 0};
    /* The same as an extended element, as the system may hand it over. */
    static const uint8_t complete[] = {255, 4, 93, 7, 8, 9};
    uint8_t out[128];
    uint16_t sequence, status;
    aic_sae_commit c;
    size_t n, i;

    memset(&c, 0, sizeof(c));
    c.group = 19;
    assert(!aic_sae_put_commit(out, sizeof(out), &c));
    c.scalar = scalar;
    c.scalar_length = sizeof(scalar);
    assert(!aic_sae_put_commit(out, sizeof(out), &c));
    c.element = element;
    c.element_length = sizeof(element);
    n = aic_sae_put_commit(out, sizeof(out), &c);
    assert(n == 104 && out[0] == 3 && out[2] == 1 && !out[4] && out[6] == 19);
    assert(out[8] == 1 && out[40] == 2);
    c.token = token;
    c.token_length = sizeof(token);
    n = aic_sae_put_commit(out, sizeof(out), &c);
    assert(n == 107 && !memcmp(out + 8, token, 3) && out[11] == 1 && out[43] == 2);
    c.h2e = 1;
    c.rejected = groups;
    c.rejected_length = sizeof(groups);
    n = aic_sae_put_commit(out, sizeof(out), &c);
    assert(n == 104 + 5 + 6 && out[4] == 126 && out[8] == 1);
    assert(!memcmp(out + 104, "\xff\x03\x5c\x14\x00", 5));
    assert(!memcmp(out + 109, complete, sizeof(complete)));
    c.token = complete;
    c.token_length = sizeof(complete);
    assert(aic_sae_put_commit(out, sizeof(out), &c) == n);
    assert(!memcmp(out + 109, complete, sizeof(complete)));
    for (i = 0; i < 104; i++)
        assert(!aic_sae_put_commit(out, i, &c));
    c.scalar_length = (size_t)-8;
    assert(!aic_sae_put_commit(out, sizeof(out), &c));

    assert(!aic_sae_put_confirm(out, sizeof(out), 1, NULL, 0));
    assert(!aic_sae_put_confirm(out, 39, 1, scalar, sizeof(scalar)));
    assert(aic_sae_put_confirm(out, 40, 0x102, scalar, sizeof(scalar)) == 40);
    assert(out[0] == 3 && out[2] == 2 && out[6] == 2 && out[7] == 1 && out[8] == 1);
    out[4] = 15;
    assert(aic_sae_get(out, 40, &sequence, &status) && sequence == 2 && status == 15);
    assert(!aic_sae_get(out, 5, &sequence, &status) && !aic_sae_get(NULL, 0, &sequence, &status));
    out[2] = 3;
    assert(!aic_sae_get(out, 40, &sequence, &status));
    out[2] = 1;
    out[0] = 0;
    assert(!aic_sae_get(out, 40, &sequence, &status));
}

/* What an access point answers when it does not go into a commit. */
static void test_sae_refusal(void)
{
    static const uint8_t token[3] = {7, 8, 9};
    static const uint8_t complete[] = {255, 4, 93, 7, 8, 9};
    static uint8_t large[255];
    uint8_t out[300];
    uint16_t sequence, status;
    size_t i;

    assert(aic_sae_put_refusal(out, sizeof(out), 77, 0x0114, 0, NULL, 0) == 8);
    assert(!memcmp(out, "\x03\x00\x01\x00\x4d\x00\x14\x01", 8));
    assert(aic_sae_get(out, 8, &sequence, &status) && sequence == 1 && status == 77);
    assert(aic_sae_put_refusal(out, sizeof(out), 1, 19, 1, NULL, 0) == 8 && out[4] == 1);
    /* The token as it is, or in its element, however it comes. */
    assert(aic_sae_put_refusal(out, sizeof(out), 76, 19, 0, token, 3) == 11);
    assert(!memcmp(out, "\x03\x00\x01\x00\x4c\x00\x13\x00\x07\x08\x09", 11));
    assert(aic_sae_put_refusal(out, sizeof(out), 76, 19, 1, token, 3) == 14);
    assert(!memcmp(out + 8, complete, sizeof(complete)));
    assert(aic_sae_put_refusal(out, sizeof(out), 76, 19, 1, complete, sizeof(complete)) == 14);
    assert(!memcmp(out + 8, complete, sizeof(complete)));
    /* Neither an acceptance, nor a token without its status or the reverse. */
    assert(!aic_sae_put_refusal(out, sizeof(out), 0, 19, 0, NULL, 0));
    assert(!aic_sae_put_refusal(out, sizeof(out), 126, 19, 1, NULL, 0));
    assert(!aic_sae_put_refusal(out, sizeof(out), 76, 19, 0, NULL, 0));
    assert(!aic_sae_put_refusal(out, sizeof(out), 77, 19, 0, token, 3));
    /* Every length that is too short, and a token that no element can hold. */
    for (i = 0; i < 8; i++)
        assert(!aic_sae_put_refusal(out, i, 77, 19, 0, NULL, 0));
    for (i = 0; i < 11; i++)
        assert(!aic_sae_put_refusal(out, i, 76, 19, 0, token, 3));
    for (i = 0; i < 14; i++)
        assert(!aic_sae_put_refusal(out, i, 76, 19, 1, token, 3));
    assert(aic_sae_put_refusal(out, sizeof(out), 76, 19, 1, large, 254) == 265);
    assert(!aic_sae_put_refusal(out, sizeof(out), 76, 19, 1, large, 255));
    assert(aic_sae_put_refusal(out, sizeof(out), 76, 19, 0, large, 255) == 263);
    assert(!aic_sae_put_refusal(out, sizeof(out), 76, 19, 0, token, (size_t)-1));
}

int main(void)
{
    /* TKIP group, TKIP and CCMP, 802.1X and PSK, MFP required */
    static const uint8_t mixed[] = {
        1, 0, 0, 0x0f, 0xac, 2, 2, 0, 0, 0x0f, 0xac, 2, 0, 0x0f, 0xac, 4,
        2, 0, 0, 0x0f, 0xac, 1, 0, 0x0f, 0xac, 2, 0xc0, 0};
    static const uint8_t list[] = {0, 2, 'a', 'b', 45, 1, 0, 191, 1, 9, 48, 5, 1};
    static const uint8_t little[6] = {5, 1, 0, 0, 0, 0};
    static const uint8_t big[6] = {0, 0, 0, 0, 1, 5};
    static const uint8_t none[6] = {0};
    uint8_t own[AIC_RSN_SIZE];
    aic_rsn rsn;
    size_t size, i;

    aic_rsn_put(own, 0, 0, 0);
    assert(own[0] == AIC_ELEMENT_RSN && own[1] == AIC_RSN_SIZE - 2);
    assert(parse(own + 2, own[1], &rsn));
    assert(rsn.group_ccmp && rsn.pairwise_ccmp && rsn.psk && !rsn.mfp_required);
    assert(parse(mixed, sizeof(mixed), &rsn));
    assert(!rsn.group_ccmp && rsn.pairwise_ccmp && rsn.psk && rsn.mfp_required);
    for (i = 0; i < sizeof(mixed); i++) {
        int ok = parse(mixed, i, &rsn);
        /* It may end behind each field. */
        assert(ok == (i == 2 || i == 6 || i == 16 || i >= 26));
        if (i < 26)
            assert(!ok || !rsn.psk);
    }
    for (i = 0; i < 200000; i++) {
        uint8_t noise[40];
        size_t k, n = (size_t)rand() % sizeof(noise);
        for (k = 0; k < n; k++)
            noise[k] = k < 2 ? k == 0 : (uint8_t)(rand() % 6);
        parse(noise, n, &rsn);
    }

    assert(aic_element(list, sizeof(list), 0, &size) == list + 2 && size == 2);
    assert(aic_element(list, sizeof(list), 191, &size) == list + 9 && size == 1);
    assert(!aic_element(list, sizeof(list), 48, &size) && !size); /* cut off */
    assert(!aic_element(NULL, 0, 48, &size));
    {
        /* HT, VHT, then HE capabilities and operation. */
        uint8_t he[] = {45, 0, 191, 0, 255, 0, 255, 22, 35, 1, 2, 3, 4, 5, 6,
                        7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
                        21, 255, 7, 36, 0, 0, 0, 0, 0xfe, 0xff};

        assert(aic_extension(he, sizeof(he), 35, &size) == he + 9 && size == 21);
        assert(aic_extension(he, sizeof(he), 36, &size) == he + 33 && size == 6);
        assert(!aic_extension(he, sizeof(he), 37, &size) && !size);
        assert(!aic_extension(NULL, 0, 35, &size));
        assert(aic_he_elements(he, sizeof(he)) == 3);
        assert(aic_he_elements(he, sizeof(he) - 1) == AIC_HE_CAPABILITIES);
        assert(aic_link_mode(he, sizeof(he), 1, 7) == AIC_MODE_HE);
        assert(aic_link_mode(he, sizeof(he), 0, 7) == AIC_MODE_HE);
        assert(aic_link_mode(he, sizeof(he), 1, 3) == AIC_MODE_VHT);
        assert(aic_link_mode(he, sizeof(he), 0, 3) == AIC_MODE_HT);
        for (size_t i = 0; i < 30; i++)
            assert(!(aic_he_elements(he, i) & AIC_HE_CAPABILITIES));
        he[7] = 21; /* too short: what follows is out of step */
        assert(!(aic_he_elements(he, sizeof(he)) & AIC_HE_CAPABILITIES));
        assert(aic_link_rate(AIC_MODE_HE, AIC_WIDTH_80) == 600400);
        assert(aic_link_rate(AIC_MODE_HE, AIC_WIDTH_40) == 286700);
        assert(aic_link_rate(AIC_MODE_HE, AIC_WIDTH_20) == 143300);
    }
    assert(aic_link_mode(list, sizeof(list), 1, 7) == AIC_MODE_VHT);
    assert(aic_link_mode(list, sizeof(list), 0, 7) == AIC_MODE_HT);
    assert(!aic_link_mode(list, 4, 1, 7));
    assert(aic_link_rate(AIC_MODE_VHT, AIC_WIDTH_80) == 433300);
    assert(aic_link_rate(AIC_MODE_HT, AIC_WIDTH_20) == 72200);
    assert(aic_link_rate(0, AIC_WIDTH_20) == 54000);

    assert(aic_sequence_count(little) == 0x105 && aic_sequence_count(big) == 0x105);
    assert(!aic_sequence_count(none));
    test_rsn();
    test_sae();
    test_sae_refusal();
    test_country();
    puts("PASS: RSN, Country and other elements, SAE frames, modes and rates, sequence counts");
    return 0;
}
