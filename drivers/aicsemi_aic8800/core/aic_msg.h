/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 FullMAC messages: portable encoding and decoding.
 *
 * Message numbers and layouts follow the vendor driver (radxa-pkg/aic8800,
 * lmac_msg.h; Copyright (C) RivieraWaves, AICSemi). Everything here is
 * little endian on the wire and independent of the WDK and of the bus, so
 * the same code runs in the driver and in the host tests.
 */
#pragma once
#include "aic_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The firmware numbers messages as (task << 10) | index. */
enum {
    AIC_TASK_MM = 0,
    AIC_TASK_DBG = 1,
    AIC_TASK_SCANU = 4,
    AIC_TASK_ME = 5,
    AIC_TASK_SM = 6,
    AIC_TASK_HOST = 100
};

enum {
    AIC_MM_RESET_REQ = 0,
    AIC_MM_RESET_CFM = 1,
    AIC_MM_START_REQ = 2,
    AIC_MM_START_CFM = 3,
    AIC_MM_VERSION_REQ = 4,
    AIC_MM_VERSION_CFM = 5,
    AIC_MM_ADD_IF_REQ = 6,
    AIC_MM_ADD_IF_CFM = 7,
    AIC_MM_REMOVE_IF_REQ = 8,
    AIC_MM_REMOVE_IF_CFM = 9,
    AIC_MM_SET_FILTER_REQ = 14,
    AIC_MM_SET_FILTER_CFM = 15,
    AIC_MM_KEY_ADD_REQ = 36,
    AIC_MM_KEY_ADD_CFM = 37,
    AIC_MM_KEY_DEL_REQ = 38,
    AIC_MM_KEY_DEL_CFM = 39,
    AIC_MM_CHANNEL_SWITCH_IND = 68,
    AIC_MM_CHANNEL_PRE_SWITCH_IND = 69,
    AIC_MM_PS_CHANGE_IND = 73,
    AIC_MM_TRAFFIC_REQ_IND = 74,
    AIC_MM_CHANNEL_SURVEY_IND = 79, /* after each channel of a scan */
    AIC_MM_CFG_RSSI_REQ = 86,
    AIC_MM_RSSI_STATUS_IND = 87,
    AIC_MM_CSA_FINISH_IND = 88,
    AIC_MM_CSA_TRAFFIC_IND = 89,
    AIC_MM_PKTLOSS_IND = 96,
    AIC_MM_SET_ARPOFFLOAD_REQ = 97,
    AIC_MM_SET_ARPOFFLOAD_CFM = 98,
    AIC_MM_SET_COEX_REQ = 101,
    AIC_MM_SET_COEX_CFM = 102,
    AIC_MM_SET_RF_CALIB_REQ = 105,
    AIC_MM_SET_RF_CALIB_CFM = 106,
    AIC_MM_GET_MAC_ADDR_REQ = 115,
    AIC_MM_GET_MAC_ADDR_CFM = 116,
    AIC_MM_GET_STA_INFO_REQ = 117,
    AIC_MM_GET_STA_INFO_CFM = 118,
    AIC_MM_SET_TXPWR_LVL_REQ = 119,
    AIC_MM_SET_TXPWR_LVL_CFM = 120,
    AIC_MM_SET_TXPWR_OFST_REQ = 121,
    AIC_MM_SET_TXPWR_OFST_CFM = 122,
    AIC_MM_SET_STACK_START_REQ = 123,
    AIC_MM_SET_STACK_START_CFM = 124,
    AIC_MM_SET_VENDOR_HWCONFIG_REQ = 126, /* not in the tree of the D80X2 */
    AIC_MM_SET_VENDOR_HWCONFIG_CFM = 127,
    AIC_MM_GET_FW_VERSION_REQ = 128,
    AIC_MM_GET_FW_VERSION_CFM = 129,
    AIC_MM_CFG_RSSI_CFM = 134,
    AIC_MM_SET_TXPWR_LVL_ADJ_REQ = 137,
    AIC_MM_SET_TXPWR_LVL_ADJ_CFM = 138,
    AIC_MM_FW_PANIC_IND = 149, /* these two are not in the PCIe D80 tree */
    AIC_MM_FW_ASSERT_IND = 150,
    AIC_SCANU_START_REQ = 4096,
    AIC_SCANU_START_CFM = 4097, /* sent when the scan has ended */
    AIC_SCANU_RESULT_IND = 4100,
    AIC_SCANU_VENDOR_IE_REQ = 4103,
    AIC_SCANU_VENDOR_IE_CFM = 4104,
    AIC_SCANU_START_ACCEPTED = 4105, /* the immediate confirmation */
    AIC_SCANU_CANCEL_REQ = 4106,
    AIC_SCANU_CANCEL_CFM = 4107,
    AIC_ME_CONFIG_REQ = 5120,
    AIC_ME_CONFIG_CFM = 5121,
    AIC_ME_CHAN_CONFIG_REQ = 5122,
    AIC_ME_CHAN_CONFIG_CFM = 5123,
    AIC_ME_SET_CONTROL_PORT_REQ = 5124,
    AIC_ME_SET_CONTROL_PORT_CFM = 5125,
    AIC_ME_TKIP_MIC_FAILURE_IND = 5126,
    AIC_ME_TX_CREDITS_UPDATE_IND = 5131,
    AIC_ME_TRAFFIC_IND_REQ = 5132,
    AIC_ME_TRAFFIC_IND_CFM = 5133,
    AIC_ME_SET_PS_MODE_REQ = 5139,
    AIC_ME_SET_PS_MODE_CFM = 5140,
    AIC_SM_CONNECT_REQ = 6144,
    AIC_SM_CONNECT_CFM = 6145,
    AIC_SM_CONNECT_IND = 6146,
    AIC_SM_DISCONNECT_REQ = 6147,
    AIC_SM_DISCONNECT_CFM = 6148,
    AIC_SM_DISCONNECT_IND = 6149,
    AIC_SM_EXTERNAL_AUTH_IND = 6150,
    AIC_SM_EXTERNAL_AUTH_RSP = 6151,
    AIC_SM_EXTERNAL_AUTH_CFM = 6156
};

