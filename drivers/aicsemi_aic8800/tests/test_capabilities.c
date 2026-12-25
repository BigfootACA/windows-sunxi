/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compares aic_default_capabilities() with what the vendor's USB driver sends:
 * its own code (vendor.inc, cut out by test_capabilities.sh) fills in an
 * ME_CONFIG request for each chip. The kernel's definitions that it needs are
 * written down here from the 802.11 standard.
 */
#undef NDEBUG
#include "../core/aic_sta.h"
#include "../chip/aic_chip.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "lmac_msg.h"

/* HT capability information */
#define IEEE80211_HT_CAP_LDPC_CODING 0x0001
#define IEEE80211_HT_CAP_SUP_WIDTH_20_40 0x0002
#define IEEE80211_HT_CAP_GRN_FLD 0x0010
#define IEEE80211_HT_CAP_SGI_20 0x0020
#define IEEE80211_HT_CAP_SGI_40 0x0040
#define IEEE80211_HT_CAP_TX_STBC 0x0080
#define IEEE80211_HT_CAP_RX_STBC_SHIFT 8
#define IEEE80211_HT_CAP_MAX_AMSDU 0x0800
#define IEEE80211_HT_AMPDU_PARM_DENSITY_SHIFT 2
#define IEEE80211_HT_MAX_AMPDU_64K 3
#define IEEE80211_HT_MPDU_DENSITY_16 7
#define IEEE80211_HT_MCS_TX_DEFINED 1
/* VHT capability information */
#define IEEE80211_VHT_CAP_RXLDPC 0x00000010
#define IEEE80211_VHT_CAP_SHORT_GI_80 0x00000020
#define IEEE80211_VHT_CAP_TXSTBC 0x00000080
#define IEEE80211_VHT_CAP_RXSTBC_1 0x00000100
#define IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE 0x00000800
#define IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE 0x00001000
#define IEEE80211_VHT_CAP_BEAMFORMEE_STS_SHIFT 13
#define IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_SHIFT 16
#define IEEE80211_VHT_CAP_MU_BEAMFORMER_CAPABLE 0x00080000
#define IEEE80211_VHT_CAP_MU_BEAMFORMEE_CAPABLE 0x00100000
#define IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_SHIFT 23
#define IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK (7 << 23)
enum {
    IEEE80211_VHT_MCS_SUPPORT_0_7,
    IEEE80211_VHT_MCS_SUPPORT_0_8,
    IEEE80211_VHT_MCS_SUPPORT_0_9,
    IEEE80211_VHT_MCS_NOT_SUPPORTED
};
/* HE capabilities, by octet of the MAC and PHY fields */
enum {
    IEEE80211_HE_MCS_SUPPORT_0_7,
    IEEE80211_HE_MCS_SUPPORT_0_9,
    IEEE80211_HE_MCS_SUPPORT_0_11,
    IEEE80211_HE_MCS_NOT_SUPPORTED
};
#define IEEE80211_HE_MAC_CAP2_ALL_ACK 0x02
#define IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G 0x02
#define IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G 0x04
#define IEEE80211_HE_PHY_CAP1_LDPC_CODING_IN_PAYLOAD 0x20
#define IEEE80211_HE_PHY_CAP1_HE_LTF_AND_GI_FOR_HE_PPDUS_0_8US 0x40
#define IEEE80211_HE_PHY_CAP1_MIDAMBLE_RX_TX_MAX_NSTS 0x80
#define IEEE80211_HE_PHY_CAP2_MIDAMBLE_RX_TX_MAX_NSTS 0x01
#define IEEE80211_HE_PHY_CAP2_NDP_4x_LTF_AND_3_2US 0x02
#define IEEE80211_HE_PHY_CAP2_STBC_TX_UNDER_80MHZ 0x04
#define IEEE80211_HE_PHY_CAP2_STBC_RX_UNDER_80MHZ 0x08
#define IEEE80211_HE_PHY_CAP2_DOPPLER_RX 0x20
#define IEEE80211_HE_PHY_CAP3_DCM_MAX_CONST_RX_16_QAM 0x18
#define IEEE80211_HE_PHY_CAP3_DCM_MAX_RX_NSS_1 0x00
#define IEEE80211_HE_PHY_CAP3_RX_PARTIAL_BW_SU_IN_20MHZ_MU 0x40
#define IEEE80211_HE_PHY_CAP4_SU_BEAMFORMEE 0x01
#define IEEE80211_HE_PHY_CAP4_BEAMFORMEE_MAX_STS_UNDER_80MHZ_4 0x0c
#define IEEE80211_HE_PHY_CAP5_NG16_SU_FEEDBACK 0x40
#define IEEE80211_HE_PHY_CAP5_NG16_MU_FEEDBACK 0x80
#define IEEE80211_HE_PHY_CAP6_CODEBOOK_SIZE_42_SU 0x01
#define IEEE80211_HE_PHY_CAP6_CODEBOOK_SIZE_75_MU 0x02
#define IEEE80211_HE_PHY_CAP6_TRIG_SU_BEAMFORMING_FB 0x04
#define IEEE80211_HE_PHY_CAP6_TRIG_MU_BEAMFORMING_PARTIAL_BW_FB 0x08
#define IEEE80211_HE_PHY_CAP6_PARTIAL_BANDWIDTH_DL_MUMIMO 0x40
#define IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT 0x80
#define IEEE80211_HE_PHY_CAP8_20MHZ_IN_40MHZ_HE_PPDU_IN_2G 0x02
#define IEEE80211_HE_PHY_CAP9_RX_FULL_BW_SU_USING_MU_WITH_COMP_SIGB 0x10
#define IEEE80211_HE_PHY_CAP9_RX_FULL_BW_SU_USING_MU_WITH_NON_COMP_SIGB 0x20