/*
 * Message structures differ slightly between the firmware interfaces. Each
 * value names the vendor tree that defines the layout, not the bus alone.
 */
typedef enum {
    AIC_ABI_USB = 0,
    AIC_ABI_SDIO = 1,
    AIC_ABI_PCIE = 2,    /* AIC8800D80 */
    AIC_ABI_PCIE_X2 = 3, /* AIC8800D80X2 */
    AIC_ABI_COUNT = 4
} aic_abi;

enum { AIC_BAND_2G4 = 0, AIC_BAND_5G = 1 };
enum {
    AIC_CHANNEL_PASSIVE = 1,
    AIC_CHANNEL_DISABLED = 2,
    AIC_CHANNEL_RADAR = 4
};
enum { AIC_WIDTH_20 = 0, AIC_WIDTH_40 = 1, AIC_WIDTH_80 = 2 };
enum { AIC_MODE_HT = 1, AIC_MODE_VHT = 2, AIC_MODE_HE = 4 };
enum { AIC_AUTH_OPEN = 0, AIC_AUTH_SHARED = 1, AIC_AUTH_FT = 2,
       AIC_AUTH_SAE = 3 };
enum { AIC_POWER_SAVE_OFF = 0, AIC_POWER_SAVE_ON = 1,
       AIC_POWER_SAVE_DYNAMIC = 2 };

/* Results of the connection manager's confirmations. */
enum { AIC_CO_OK = 0, AIC_CO_FAIL = 1, AIC_CO_BUSY = 8,
       AIC_CO_IN_PROGRESS = 9 };

/* The firmware's cipher numbers in MM_KEY_ADD_REQ. */
enum {
    AIC_SUITE_WEP40 = 0,
    AIC_SUITE_TKIP = 1,
    AIC_SUITE_CCMP = 2,
    AIC_SUITE_WEP104 = 3,
    AIC_SUITE_SMS4 = 4,
    AIC_SUITE_BIP_CMAC = 5,
    AIC_SUITE_GCMP = 6,
    AIC_SUITE_GCMP_256 = 7,
    AIC_SUITE_CCMP_256 = 8,
    AIC_SUITE_BIP_GMAC = 9,
    AIC_SUITE_BIP_GMAC_256 = 10,
    AIC_SUITE_BIP_CMAC_256 = 11,
    AIC_SUITE_NONE = 0xff
};

/* Flags of SM_CONNECT_REQ. */
enum {
    AIC_CONNECT_PORT_HOST = 0x01,
    AIC_CONNECT_PORT_CLEAR = 0x02,
    AIC_CONNECT_NO_HT = 0x04,
    AIC_CONNECT_WPA = 0x08,
    AIC_CONNECT_MFP = 0x10,
    AIC_CONNECT_REASSOCIATE = 0x20
};