/* The kernel's structures, as far as the vendor's code uses them. */
enum nl80211_band { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ };
struct ieee80211_mcs_info {
    u8 rx_mask[10];
    __le16 rx_highest;
    u8 tx_params;
    u8 reserved[3];
} __packed;
struct ieee80211_sta_ht_cap {
    u16 cap;
    bool ht_supported;
    u8 ampdu_factor, ampdu_density;
    struct ieee80211_mcs_info mcs;
};
struct ieee80211_sta_vht_cap {
    bool vht_supported;
    u32 cap;
    struct { __le16 rx_mcs_map, rx_highest, tx_mcs_map, tx_highest; } vht_mcs;
};
struct ieee80211_sta_he_cap {
    bool has_he;
    struct { u8 mac_cap_info[6], phy_cap_info[11]; } he_cap_elem;
    struct {
        __le16 rx_mcs_80, tx_mcs_80, rx_mcs_160, tx_mcs_160, rx_mcs_80p80,
            tx_mcs_80p80;
    } he_mcs_nss_supp;
    u8 ppe_thres[25];
};
struct ieee80211_sband_iftype_data { struct ieee80211_sta_he_cap he_cap; };
struct ieee80211_supported_band {
    struct ieee80211_sta_ht_cap ht_cap;
    struct ieee80211_sta_vht_cap vht_cap;
    struct ieee80211_sband_iftype_data *iftype_data;
    int n_iftype_data;
};
struct wiphy { struct ieee80211_supported_band *bands[2]; };
struct usbdev { int chipid; };
struct rwnx_mod_params;
struct rwnx_hw {
    struct wiphy *wiphy;
    struct usbdev *usbdev;
    struct rwnx_mod_params *mod_params;
    bool band_5g_support;
};

#define cpu_to_le16(v) ((__le16)(v))
#define cpu_to_le32(v) ((__le32)(v))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define RWNX_DBG(...) ((void)0)
#define AICWFDBG(...) ((void)0)
#define COMMON_PARAM(name, softmac, fullmac) .name = fullmac,
#define SOFTMAC_PARAM(name, value)
#define FULLMAC_PARAM(name, value) .name = value,
#define IEEE80211_WMM_IE_STA_QOSINFO_AC_VO 1
#define NX_TX_PAYLOAD_MAX 6
#define RWNX_TX_LIFETIME_MS 1000
#ifndef ENOMEM
#define ENOMEM 12
#endif

static struct me_config_req sent;
static void *rwnx_msg_zalloc(int id, int to, int from, size_t length)
{
    assert(id == ME_CONFIG_REQ && to == TASK_ME && length == sizeof(sent));
    (void)from;
    memset(&sent, 0, sizeof(sent));
    return &sent;
}
static int rwnx_send_msg(struct rwnx_hw *hw, const void *message, int wait,
                         int reply, void *result)
{
    (void)hw; (void)wait; (void)result;
    assert(message == &sent && reply == ME_CONFIG_CFM);
    return 0;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#include "vendor.inc"
#pragma GCC diagnostic pop

static void vendor_configures(int chip, bool has_5g)
{
    struct ieee80211_sband_iftype_data he = {.he_cap = RWNX_HE_CAPABILITIES};
    struct ieee80211_supported_band low = {
        RWNX_HT_CAPABILITIES, RWNX_VHT_CAPABILITIES, &he, 1}, high = low;
    struct wiphy wiphy = {{&low, &high}};
    struct usbdev usb = {chip};
    struct rwnx_mod_params parameters = rwnx_mod_params;
    struct rwnx_hw hw = {&wiphy, &usb, &parameters, has_5g};

    vendor_limits(&hw);
    rwnx_set_vht_capa(&hw, &wiphy);
    rwnx_set_he_capa(&hw, &wiphy);
    rwnx_set_ht_capa(&hw, &wiphy);
    assert(!rwnx_send_me_config_req(&hw));
}

int main(void)
{
    static const struct {
        const char *name;
        int chip;
        bool has_5g;
        uint16_t vendor, product;
    } chips[] = {
        {"AIC8801", PRODUCT_ID_AIC8801, true, 0xa69c, 0x8801},
        {"AIC8800DC", PRODUCT_ID_AIC8800DC, false, 0xa69c, 0x88dc},
        {"AIC8800DW", PRODUCT_ID_AIC8800DW, false, 0xa69c, 0x88dd},
        {"AIC8800DLN", PRODUCT_ID_AIC8800DLN, false, 0x368b, 0x8871},
        {"AIC8800D80N", PRODUCT_ID_AIC8800D80N, true, 0x368b, 0x8d45},
        {"AIC8800D80", PRODUCT_ID_AIC8800D81, true, 0xa69c, 0x8d81},
        {"AIC8800D80X2", PRODUCT_ID_AIC8800D81X2, true, 0x368b, 0x8d91},
        {"AIC8800D89X2", PRODUCT_ID_AIC8800D89X2, true, 0x368b, 0x8d99},
    };
    int failed = 0;

    assert(sizeof(sent) == 112);
    for (size_t i = 0; i < sizeof(chips) / sizeof(chips[0]); i++) {
        aic_sta_config config;
        uint8_t out[112], theirs[112];

        assert(aic_sta_config_device(&config,
                                  aic_device_find(AIC_BUS_USB, chips[i].vendor,
                                                  chips[i].product), 0,
                                  AIC_MODE_HT | AIC_MODE_VHT | AIC_MODE_HE,
                                  AIC_WIDTH_80));
        assert(aic_put_config(out, sizeof(out),
                              &config.capabilities) == sizeof(out));
        vendor_configures(chips[i].chip, chips[i].has_5g);
        memcpy(theirs, &sent, sizeof(theirs));
        for (size_t k = 0; k < sizeof(out); k++) {
            if (out[k] == theirs[k])
                continue;
            printf("%s: byte %zu is %02x, vendor %02x\n", chips[i].name, k,
                   out[k], theirs[k]);
            failed = 1;
        }
    }
    if (!failed)
        puts("AIC8800 capabilities, compared with the vendor's: passed");
    return failed;
}