enum {
    AIC_ETH_ALEN = 6,
    AIC_SSID_MAX = 32,
    AIC_MAX_CHANNELS_2G4 = 14,
    AIC_MAX_CHANNELS_5G = 28,
    AIC_SCAN_CHANNEL_MAX = AIC_MAX_CHANNELS_2G4 + AIC_MAX_CHANNELS_5G,
    AIC_SCAN_SSID_MAX = 3,
    AIC_STACK_START_SIZE = 4,
    AIC_ADD_IF_SIZE = 10,
    AIC_SCAN_START_SIZE = 376,
    AIC_CHAN_CONFIG_SIZE = 254,
    AIC_SCAN_RESULT_HEADER = 12,
    AIC_CONFIG_SIZE = 112,
    AIC_START_SIZE = 72,
    AIC_COEX_SIZE = 16,
    AIC_VENDOR_IE_SIZE = 260,
    AIC_CONNECT_SIZE = 320,
    AIC_CONNECT_RESULT_SIZE = 852,
    AIC_KEY_ADD_SIZE = 44,
    AIC_IE_MAX = 256,         /* in a scan or connect request */
    AIC_ASSOC_IE_MAX = 800,   /* request plus response */
    AIC_KEY_MAX = 32,
    AIC_REQUEST_MAX = 576,    /* the largest request of any ABI */
    AIC_VIF_COUNT = 4,
    AIC_STATION_MAX = 36,     /* 32 peers plus one group entry per VIF */
    AIC_STATION_GROUP = 0xff, /* "all stations" when a key is added */
    AIC_CONTEXT_MAX = 3,      /* channel contexts */
    AIC_TID_MAX = 9           /* TID 0-7 and the management queue */
};

typedef struct {
    uint16_t frequency; /* MHz */
    uint8_t band;
    uint8_t flags;
    int8_t max_power; /* dBm */
} aic_channel;

typedef struct {
    uint8_t length;
    uint8_t bytes[AIC_SSID_MAX];
} aic_ssid;

typedef struct {
    const aic_channel *channels;
    size_t channel_count;
    const aic_ssid *ssids; /* no entry: passive scan */
    size_t ssid_count;
    const uint8_t *bssid; /* NULL: any */
    uint8_t vif;
    uint32_t dwell_us; /* 0: firmware default */
    uint8_t no_cck;    /* no probe request at an 802.11b rate */
} aic_scan;

typedef struct {
    uint32_t lmac, machw1, machw2, phy1, phy2, features;
    uint16_t max_stations;
    uint8_t max_vifs;
} aic_version;

typedef struct {
    uint16_t frame_control;
    uint16_t frequency;
    uint8_t band;
    int8_t rssi;
    const uint8_t *frame; /* borrowed from the message */
    size_t frame_length;
} aic_scan_result;

/* ME_CONFIG: 802.11 capability fields in their over-the-air format. */
typedef struct {
    uint8_t ht, vht, he; /* supported */
    uint16_t ht_info;
    uint8_t ht_ampdu;
    uint8_t ht_mcs[16];
    uint32_t vht_info;
    uint16_t vht_rx_map, vht_rx_rate, vht_tx_map, vht_tx_rate;
    uint8_t he_mac[6];
    uint8_t he_phy[11];
    uint16_t he_rx_map, he_tx_map; /* up to 80 MHz; wider is unsupported */
    uint8_t he_ppe[25];
    uint8_t he_uplink_ofdma;
    uint8_t max_width; /* AIC_WIDTH_* */
    uint8_t power_save;
    uint8_t dynamic_power_save;
    uint8_t antenna_diversity;
    uint16_t tx_lifetime_ms;
} aic_capabilities;

/* Transmit power in dBm per rate. The first four 11a entries are unused. */
typedef struct {
    int8_t legacy_2g4[12]; /* 1, 2, 5.5, 11, 6 ... 54 Mbit/s */
    int8_t ht_vht_2g4[10];
    int8_t he_2g4[12];
    int8_t legacy_5g[12];
    int8_t ht_vht_5g[10];
    int8_t he_5g[12];
} aic_power_levels;

/* Channel groups: 1-4, 5-9, 10-13; 42, 58, 106, 122, 138, 155. */
typedef struct {
    int8_t band_2g4[3];
    int8_t band_5g[6];
} aic_power_adjust;

/* The vendor calls the unit "2x", probably half dB: [rate][channel group]. */
typedef struct {
    int8_t band_2g4[3][3]; /* 11b, OFDM high rate, OFDM low rate */
    int8_t band_5g[3][6];  /* OFDM low, high, middle rate */
} aic_power_offset;

typedef struct {
    uint32_t calibrate_2g4, calibrate_5g; /* bit masks of the steps */
    uint32_t alpha;
    uint32_t bt_enable, bt_parameter;
    uint8_t xtal_cap, xtal_fine; /* 0: keep the fused value */
} aic_rf_calibration;

typedef struct {
    aic_ssid ssid;
    const uint8_t *bssid;       /* NULL: any */
    const aic_channel *channel; /* NULL: any */
    uint32_t flags;             /* AIC_CONNECT_* */
    uint8_t auth;               /* AIC_AUTH_* */
    uint8_t vif;
    uint8_t uapsd_queues;
    uint8_t skip_group_traffic; /* do not wake for broadcast frames */
    uint16_t listen_interval;   /* 0: firmware default */
    const uint8_t *ies;
    size_t ies_length;
} aic_connect;

typedef struct {
    uint16_t status; /* IEEE 802.11 status code */
    uint8_t bssid[AIC_ETH_ALEN];
    uint8_t roamed;
    uint8_t vif;
    uint8_t station; /* the AP's index; valid when status is 0 */
    uint8_t context;
    uint8_t qos;
    uint8_t acm; /* access categories that need admission control */
    uint16_t association_id;
    uint8_t band;
    uint8_t width;
    uint16_t frequency;
    uint32_t center1, center2;
    uint32_t edca[4];
    const uint8_t *request_ies; /* borrowed from the message */
    size_t request_length;
    const uint8_t *response_ies;
    size_t response_length;
} aic_connect_result;

typedef struct {
    uint16_t reason; /* IEEE 802.11 reason code */
    uint8_t vif;
    uint8_t reassociating; /* the firmware moves to another AP by itself */
} aic_disconnect;

typedef struct {
    uint8_t vif;
    aic_ssid ssid;
    uint8_t bssid[AIC_ETH_ALEN];
    uint32_t akm; /* passed on unchanged */
} aic_external_auth;

typedef struct {
    uint8_t vif;
    uint8_t station; /* AIC_STATION_GROUP for a group key */
    uint8_t index;   /* only used for group keys */
    uint8_t pairwise;
    uint8_t cipher;
    const uint8_t *key; /* TKIP: key, TX MIC key, RX MIC key */
    size_t key_length;
} aic_key;

typedef struct {
    uint8_t format; /* 0, 1: legacy; 2, 3: HT; 4: VHT; 5-7: HE */
    uint8_t width;  /* AIC_WIDTH_* */
    uint8_t guard;  /* HT, VHT: 1 is short; HE: 0.8, 1.6, 3.2 us */
    uint8_t mcs;    /* legacy: index into the 12 legacy rates */
    uint8_t streams;
    uint32_t tx_rate; /* 100 kbit/s; 0 when the fields make no sense */
    uint32_t tx_failed;
    int8_t rssi;
    uint32_t channel_time, channel_busy;
    uint32_t ack_failed, ack_succeeded;
} aic_station_info;

typedef struct {
    uint8_t vif;
    uint8_t low; /* the level has dropped below the threshold */
    int8_t rssi;
} aic_rssi_event;

typedef struct {
    uint8_t station;
    uint8_t packets; /* 0: all buffered frames; 255: period interrupted */
    uint8_t uapsd;
} aic_traffic_request;

typedef struct {
    uint8_t station;
    uint8_t asleep;
} aic_ps_change;

typedef struct {
    uint8_t station;
    uint8_t tid;
    int8_t credits;
} aic_tx_credits;

typedef struct {
    uint8_t context;
    uint8_t remain_on_channel;
    uint8_t vif;
} aic_channel_switch;

typedef struct {
    uint16_t frequency; /* MHz */
    int8_t noise;       /* dBm */
    uint32_t time_ms, busy_ms;
} aic_channel_survey;

typedef struct {
    uint8_t vif;
    uint8_t address[AIC_ETH_ALEN];
    uint32_t packets;
} aic_packet_loss;

typedef struct {
    uint8_t address[AIC_ETH_ALEN];
    uint8_t group;
    uint8_t key_index;
    uint8_t vif;
} aic_mic_failure;

/*
 * Encoders return the payload length, or 0 when the arguments do not fit
 * the message or the buffer. They never write past capacity. Requests
 * without an encoder (RESET, VERSION, GET_FW_VERSION, SCANU_CANCEL) have an
 * empty payload.
 */
size_t aic_put_stack_start(uint8_t *out, size_t capacity, int start,
                           uint8_t vendor_info);
size_t aic_put_get_mac(uint8_t *out, size_t capacity);
size_t aic_put_add_station(uint8_t *out, size_t capacity,
                           const uint8_t mac[AIC_ETH_ALEN]);
size_t aic_put_remove_if(uint8_t *out, size_t capacity, uint8_t vif);
size_t aic_put_start(uint8_t *out, size_t capacity,
                     uint32_t uapsd_timeout_ms, uint16_t clock_accuracy_ppm);
size_t aic_put_coex(uint8_t *out, size_t capacity, int bluetooth);
/* The same as the client of a Wi-Fi Direct group. */
size_t aic_put_add_p2p_client(uint8_t *out, size_t capacity,
                              const uint8_t mac[AIC_ETH_ALEN]);
size_t aic_put_scan(uint8_t *out, size_t capacity, const aic_scan *scan);
size_t aic_put_scan_ies(uint8_t *out, size_t capacity, uint8_t vif,
                        const uint8_t *ies, size_t length);
size_t aic_put_channels(uint8_t *out, size_t capacity,
                        const aic_channel *channels, size_t count);
size_t aic_put_config(uint8_t *out, size_t capacity,
                      const aic_capabilities *capabilities);
size_t aic_put_power_levels(uint8_t *out, size_t capacity, aic_abi abi,
                            const aic_power_levels *levels);
size_t aic_put_power_adjust(uint8_t *out, size_t capacity, aic_abi abi,
                            const aic_power_adjust *adjust);
size_t aic_put_power_offset(uint8_t *out, size_t capacity, aic_abi abi,
                            const aic_power_offset *offset);
size_t aic_put_rf_calibration(uint8_t *out, size_t capacity, aic_abi abi,
                              const aic_rf_calibration *calibration);
size_t aic_put_connect(uint8_t *out, size_t capacity,
                       const aic_connect *connect);
size_t aic_put_disconnect(uint8_t *out, size_t capacity, uint8_t vif,
                          uint16_t reason);
size_t aic_put_external_auth(uint8_t *out, size_t capacity, uint8_t vif,
                             uint16_t status);
size_t aic_put_key(uint8_t *out, size_t capacity, const aic_key *key);
size_t aic_put_key_delete(uint8_t *out, size_t capacity, uint8_t hw_index);
size_t aic_put_control_port(uint8_t *out, size_t capacity, uint8_t station,
                            int open);
size_t aic_put_power_save(uint8_t *out, size_t capacity, uint8_t mode);
/* Wake the host for a magic packet: the synchronization stream, six bytes of ff,
 * behind the headers of Ethernet, IPv4 and UDP. That is all that the vendor asks
 * for; the address behind it is not compared.
 * aic_get_hwconfig(): which of the settings the answer is about. */
enum { AIC_WAKE_MAGIC_SIZE = 23, AIC_HWCONFIG_WAKE = 8, AIC_WAKE_OFFSET = 42 };
size_t aic_put_wake_magic(uint8_t *out, size_t capacity);
/* Whether the data has a magic packet for this address in it, at any place: the
 * synchronization stream and 16 times the address. */
int aic_has_magic(const uint8_t *data, size_t length, const uint8_t address[6]);
/* The firmware answers ARP requests for this IPv4 address (as on the wire), so
 * that they need not wake the host; NULL: no longer. */
enum { AIC_ARP_ANSWER_SIZE = 8 };
size_t aic_put_arp_answer(uint8_t *out, size_t capacity, uint8_t vif,
                          const uint8_t address[4]);
/* What the receiver of a station lets in. With group: what the firmware of the
 * D80 sets itself when an interface starts; without: no multicast frames, but
 * still broadcast ones, beacons and those for our own address. */
enum { AIC_RECEIVE_FILTER_SIZE = 4 };
size_t aic_put_receive_filter(uint8_t *out, size_t capacity, int group);
int aic_get_hwconfig(const uint8_t *in, size_t length, uint32_t *which);
size_t aic_put_rssi_threshold(uint8_t *out, size_t capacity, uint8_t vif,
                              int8_t threshold, uint8_t hysteresis);
/* marker: for firmware on USB and SDIO that is older than the D80X2. */
size_t aic_put_station_info(uint8_t *out, size_t capacity, int marker,
                            uint8_t station);
/* Tells the firmware whether frames wait for a peer that sleeps. */
size_t aic_put_traffic(uint8_t *out, size_t capacity, uint8_t station,
                       int available, int uapsd);

/* What tells the capabilities of the chips apart. */
typedef struct {
    uint8_t max_width; /* AIC_WIDTH_*; more than 80 MHz is not used */
    uint8_t streams;   /* 1 or 2 */
    uint8_t he_max_mcs; /* 9 or 11 */
    uint8_t short_guard_80; /* VHT at 80 MHz: 0 on the D80N family */
} aic_radio;
/*
 * The vendor's capabilities for a chip, reduced to the modes in the mask
 * (VHT needs HT, HE needs VHT).
 */
void aic_default_capabilities(aic_capabilities *capabilities, uint8_t modes,
                              const aic_radio *radio);

/* For experiments: takes back what may cost more than it gains. */
enum { AIC_WITHOUT_BEAMFORMING = 1, AIC_WITHOUT_LONG_AMSDU = 2 };
void aic_limit_capabilities(aic_capabilities *capabilities, unsigned without);

/* Decoders return 1 on success and 0 when the message is malformed. */
int aic_get_version(const uint8_t *in, size_t length, aic_version *version);
int aic_get_stack_start(const uint8_t *in, size_t length, uint8_t *has_5g);
int aic_get_mac_address(const uint8_t *in, size_t length,
                        uint8_t mac[AIC_ETH_ALEN]);
int aic_get_fw_version(const uint8_t *in, size_t length, char *text,
                       size_t capacity);
int aic_get_add_if(const uint8_t *in, size_t length, uint8_t *vif);
int aic_get_scan_result(const uint8_t *in, size_t length,
                        aic_scan_result *result);
int aic_get_scan_end(const uint8_t *in, size_t length, uint8_t *status);
int aic_get_connect_confirm(const uint8_t *in, size_t length,
                            uint8_t *status);
int aic_get_connect_result(const uint8_t *in, size_t length,
                           aic_connect_result *result);
int aic_get_disconnect(const uint8_t *in, size_t length, aic_abi abi,
                       aic_disconnect *disconnect);
int aic_get_external_auth(const uint8_t *in, size_t length,
                          aic_external_auth *auth);
int aic_get_key_confirm(const uint8_t *in, size_t length, uint8_t *status,
                        uint8_t *hw_index);
int aic_get_station_info(const uint8_t *in, size_t length, aic_abi abi,
                         aic_station_info *info);
/*
 * The rate of a received frame in 100 kbit/s, 0 if unknown. vector: the
 * AIC_RECEIVE_VECTOR bytes at AIC_RECEIVE_VECTOR_OFFSET of the descriptor in
 * front of every data frame. Of *how only the fields up to streams are set.
 */
enum { AIC_RECEIVE_VECTOR_OFFSET = 12, AIC_RECEIVE_VECTOR = 16 };
uint32_t aic_get_receive_rate(const uint8_t *vector, aic_station_info *how);
int aic_get_rssi_event(const uint8_t *in, size_t length,
                       aic_rssi_event *event);
int aic_get_traffic_request(const uint8_t *in, size_t length,
                            aic_traffic_request *request);
int aic_get_ps_change(const uint8_t *in, size_t length,
                      aic_ps_change *change);
int aic_get_tx_credits(const uint8_t *in, size_t length,
                       aic_tx_credits *credits);
int aic_get_channel_pre_switch(const uint8_t *in, size_t length,
                               uint8_t *context);
int aic_get_channel_switch(const uint8_t *in, size_t length,
                           aic_channel_switch *change);
int aic_get_csa_finish(const uint8_t *in, size_t length, uint8_t *vif,
                       uint8_t *status, uint8_t *context);
int aic_get_csa_traffic(const uint8_t *in, size_t length, uint8_t *vif,
                        uint8_t *enable);
int aic_get_channel_survey(const uint8_t *in, size_t length,
                           aic_channel_survey *survey);
int aic_get_packet_loss(const uint8_t *in, size_t length,
                        aic_packet_loss *loss);
int aic_get_mic_failure(const uint8_t *in, size_t length,
                        aic_mic_failure *failure);
/* The printable part of a firmware panic or assertion report. */
int aic_get_fw_text(const uint8_t *in, size_t length, char *text,
                    size_t capacity);

#ifdef __cplusplus
}
#endif
