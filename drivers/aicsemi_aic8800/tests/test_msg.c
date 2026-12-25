/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of core/aic_msg.c. With -DAIC_VENDOR_HEADERS the layouts are also
 * compared with the vendor's lmac_msg.h. */
#undef NDEBUG
#include "../core/aic_msg.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const aic_radio d80 = {AIC_WIDTH_80, 1, 11, 1};

static void test_encoders(void)
{
    uint8_t out[512];
    aic_channel channels[AIC_SCAN_CHANNEL_MAX + 1] = {{0}};
    aic_ssid ssid = {4, "test"};
    aic_scan scan = {channels, 2, &ssid, 1, NULL, 3, 0x01020304, 1};

    channels[0] = (aic_channel){2412, AIC_BAND_2G4, 0, 20};
    channels[1] = (aic_channel){5180, AIC_BAND_5G, AIC_CHANNEL_PASSIVE, -1};

    memset(out, 0xaa, sizeof(out));
    assert(aic_put_stack_start(out, sizeof(out), 1, 0x20) == 4);
    assert(!memcmp(out, "\1\0\x20\0\xaa", 5));
    assert(aic_put_stack_start(out, 3, 1, 0) == 0);

    memset(out, 0xaa, sizeof(out));
    assert(aic_put_add_p2p_client(out, 9, mac) == 0);
    assert(aic_put_add_p2p_client(out, sizeof(out), mac) == 10);
    assert(out[8] == 1 && !memcmp(out + 2, mac, 6));
    assert(aic_put_add_station(out, sizeof(out), mac) == 10);
    assert(!out[8]);
    assert(!out[0] && !out[1] && !memcmp(out + 2, mac, 6) && !out[8]);
    assert(out[10] == 0xaa);

    memset(out, 0xaa, sizeof(out));
    assert(aic_put_scan(out, sizeof(out), &scan) == 376);
    assert(!memcmp(out, "\x6c\x09\0\0\x14\0\x3c\x14\1\1\xff\0", 12));
    assert(!memcmp(out + 252, "\4test\0", 6));
    assert(out[352] == 0xff && out[357] == 0xff && !out[358]);
    assert(out[366] == 3 && out[367] == 2 && out[368] == 1 && out[369] == 1);
    assert(!memcmp(out + 372, "\4\3\2\1\xaa", 5));
    assert(aic_put_scan(out, 375, &scan) == 0);
    scan.channel_count = AIC_SCAN_CHANNEL_MAX + 1;
    assert(aic_put_scan(out, sizeof(out), &scan) == 0);
    scan.channel_count = 2;
    ssid.length = 33;
    assert(aic_put_scan(out, sizeof(out), &scan) == 0);

    memset(out, 0xaa, sizeof(out));
    assert(aic_put_channels(out, sizeof(out), channels, 2) == 254);
    assert(out[0] == 0x6c && out[84] == 0x3c && out[252] == 1 && out[253] == 1);
    assert(out[254] == 0xaa);
    for (int i = 0; i < 15; i++)
        channels[i] = (aic_channel){2412, AIC_BAND_2G4, 0, 20};
    assert(aic_put_channels(out, sizeof(out), channels, 14) == 254);
    assert(aic_put_channels(out, sizeof(out), channels, 15) == 0);
}

static void test_decoders(void)
{
    uint8_t in[64] = {0}, got[6], vif = 9;
    char text[64];
    aic_scan_result result;
    aic_version version;

    assert(!aic_get_mac_address(in, 6, got));
    memcpy(in, mac, 6);
    assert(aic_get_mac_address(in, 6, got) && !memcmp(got, mac, 6));
    assert(!aic_get_mac_address(in, 5, got));
    in[0] = 1;
    assert(!aic_get_mac_address(in, 6, got));

    memcpy(in, "\3v1\n", 4);
    assert(aic_get_fw_version(in, 4, text, sizeof(text)));
    assert(!strcmp(text, "v1?"));
    assert(!aic_get_fw_version(in, 3, text, sizeof(text)));
    assert(!aic_get_fw_version(in, 4, text, 3));

    assert(!aic_get_add_if((const uint8_t *)"\1\2", 2, &vif) && vif == 9);
    assert(aic_get_add_if((const uint8_t *)"\0\2", 2, &vif) && vif == 2);

    memset(in, 0, sizeof(in));
    memcpy(in, "\4\0\x80\0\x6c\x09\0\xff\0\xc4", 10);
    memcpy(in + 12, "beac", 4);
    assert(aic_get_scan_result(in, 16, &result));
    assert(result.frame_control == 0x80 && result.frequency == 2412);
    assert(result.rssi == -60 && result.frame == in + 12);
    assert(result.frame_length == 4);
    assert(!aic_get_scan_result(in, 15, &result));
    assert(!aic_get_scan_result(in, 11, &result));

    in[24] = 32; in[25] = 0; in[26] = 4;
    assert(!aic_get_version(in, 26, &version));
    assert(aic_get_version(in, 27, &version));
    assert(version.max_stations == 32 && version.max_vifs == 4);
}

/* Exact-size heap copies let the address sanitizer catch any overread. */
static void test_random(void)
{
    srand(8800);
    for (int round = 0; round < 200000; round++) {
        size_t length = (size_t)rand() % 80;
        uint8_t *in = malloc(length ? length : 1), got[6], vif;
        char text[64];
        aic_scan_result result;
        aic_version version;

        assert(in);
        for (size_t i = 0; i < length; i++)
            in[i] = (uint8_t)(rand() % 4 ? rand() % 64 : rand());
        aic_get_version(in, length, &version);
        aic_get_mac_address(in, length, got);
        if (aic_get_fw_version(in, length, text, sizeof(text)))
            assert(strlen(text) < sizeof(text));
        aic_get_add_if(in, length, &vif);
        if (aic_get_scan_result(in, length, &result))
            assert(result.frame + result.frame_length <= in + length);
        free(in);
    }
}

/*
 * The parameters of a transfer on the message pipe: length and type, then
 * id, destination, source, parameter length and a pattern word. Destination,
 * source and pattern are never set by the firmware and differ every time.
 */
static const uint8_t *parameters(const uint8_t *in, size_t size, uint16_t id,
                                 size_t *length)
{
    *length = (size_t)(in[10] | in[11] << 8);
    assert((in[0] | in[1] << 8) == (int)*length + 12 && in[2] == 0x11);
    assert((in[4] | in[5] << 8) == id && *length + 16 <= size);
    return in + 16;
}

/* Replies of an AIC8800D80 on USB. */
static void test_board_replies(void)
{
    static const uint8_t start[2][20] = {
        {0x0e, 0, 0x11, 0, 0x7c, 0, 0xea, 0xdb, 0x47, 0x0b, 2, 0,
         0x38, 0x30, 0x39, 0xf9, 1, 0, 0x9c, 0},
        {0x0e, 0, 0x11, 0, 0x7c, 0, 0xee, 0xe3, 0x7c, 0x9e, 2, 0,
         0xac, 0x10, 0xbe, 0xc8, 1, 0, 0x08, 0x49}
    };
    /* The last three bytes of the address are replaced. */
    static const uint8_t address[24] = {
        0x12, 0, 0x11, 0, 0x74, 0, 0xdc, 0x85, 0xb4, 0xe4, 6, 0,
        0x20, 0x42, 0x3e, 0x17, 0xf4, 0xab, 0x5c, 0x11, 0x22, 0x33, 0x0d, 0x0b
    };
    /* The first 32 bytes are recorded. The rest follows from the values the
     * driver has printed; what it has not printed is zero. */
    static const uint8_t firmware[80] = {
        0x4c, 0, 0x11, 0, 0x81, 0, 0xb9, 0xdf, 0x76, 0x98, 0x40, 0,
        0x98, 0x58, 0x11, 0x05, 0x24, 'l', 'a', ' ', 'D', 'e', 'c', ' ',
        '0', '5', ' ', '2', '0', '2', '5', ' ', '1', '9', ':', '4', '5', ':',
        '4', '2', ' ', '-', ' ', 'g', '5', '8', '6', 'b', 'c', '1', 'e', '8'
    };
    static const uint8_t version[44] = {
        0x28, 0, 0x11, 0, 5, 0, 0x73, 0x45, 0x9b, 0xc9, 0x1c, 0,
        0xe8, 0, 0xcb, 0x96, 1, 1, 9, 6, 0xfb, 0xfd, 2, 0,
        0x47, 0x40, 1, 0, 0x11, 0x41, 0xe2, 0x5e, 0, 0, 0, 0,
        0xd7, 0x77, 0xe8, 1, 32, 0, 4, 0
    };
    const uint8_t *in;
    size_t length;
    uint8_t has_5g, got[6];
    char text[64];
    aic_version v;

    for (int i = 0; i < 2; i++) {
        in = parameters(start[i], sizeof(start[i]), AIC_MM_SET_STACK_START_CFM,
                        &length);
        has_5g = 0;
        assert(aic_get_stack_start(in, length, &has_5g) && has_5g == 1);
        assert(!aic_get_stack_start(in, length - 1, &has_5g));
    }
    in = parameters(address, sizeof(address), AIC_MM_GET_MAC_ADDR_CFM, &length);
    assert(aic_get_mac_address(in, length, got) && !memcmp(got, in, 6));
    in = parameters(firmware, sizeof(firmware), AIC_MM_GET_FW_VERSION_CFM,
                    &length);
    assert(aic_get_fw_version(in, length, text, sizeof(text)));
    assert(!strcmp(text, "la Dec 05 2025 19:45:42 - g586bc1e8"));
    in = parameters(version, sizeof(version), AIC_MM_VERSION_CFM, &length);
    assert(aic_get_version(in, length, &v));
    assert(v.lmac == 0x06090101 && v.phy1 == 0x5ee24111 &&
           v.features == 0x01e877d7);
    assert(v.max_stations == 32 && v.max_vifs == 4);
}

static void test_station_encoders(void)
{
    uint8_t out[AIC_REQUEST_MAX + 1], ies[AIC_IE_MAX + 1];
    static const size_t sizes[AIC_ABI_COUNT][4] = {
        {95, 10, 86, 24}, {95, 10, 86, 24}, {69, 10, 28, 264},
        {95, 25, 86, 576}
    };
    aic_channel channel = {5180, AIC_BAND_5G, AIC_CHANNEL_PASSIVE, 15};
    aic_connect connect = {{4, "test"}, NULL, NULL, 0x01020304, AIC_AUTH_SAE,
                           2, 1, 0, 3, ies, 5};
    aic_key key = {1, 5, 0, 1, AIC_SUITE_CCMP, ies, 16};
    aic_capabilities caps;
    aic_power_levels levels;
    aic_power_adjust adjust;
    aic_power_offset offset;
    aic_rf_calibration calibration = {1, 2, 3, 4, 5, 6, 7};
    const aic_radio narrow = {AIC_WIDTH_20, 1, 11, 1};
    int abi;

    for (size_t i = 0; i < sizeof(ies); i++)
        ies[i] = (uint8_t)(i + 1);

    aic_default_capabilities(&caps, AIC_MODE_HT | AIC_MODE_VHT | AIC_MODE_HE,
                             &d80);
    memset(out, 0xaa, sizeof(out));
    assert(aic_put_config(out, sizeof(out), &caps) == 112 && out[112] == 0xaa);
    assert(!memcmp(out, "\x63\x09\x1f\xff\0\0\0\1", 8));
    assert(!memcmp(out + 13, "\x96\0\1", 3));
    assert(!memcmp(out + 32, "\x31\x71\x98\x03\xfe\xff\x86\1\xfe\xff\x86\1",
                   12));
    assert(!memcmp(out + 44, "\0\0\2\0\0\0\6\xe0\x2b\x58\x0d\xc0\xcf\0\2\x30\0",
                   17));
    assert(!memcmp(out + 62, "\xfe\xff\xfe\xff\xff\xff\xff\xff\xff\xff\xff\xff"
                             "\x38\x1c\xc7\1\0", 17));
    assert(!memcmp(out + 100, "\xe8\3\2\1\1\1\0\1\1\0", 10));
    aic_default_capabilities(&caps, AIC_MODE_HT, &narrow);
    assert(aic_put_config(out, sizeof(out), &caps) == 112);
    assert(!memcmp(out, "\x21\x09\x1f\xff\0\0\0\0", 8) && out[13] == 72);
    assert(!memcmp(out + 102, "\0\1\0\0", 4));
    aic_default_capabilities(&caps, 0, &d80);
    assert(!caps.ht && !caps.vht && !caps.he);
    caps.max_width = 3;
    assert(!aic_put_config(out, sizeof(out), &caps));

    memset(&levels, 18, sizeof(levels));
    memset(&adjust, 1, sizeof(adjust));
    memset(&offset, -1, sizeof(offset));
    for (abi = 0; abi < AIC_ABI_COUNT; abi++) {
        const size_t *size = sizes[abi];

        memset(out, 0xaa, sizeof(out));
        assert(aic_put_power_levels(out, size[0], (aic_abi)abi, &levels) ==
               size[0]);
        assert(out[0] == 1 && out[68] == 18 && out[size[0]] == 0xaa);
        assert(!aic_put_power_levels(out, size[0] - 1, (aic_abi)abi, &levels));
        assert(aic_put_power_adjust(out, size[1], (aic_abi)abi, &adjust) ==
               size[1]);
        assert(!aic_put_power_adjust(out, size[1] - 1, (aic_abi)abi, &adjust));
        assert(aic_put_power_offset(out, size[2], (aic_abi)abi, &offset) ==
               size[2]);
        assert(out[27] == 0xff);
        assert(!aic_put_power_offset(out, size[2] - 1, (aic_abi)abi, &offset));
        memset(out, 0xaa, sizeof(out));
        assert(aic_put_rf_calibration(out, size[3], (aic_abi)abi,
                                      &calibration) == size[3]);
        assert(out[4] == 2 && out[20] == 6 && out[21] == 7);
        assert(out[size[3]] == 0xaa);
        assert(!aic_put_rf_calibration(out, size[3] - 1, (aic_abi)abi,
                                       &calibration));
    }
    assert(!aic_put_power_levels(out, sizeof(out), AIC_ABI_COUNT, &levels));

    memset(out, 0xaa, sizeof(out));
    assert(aic_put_connect(out, sizeof(out), &connect) == 320);
    assert(!memcmp(out, "\4test\0", 6) && out[34] == 0xff && out[39] == 0xff);
    assert(!memcmp(out + 40, "\xff\xff\0\0", 4));
    assert(!memcmp(out + 48, "\4\3\2\1\x88\x8e\5\0\3\0\0\3\1\2", 14));
    assert(!memcmp(out + 64, ies, 5) && !out[69] && out[320] == 0xaa);
    connect.channel = &channel;
    connect.bssid = mac;
    connect.ies_length = AIC_IE_MAX;
    assert(aic_put_connect(out, sizeof(out), &connect) == 320);
    assert(!memcmp(out + 34, mac, 6) && !memcmp(out + 40, "\x3c\x14\1\1\0", 5));
    assert(!aic_put_connect(out, 319, &connect));
    connect.ies_length = AIC_IE_MAX + 1;
    assert(!aic_put_connect(out, sizeof(out), &connect));

    assert(aic_put_scan_ies(out, sizeof(out), 1, ies, AIC_IE_MAX) == 260);
    assert(out[1] == 1 && out[2] == 1 && out[258] == 0);
    assert(aic_put_scan_ies(out, sizeof(out), 1, NULL, 0) == 260 && !out[0]);
    assert(!aic_put_scan_ies(out, sizeof(out), 1, ies, AIC_IE_MAX + 1));

    memset(out, 0xaa, sizeof(out));
    key.index = 1;
    assert(aic_put_key(out, sizeof(out), &key) == 44 && out[44] == 0xaa);
    assert(!memcmp(out, "\0\5\0\0\x10\0\0\0\1\2", 10) && out[24] == 0);
    assert(!memcmp(out + 40, "\2\1\0\1", 4));
    key.station = AIC_STATION_GROUP;
    assert(!aic_put_key(out, sizeof(out), &key));
    key.pairwise = 0;
    assert(aic_put_key(out, sizeof(out), &key) == 44);
    assert(out[0] == 1 && out[1] == 0xff && !out[43]);
    key.key_length = 32;
    assert(!aic_put_key(out, sizeof(out), &key));
    key.cipher = AIC_SUITE_TKIP;
    assert(aic_put_key(out, sizeof(out), &key) == 44);
    key.cipher = 12;
    assert(!aic_put_key(out, sizeof(out), &key));

    assert(aic_put_disconnect(out, sizeof(out), 1, 0x0203) == 4 &&
           !memcmp(out, "\3\2\1", 4));
    assert(aic_put_external_auth(out, sizeof(out), 1, 0x0203) == 4 &&
           !memcmp(out, "\1\0\3\2", 4));
    assert(aic_put_start(out, sizeof(out), 300, 20) == 72 &&
           !memcmp(out + 64, "\x2c\1\0\0\x14\0\0", 8));
    assert(aic_put_coex(out, sizeof(out), 1) == 16 && out[0] == 1);
    assert(aic_put_get_mac(out, sizeof(out)) == 4 && out[0] == 1);
    assert(aic_put_remove_if(out, sizeof(out), 1) == 1 && out[0] == 1);
    assert(!aic_put_remove_if(out, sizeof(out), 4));
    assert(aic_put_key_delete(out, sizeof(out), 9) == 1 && out[0] == 9);
    assert(aic_put_control_port(out, sizeof(out), 5, 7) == 2 && out[1] == 1);
    assert(!aic_put_control_port(out, sizeof(out), 36, 1));
    assert(aic_put_power_save(out, sizeof(out), 2) == 1 && out[0] == 2);
    assert(!aic_put_power_save(out, sizeof(out), 3));
    assert(aic_put_wake_magic(out, sizeof(out)) == AIC_WAKE_MAGIC_SIZE &&
           !memcmp(out, "\x08\0\0\0\x01\0\x2a\0\x06\0"
                        "\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff",
                   AIC_WAKE_MAGIC_SIZE));
    assert(!aic_put_wake_magic(out, AIC_WAKE_MAGIC_SIZE - 1));
    assert(!aic_put_wake_magic(NULL, sizeof(out)));
    {
        /* Seven bytes of ff, so that the stream is longer than it has to be. */
        const uint8_t own[6] = { 0x02, 0xff, 0x33, 0x44, 0x55, 0x66 };
        uint8_t packet[5 + 7 + 96 + 3];
        const size_t first = 5 + 7;
        memset(packet, 0x11, sizeof(packet));
        memset(packet + 5, 0xff, 7);
        for (int i = 0; i < 16; ++i)
            memcpy(packet + first + i * 6, own, 6);
        assert(aic_has_magic(packet, sizeof(packet), own));
        assert(aic_has_magic(packet + 6, 6 + 96, own));   /* nothing else */
        assert(!aic_has_magic(packet + 7, 5 + 96, own));  /* five of ff */
        assert(!aic_has_magic(packet, first + 95, own));  /* one byte short */
        packet[first + 95] ^= 1;
        assert(!aic_has_magic(packet, sizeof(packet), own));
        packet[first + 95] ^= 1;
        packet[first] ^= 1;
        assert(!aic_has_magic(packet, sizeof(packet), own));
        packet[first] ^= 1;
        packet[9] = 0;                                    /* two of ff are left */
        assert(!aic_has_magic(packet, sizeof(packet), own));
        assert(!aic_has_magic(NULL, 200, own) && !aic_has_magic(packet, 0, own));
        /* The address of all ones: the stream runs into it. */
        memset(packet, 0xff, sizeof(packet));
        assert(aic_has_magic(packet, 6 + 96, packet));
        assert(!aic_has_magic(packet, 6 + 95, packet));
    }
    uint32_t which;
    assert(aic_get_hwconfig(out, 4, &which) && which == AIC_HWCONFIG_WAKE);
    static const uint8_t host[4] = {10, 1, 2, 3};
    assert(aic_put_arp_answer(out, sizeof(out), 1, host) == AIC_ARP_ANSWER_SIZE &&
           !memcmp(out, "\x0a\x01\x02\x03\x01\x01\0\0", AIC_ARP_ANSWER_SIZE));
    assert(aic_put_arp_answer(out, sizeof(out), 1, NULL) == AIC_ARP_ANSWER_SIZE &&
           !memcmp(out, "\0\0\0\0\0\x01\0\0", AIC_ARP_ANSWER_SIZE));
    assert(!aic_put_arp_answer(out, AIC_ARP_ANSWER_SIZE - 1, 1, host));
    assert(!aic_put_arp_answer(NULL, sizeof(out), 1, host));
    assert(aic_put_receive_filter(out, sizeof(out), 1) == AIC_RECEIVE_FILTER_SIZE &&
           !memcmp(out, "\x8c\x84\x03\x35", AIC_RECEIVE_FILTER_SIZE));
    assert(aic_put_receive_filter(out, sizeof(out), 0) == AIC_RECEIVE_FILTER_SIZE &&
           !memcmp(out, "\x88\x84\x03\x35", AIC_RECEIVE_FILTER_SIZE));
    assert(!aic_put_receive_filter(out, AIC_RECEIVE_FILTER_SIZE - 1, 1));
    assert(!aic_put_receive_filter(NULL, sizeof(out), 1));
    assert(!aic_get_hwconfig(out, 3, &which));
    assert(!aic_get_hwconfig(NULL, 4, &which));
    assert(aic_put_rssi_threshold(out, sizeof(out), 1, -70, 4) == 3 &&
           out[1] == 0xba);
    assert(aic_put_station_info(out, sizeof(out), 1, 5) == 4 &&
           !memcmp(out, "\5sta", 4));
    assert(aic_put_station_info(out, sizeof(out), 0, 5) == 1);
    assert(aic_put_traffic(out, sizeof(out), 5, 1, 0) == 3 &&
           !memcmp(out, "\5\1", 3));
}

static void test_station_decoders(void)
{
    uint8_t in[AIC_CONNECT_RESULT_SIZE] = {0}, status, value;
    aic_connect_result result;
    aic_disconnect gone;
    aic_external_auth auth;
    aic_station_info info;
    aic_rssi_event rssi;
    aic_traffic_request traffic;
    aic_ps_change change;
    aic_tx_credits credits;
    aic_channel_switch move;
    aic_packet_loss loss;
    aic_channel_survey survey;
    aic_mic_failure failure;
    char text[8];

    memcpy(in + 2, mac, 6);
    in[9] = 1; in[10] = 5; in[12] = 1; in[14] = 3; in[16] = 4;
    in[820] = 7; in[824] = 0x3c; in[825] = 0x14; in[826] = 2; in[836] = 9;
    assert(aic_get_connect_result(in, sizeof(in), &result));
    assert(!result.status && !memcmp(result.bssid, mac, 6));
    assert(result.vif == 1 && result.station == 5 && result.qos);
    assert(result.request_ies == in + 20 && result.request_length == 3);
    assert(result.response_ies == in + 23 && result.response_length == 4);
    assert(result.association_id == 7 && result.frequency == 5180);
    assert(result.width == 2 && result.edca[0] == 9);
    assert(!aic_get_connect_result(in, sizeof(in) - 1, &result));
    in[15] = 3; /* 771 + 29 is the most that fits */
    in[16] = 29;
    assert(aic_get_connect_result(in, sizeof(in), &result));
    in[16] = 30;
    assert(!aic_get_connect_result(in, sizeof(in), &result));
    in[15] = 0;
    in[10] = AIC_STATION_MAX;
    assert(!aic_get_connect_result(in, sizeof(in), &result));
    in[0] = 1; /* a failure has no station */
    assert(aic_get_connect_result(in, sizeof(in), &result));
    in[9] = AIC_VIF_COUNT;
    assert(!aic_get_connect_result(in, sizeof(in), &result));

    memcpy(in, "\7\0\1\0\1\0", 6);
    assert(aic_get_disconnect(in, 6, AIC_ABI_USB, &gone));
    assert(gone.reason == 7 && gone.vif == 1 && gone.reassociating);
    assert(!aic_get_disconnect(in, 5, AIC_ABI_USB, &gone));
    assert(aic_get_disconnect(in, 4, AIC_ABI_PCIE, &gone));
    assert(!gone.reassociating);

    memset(in, 0, sizeof(in));
    memcpy(in, "\1\4test", 6);
    memcpy(in + 34, mac, 6);
    in[41] = 1;
    assert(aic_get_external_auth(in, 44, &auth));
    assert(auth.ssid.length == 4 && !memcmp(auth.ssid.bytes, "test", 5));
    assert(!memcmp(auth.bssid, mac, 6) && auth.akm == 0x100);
    in[1] = 33;
    assert(!aic_get_external_auth(in, 44, &auth));

    assert(aic_get_key_confirm((const uint8_t *)"\0\7", 2, &status, &value));
    assert(!status && value == 7);
    assert(!aic_get_key_confirm((const uint8_t *)"\0\7", 1, &status, &value));
    assert(aic_get_scan_end((const uint8_t *)"\1\2\3", 3, &status) &&
           status == 2);
    assert(aic_get_stack_start((const uint8_t *)"\2\0", 2, &value) &&
           value == 1);

    memset(in, 0, sizeof(in));
    in[8] = 0xc4;
    assert(aic_get_station_info(in, 32, AIC_ABI_USB, &info));
    in[0] = 0x0b; in[1] = 0x29; /* HE, 80 MHz, 0.8 us, MCS 11 */
    assert(aic_get_station_info(in, 28, AIC_ABI_PCIE, &info));
    assert(!aic_get_station_info(in, 28, AIC_ABI_USB, &info));
    assert(info.format == 5 && info.mcs == 11 && info.width == 2);
    assert(info.rssi == -60 && info.streams == 1);
    assert(info.tx_rate == 6004);
    in[0] = 0x89; in[1] = 0x20 | 2; /* VHT, 40 MHz, short GI, MCS 9 */
    assert(aic_get_station_info(in, 32, AIC_ABI_USB, &info));
    assert(info.format == 4 && info.tx_rate == 2000);
    in[0] = 11; in[1] = 0;
    assert(aic_get_station_info(in, 32, AIC_ABI_USB, &info));
    assert(info.tx_rate == 540);
    in[0] = 12;
    assert(aic_get_station_info(in, 32, AIC_ABI_USB, &info));
    assert(info.tx_rate == 0);
    {
        /* Receive vectors: bytes 0, 4 (legacy), 6, 7, 9, 11, 12. */
        static const struct { uint8_t v[16]; uint32_t rate; int format; } r[] = {
            {{0x25, 0, 0xc4, 0, 0, 0xc4, 0, 0, 0, 0, 0, 0, 11}, 6004, 5},
            {{0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 11 | 1 << 4}, 12009, 5},
            {{0x25, 0, 0, 0, 0, 0, 2 << 2, 0, 0, 0, 0, 0, 9}, 4083, 5},
            {{0x05, 0, 0, 0, 0, 0, 1 << 2, 4, 0, 0, 0, 0, 0}, 40, 5},
            {{0x26, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 << 5, 11}, 625, 6},
            {{0x26, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 6 << 5, 11}, 0, 6},
            {{0x25, 0, 0, 0, 0, 0, 3 << 2, 0, 0, 0, 0, 0, 9}, 0, 5},
            {{0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12}, 0, 5},
            {{0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 11}, 0, 5},
            {{0x24, 0, 0, 0, 0, 0, 4, 0, 0, 9}, 4333, 4},
            {{0x12, 0, 0, 0, 0, 0, 0, 7}, 1350, 2},
            {{0x12, 0, 0, 0, 0, 0, 4, 0x80 | 15}, 3000, 2},
            {{0x12, 0, 0, 0, 0, 0, 0, 32}, 0, 2},
            {{0x00, 0, 0, 100, 0xb0}, 60, 0},
            {{0x00, 0, 0, 100, 0xc0}, 540, 0},
            {{0x00, 0, 0, 100, 0x30}, 110, 0},
            {{0x00, 0, 0, 100, 0x50}, 0, 0},
            {{0x00}, 0, 0},
            {{0x09}, 0, 9},
        };

        for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
            assert(aic_get_receive_rate(r[i].v, &info) == r[i].rate);
            assert(info.format == r[i].format);
        }
    }

    memset(in, 0, sizeof(in));
    memcpy(in, "\1\1\xba", 3);
    assert(aic_get_rssi_event(in, 3, &rssi) && rssi.low && rssi.rssi == -70);
    memcpy(in, "\5\2\1", 3);
    assert(aic_get_traffic_request(in, 3, &traffic) && traffic.packets == 2 &&
           traffic.uapsd);
    assert(aic_get_ps_change(in, 2, &change) && change.asleep);
    assert(aic_get_tx_credits(in, 3, &credits) && credits.tid == 2 &&
           credits.credits == 1);
    in[1] = 9;
    assert(!aic_get_tx_credits(in, 3, &credits));
    memcpy(in, "\2\1\1\0", 4);
    assert(aic_get_channel_switch(in, 4, &move) && move.context == 2 &&
           move.remain_on_channel && move.vif == 1);
    assert(aic_get_channel_pre_switch(in, 1, &value) && value == 2);
    in[0] = 3;
    assert(!aic_get_channel_switch(in, 4, &move));
    assert(!aic_get_channel_pre_switch(in, 1, &value));
    memcpy(in, "\1\0", 2);
    memcpy(in + 2, mac, 6);
    in[8] = 3;
    assert(aic_get_channel_survey(in, 12, &survey) && survey.busy_ms == 3 &&
           !aic_get_channel_survey(in, 11, &survey));
    assert(aic_get_packet_loss(in, 12, &loss) && loss.packets == 3 &&
           !memcmp(loss.address, mac, 6));
    assert(aic_get_csa_traffic(in, 2, &value, &status) && value == 1 &&
           !status);
    memset(in, 0, sizeof(in));
    memcpy(in, mac, 6);
    in[16] = 1; in[17] = 2; in[18] = 1;
    assert(aic_get_mic_failure(in, 24, &failure) && failure.group &&
           failure.key_index == 2 && failure.vif == 1);
    assert(aic_get_fw_text((const uint8_t *)"\377\0\0\0ab\ncdefghi", 14, text,
                           sizeof(text)) && !strcmp(text, "ab?cdef"));
}

/* Every decoder on the same random message. */
static void decode_all(const uint8_t *in, size_t length)
{
    uint8_t a, b, c;
    char text[16];
    aic_connect_result result;
    aic_disconnect gone;
    aic_external_auth auth;
    aic_station_info info;
    aic_rssi_event rssi;
    aic_traffic_request traffic;
    aic_ps_change change;
    aic_tx_credits credits;
    aic_channel_switch move;
    aic_packet_loss loss;
    aic_channel_survey survey;
    aic_mic_failure failure;

    for (int abi = 0; abi < AIC_ABI_COUNT; abi++) {
        if (aic_get_disconnect(in, length, (aic_abi)abi, &gone))
            assert(gone.vif < AIC_VIF_COUNT);
        if (aic_get_station_info(in, length, (aic_abi)abi, &info))
            assert(info.tx_rate < 100000);
    }
    if (aic_get_connect_result(in, length, &result)) {
        assert(result.response_ies + result.response_length <= in + 820);
        assert(result.vif < AIC_VIF_COUNT);
        assert(result.status || result.station < AIC_STATION_MAX);
    }
    if (aic_get_external_auth(in, length, &auth))
        assert(auth.ssid.length <= AIC_SSID_MAX);
    if (aic_get_traffic_request(in, length, &traffic))
        assert(traffic.station < AIC_STATION_MAX);
    if (aic_get_tx_credits(in, length, &credits))
        assert(credits.tid < AIC_TID_MAX);
    if (aic_get_channel_switch(in, length, &move))
        assert(move.context < AIC_CONTEXT_MAX);
    if (aic_get_fw_text(in, length, text, sizeof(text)))
        assert(strlen(text) < sizeof(text));
    aic_get_stack_start(in, length, &a);
    aic_get_scan_end(in, length, &a);
    aic_get_connect_confirm(in, length, &a);
    aic_get_key_confirm(in, length, &a, &b);
    aic_get_rssi_event(in, length, &rssi);
    aic_get_ps_change(in, length, &change);
    aic_get_channel_pre_switch(in, length, &a);
    aic_get_csa_finish(in, length, &a, &b, &c);
    aic_get_csa_traffic(in, length, &a, &b);
    aic_get_packet_loss(in, length, &loss);
    aic_get_channel_survey(in, length, &survey);
    aic_get_mic_failure(in, length, &failure);
}

static void test_station_random(void)
{
    srand(8801);
    for (int round = 0; round < 100000; round++) {
        size_t length = (size_t)rand() % 60;
        uint8_t *in;

        if (round % 8 == 0)
            length = AIC_CONNECT_RESULT_SIZE - (size_t)(rand() % 3);
        in = malloc(length ? length : 1);
        assert(in);
        for (size_t i = 0; i < length; i++)
            in[i] = (uint8_t)(rand() % 3 ? rand() % 5 : rand());
        decode_all(in, length);
        free(in);
    }
}

#ifdef AIC_VENDOR_HEADERS
#include "lmac_msg.h"
_Static_assert(sizeof(struct scanu_start_req) == AIC_SCAN_START_SIZE, "scan");
_Static_assert(sizeof(struct me_chan_config_req) == AIC_CHAN_CONFIG_SIZE, "ch");
_Static_assert(sizeof(struct mm_add_if_req) == AIC_ADD_IF_SIZE, "add_if");
_Static_assert(sizeof(struct mm_set_stack_start_req) == AIC_STACK_START_SIZE,
               "stack");
_Static_assert(sizeof(struct mac_chan_def) == 6, "channel");
_Static_assert(sizeof(struct mac_ssid) == 33, "ssid");
_Static_assert(offsetof(struct scanu_start_req, ssid) == 252, "ssid");
_Static_assert(offsetof(struct scanu_start_req, bssid) == 352, "bssid");
_Static_assert(offsetof(struct scanu_start_req, vif_idx) == 366, "vif");
_Static_assert(offsetof(struct scanu_start_req, chan_cnt) == 367, "chan");
_Static_assert(offsetof(struct scanu_start_req, ssid_cnt) == 368, "ssids");
_Static_assert(offsetof(struct scanu_start_req, no_cck) == 369, "no_cck");
_Static_assert(offsetof(struct scanu_start_req, duration) == 372, "dwell");
_Static_assert(offsetof(struct mm_add_if_req, p2p) == 8, "p2p");
_Static_assert(offsetof(struct me_chan_config_req, chan5G) == 84, "5g");
_Static_assert(offsetof(struct me_chan_config_req, chan2G4_cnt) == 252, "n24");
_Static_assert(offsetof(struct mm_set_stack_start_req, set_vendor_info) == 2,
               "vendor");
_Static_assert(offsetof(struct mm_version_cfm, max_vif_nb) == 26, "version");
_Static_assert(offsetof(struct scanu_result_ind, rssi) == 9, "rssi");
_Static_assert(offsetof(struct scanu_result_ind, payload) ==
               AIC_SCAN_RESULT_HEADER, "payload");

/*
 * The remaining messages are compared field by field: encoded buffers are
 * read through the vendor's structures, and decoders get filled structures.
 * AIC_VENDOR_ABI names the tree that the header comes from.
 */
#define ID(ours, theirs) _Static_assert((int)(ours) == (int)(theirs), #ours)
ID(AIC_MM_GET_MAC_ADDR_REQ, MM_GET_MAC_ADDR_REQ);
ID(AIC_MM_SET_STACK_START_REQ, MM_SET_STACK_START_REQ);
ID(AIC_MM_GET_FW_VERSION_REQ, MM_GET_FW_VERSION_REQ);
ID(AIC_MM_ADD_IF_REQ, MM_ADD_IF_REQ);
ID(AIC_MM_VERSION_REQ, MM_VERSION_REQ);
ID(AIC_SCANU_START_REQ, SCANU_START_REQ);
ID(AIC_SCANU_RESULT_IND, SCANU_RESULT_IND);
ID(AIC_ME_CONFIG_REQ, ME_CONFIG_REQ);
ID(AIC_ME_CHAN_CONFIG_REQ, ME_CHAN_CONFIG_REQ);
ID(0, VIF_STA);
ID(AIC_CHANNEL_PASSIVE, CHAN_NO_IR);
ID(AIC_CHANNEL_DISABLED, CHAN_DISABLED);
ID(AIC_MM_RESET_REQ, MM_RESET_REQ);
ID(AIC_MM_RESET_CFM, MM_RESET_CFM);
ID(AIC_MM_START_REQ, MM_START_REQ);
ID(AIC_MM_START_CFM, MM_START_CFM);
ID(AIC_MM_VERSION_CFM, MM_VERSION_CFM);
ID(AIC_MM_ADD_IF_CFM, MM_ADD_IF_CFM);
ID(AIC_MM_REMOVE_IF_REQ, MM_REMOVE_IF_REQ);
ID(AIC_MM_REMOVE_IF_CFM, MM_REMOVE_IF_CFM);
ID(AIC_MM_KEY_ADD_REQ, MM_KEY_ADD_REQ);
ID(AIC_MM_KEY_ADD_CFM, MM_KEY_ADD_CFM);
ID(AIC_MM_KEY_DEL_REQ, MM_KEY_DEL_REQ);
ID(AIC_MM_KEY_DEL_CFM, MM_KEY_DEL_CFM);
ID(AIC_MM_CHANNEL_SWITCH_IND, MM_CHANNEL_SWITCH_IND);
ID(AIC_MM_CHANNEL_PRE_SWITCH_IND, MM_CHANNEL_PRE_SWITCH_IND);
ID(AIC_MM_PS_CHANGE_IND, MM_PS_CHANGE_IND);
ID(AIC_MM_TRAFFIC_REQ_IND, MM_TRAFFIC_REQ_IND);
ID(AIC_MM_CFG_RSSI_REQ, MM_CFG_RSSI_REQ);
ID(AIC_MM_CFG_RSSI_CFM, MM_CFG_RSSI_CFM);
ID(AIC_MM_RSSI_STATUS_IND, MM_RSSI_STATUS_IND);
ID(AIC_MM_CSA_FINISH_IND, MM_CSA_FINISH_IND);
ID(AIC_MM_CSA_TRAFFIC_IND, MM_CSA_TRAFFIC_IND);
ID(AIC_MM_PKTLOSS_IND, MM_PKTLOSS_IND);
ID(AIC_MM_CHANNEL_SURVEY_IND, MM_CHANNEL_SURVEY_IND);
ID(AIC_MM_SET_COEX_REQ, MM_SET_COEX_REQ);
ID(AIC_MM_SET_COEX_CFM, MM_SET_COEX_CFM);
ID(AIC_MM_SET_RF_CALIB_REQ, MM_SET_RF_CALIB_REQ);
ID(AIC_MM_SET_RF_CALIB_CFM, MM_SET_RF_CALIB_CFM);
ID(AIC_MM_GET_MAC_ADDR_CFM, MM_GET_MAC_ADDR_CFM);
ID(AIC_MM_GET_STA_INFO_REQ, MM_GET_STA_INFO_REQ);
ID(AIC_MM_GET_STA_INFO_CFM, MM_GET_STA_INFO_CFM);
ID(AIC_MM_SET_TXPWR_LVL_REQ, MM_SET_TXPWR_IDX_LVL_REQ);
ID(AIC_MM_SET_TXPWR_LVL_CFM, MM_SET_TXPWR_IDX_LVL_CFM);
ID(AIC_MM_SET_TXPWR_OFST_REQ, MM_SET_TXPWR_OFST_REQ);
ID(AIC_MM_SET_TXPWR_OFST_CFM, MM_SET_TXPWR_OFST_CFM);
ID(AIC_MM_SET_STACK_START_CFM, MM_SET_STACK_START_CFM);
ID(AIC_MM_GET_FW_VERSION_CFM, MM_GET_FW_VERSION_CFM);
ID(AIC_MM_SET_TXPWR_LVL_ADJ_REQ, MM_SET_TXPWR_LVL_ADJ_REQ);
ID(AIC_MM_SET_TXPWR_LVL_ADJ_CFM, MM_SET_TXPWR_LVL_ADJ_CFM);
ID(AIC_SCANU_START_CFM, SCANU_START_CFM);
ID(AIC_SCANU_VENDOR_IE_REQ, SCANU_VENDOR_IE_REQ);
ID(AIC_SCANU_VENDOR_IE_CFM, SCANU_VENDOR_IE_CFM);
ID(AIC_SCANU_START_ACCEPTED, SCANU_START_CFM_ADDTIONAL);
ID(AIC_SCANU_CANCEL_REQ, SCANU_CANCEL_REQ);
ID(AIC_SCANU_CANCEL_CFM, SCANU_CANCEL_CFM);
ID(AIC_ME_CONFIG_CFM, ME_CONFIG_CFM);
ID(AIC_ME_CHAN_CONFIG_CFM, ME_CHAN_CONFIG_CFM);
ID(AIC_ME_SET_CONTROL_PORT_REQ, ME_SET_CONTROL_PORT_REQ);
ID(AIC_ME_SET_CONTROL_PORT_CFM, ME_SET_CONTROL_PORT_CFM);
ID(AIC_ME_TKIP_MIC_FAILURE_IND, ME_TKIP_MIC_FAILURE_IND);
ID(AIC_ME_TX_CREDITS_UPDATE_IND, ME_TX_CREDITS_UPDATE_IND);
ID(AIC_ME_TRAFFIC_IND_REQ, ME_TRAFFIC_IND_REQ);
ID(AIC_ME_TRAFFIC_IND_CFM, ME_TRAFFIC_IND_CFM);
ID(AIC_ME_SET_PS_MODE_REQ, ME_SET_PS_MODE_REQ);
ID(AIC_ME_SET_PS_MODE_CFM, ME_SET_PS_MODE_CFM);
ID(AIC_SM_CONNECT_REQ, SM_CONNECT_REQ);
ID(AIC_SM_CONNECT_CFM, SM_CONNECT_CFM);
ID(AIC_SM_CONNECT_IND, SM_CONNECT_IND);
ID(AIC_SM_DISCONNECT_REQ, SM_DISCONNECT_REQ);
ID(AIC_SM_DISCONNECT_CFM, SM_DISCONNECT_CFM);
ID(AIC_SM_DISCONNECT_IND, SM_DISCONNECT_IND);
ID(AIC_SM_EXTERNAL_AUTH_IND, SM_EXTERNAL_AUTH_REQUIRED_IND);
ID(AIC_SM_EXTERNAL_AUTH_RSP, SM_EXTERNAL_AUTH_REQUIRED_RSP);
ID(AIC_SM_EXTERNAL_AUTH_CFM, SM_EXTERNAL_AUTH_REQUIRED_RSP_CFM);
ID(AIC_SUITE_WEP40, MAC_CIPHER_WEP40);
ID(AIC_SUITE_TKIP, MAC_CIPHER_TKIP);
ID(AIC_SUITE_CCMP, MAC_CIPHER_CCMP);
ID(AIC_SUITE_WEP104, MAC_CIPHER_WEP104);
ID(AIC_SUITE_SMS4, MAC_CIPHER_WPI_SMS4);
ID(AIC_SUITE_BIP_CMAC, MAC_CIPHER_BIP_CMAC_128);
ID(AIC_SUITE_GCMP, MAC_CIPHER_GCMP_128);
ID(AIC_SUITE_GCMP_256, MAC_CIPHER_GCMP_256);
ID(AIC_SUITE_CCMP_256, MAC_CIPHER_CCMP_256);
ID(AIC_SUITE_BIP_GMAC, MAC_CIPHER_BIP_GMAC_128);
ID(AIC_SUITE_BIP_GMAC_256, MAC_CIPHER_BIP_GMAC_256);
ID(AIC_SUITE_BIP_CMAC_256, MAC_CIPHER_BIP_CMAC_256);
ID(AIC_CONNECT_PORT_HOST, CONTROL_PORT_HOST);
ID(AIC_CONNECT_PORT_CLEAR, CONTROL_PORT_NO_ENC);
ID(AIC_CONNECT_NO_HT, DISABLE_HT);
ID(AIC_CONNECT_WPA, WPA_WPA2_IN_USE);
ID(AIC_CONNECT_MFP, MFP_IN_USE);
ID(AIC_CONNECT_REASSOCIATE, REASSOCIATION);
ID(AIC_CHANNEL_RADAR, CHAN_RADAR);
ID(AIC_CO_OK, CO_OK);
ID(AIC_CO_FAIL, CO_FAIL);
ID(AIC_CO_BUSY, CO_BUSY);
ID(AIC_CO_IN_PROGRESS, CO_OP_IN_PROGRESS);

#define ENCODED(type, name, call)                                             \
    struct type name;                                                         \
    memset(out, 0xaa, sizeof(out));                                           \
    assert((call) == sizeof(name) && out[sizeof(name)] == 0xaa);              \
    memcpy(&name, out, sizeof(name))

static void test_vendor_encoders(void)
{
    static const uint8_t bytes[AIC_IE_MAX] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const aic_abi abi = AIC_VENDOR_ABI;
    uint8_t out[AIC_REQUEST_MAX + 1];
    aic_channel channel = {5180, AIC_BAND_5G, AIC_CHANNEL_PASSIVE, 15};
    aic_connect connect = {{4, "test"}, mac, &channel, 0x01020304,
                           AIC_AUTH_SAE, 2, 1, 1, 3, bytes, 9};
    aic_key key = {1, 5, 0, 1, AIC_SUITE_CCMP, bytes, 16};
    aic_rf_calibration calibration = {1, 2, 3, 4, 5, 6, 7};
    aic_capabilities caps;
    aic_power_levels levels;
    aic_power_adjust adjust;
    aic_power_offset offset;

    for (size_t i = 0; i < sizeof(levels); i++)
        ((uint8_t *)&levels)[i] = (uint8_t)(i + 1);
    memcpy(&adjust, &levels, sizeof(adjust));
    memcpy(&offset, &levels, sizeof(offset));
    aic_default_capabilities(&caps, AIC_MODE_HT | AIC_MODE_VHT | AIC_MODE_HE,
                             &d80);
    caps.vht_rx_rate = 1; /* make every field different from its neighbour */
    caps.vht_tx_map = 2;
    caps.he_tx_map = 3;
    caps.he_uplink_ofdma = 1;
    caps.antenna_diversity = 0;
    caps.dynamic_power_save = 1;
    {
        ENCODED(me_config_req, v, aic_put_config(out, sizeof(out), &caps));
        assert(v.ht_cap.ht_capa_info == caps.ht_info);
        assert(v.ht_cap.a_mpdu_param == caps.ht_ampdu);
        assert(!memcmp(v.ht_cap.mcs_rate, caps.ht_mcs, 16));
        assert(!v.ht_cap.ht_extended_capa && !v.ht_cap.tx_beamforming_capa &&
               !v.ht_cap.asel_capa);
        assert(v.vht_cap.vht_capa_info == caps.vht_info);
        assert(v.vht_cap.rx_mcs_map == caps.vht_rx_map);
        assert(v.vht_cap.rx_highest == caps.vht_rx_rate);
        assert(v.vht_cap.tx_mcs_map == caps.vht_tx_map);
        assert(v.vht_cap.tx_highest == caps.vht_tx_rate);
        assert(!memcmp(v.he_cap.mac_cap_info, caps.he_mac, 6));
        assert(!memcmp(v.he_cap.phy_cap_info, caps.he_phy, 11));
        assert(v.he_cap.mcs_supp.rx_mcs_80 == caps.he_rx_map);
        assert(v.he_cap.mcs_supp.tx_mcs_80 == caps.he_tx_map);
        assert(v.he_cap.mcs_supp.rx_mcs_160 == 0xffff &&
               v.he_cap.mcs_supp.tx_mcs_160 == 0xffff &&
               v.he_cap.mcs_supp.rx_mcs_80p80 == 0xffff &&
               v.he_cap.mcs_supp.tx_mcs_80p80 == 0xffff);
        assert(!memcmp(v.he_cap.ppe_thres, caps.he_ppe, 25));
        assert(v.tx_lft == 1000 && v.phy_bw_max == 2 && v.ht_supp &&
               v.vht_supp && v.he_supp && v.he_ul_on && v.ps_on &&
               !v.ant_div_on && v.dpsm);
    }
    {
        ENCODED(mm_set_txpwr_lvl_req, v,
                aic_put_power_levels(out, sizeof(out), abi, &levels));
        assert(v.txpwr_lvl_v3.enable == 1);
        assert(!memcmp(v.txpwr_lvl_v3.pwrlvl_11b_11ag_2g4, levels.legacy_2g4,
                       12));
        assert(!memcmp(v.txpwr_lvl_v3.pwrlvl_11n_11ac_2g4, levels.ht_vht_2g4,
                       10));
        assert(!memcmp(v.txpwr_lvl_v3.pwrlvl_11ax_2g4, levels.he_2g4, 12));
        assert(!memcmp(v.txpwr_lvl_v3.pwrlvl_11a_5g, levels.legacy_5g, 12));
        assert(!memcmp(v.txpwr_lvl_v3.pwrlvl_11n_11ac_5g, levels.ht_vht_5g,
                       10));
        assert(!memcmp(v.txpwr_lvl_v3.pwrlvl_11ax_5g, levels.he_5g, 12));
    }
    {
        ENCODED(mm_set_txpwr_lvl_adj_req, v,
                aic_put_power_adjust(out, sizeof(out), abi, &adjust));
        assert(v.txpwr_lvl_adj.enable == 1);
        assert(!memcmp(v.txpwr_lvl_adj.pwrlvl_adj_tbl_2g4, adjust.band_2g4,
                       3));
        assert(!memcmp(v.txpwr_lvl_adj.pwrlvl_adj_tbl_5g, adjust.band_5g, 6));
    }
    {
        ENCODED(mm_set_txpwr_ofst_req, v,
                aic_put_power_offset(out, sizeof(out), abi, &offset));
        assert(v.txpwr_ofst2x.enable == 1);
        assert(!memcmp(v.txpwr_ofst2x.pwrofst2x_tbl_2g4, offset.band_2g4, 9));
        assert(!memcmp(v.txpwr_ofst2x.pwrofst2x_tbl_5g, offset.band_5g, 18));
    }
    {
        ENCODED(mm_set_rf_calib_req, v,
                aic_put_rf_calibration(out, sizeof(out), abi, &calibration));
        assert(v.cal_cfg_24g == 1 && v.cal_cfg_5g == 2 && v.param_alpha == 3);
        assert(v.bt_calib_en == 4 && v.bt_calib_param == 5);
        assert(v.xtal_cap == 6 && v.xtal_cap_fine == 7);
    }
    {
        ENCODED(mm_start_req, v, aic_put_start(out, sizeof(out), 300, 20));
        assert(v.uapsd_timeout == 300 && v.lp_clk_accuracy == 20);
    }
    {
        ENCODED(mm_set_coex_req, v, aic_put_coex(out, sizeof(out), 1));
        assert(v.bt_on == 1 && !v.disable_coexnull && !v.coex_timeslot_set);
    }
    {
        ENCODED(mm_get_mac_addr_req, v, aic_put_get_mac(out, sizeof(out)));
        assert(v.get == 1);
    }
    {
        ENCODED(mm_remove_if_req, v, aic_put_remove_if(out, sizeof(out), 1));
        assert(v.inst_nbr == 1);
    }
    {
        ENCODED(scanu_vendor_ie_req, v,
                aic_put_scan_ies(out, sizeof(out), 1, bytes, 9));
        assert(v.add_ie_len == 9 && v.vif_idx == 1 &&
               !memcmp(v.ie, bytes, 256));
    }
    {
        ENCODED(sm_connect_req, v,
                aic_put_connect(out, sizeof(out), &connect));
        assert(v.ssid.length == 4 && !memcmp(v.ssid.array, "test", 5));
        assert(!memcmp(&v.bssid, mac, 6));
        assert(v.chan.freq == 5180 && v.chan.band == 1 && v.chan.flags == 1);
        assert(v.flags == 0x01020304 && v.ie_len == 9);
        assert(!memcmp(&v.ctrl_port_ethertype, "\x88\x8e", 2));
        assert(v.listen_interval == 3 && v.dont_wait_bcmc &&
               v.auth_type == 3 && v.uapsd_queues == 1 && v.vif_idx == 2);
        assert(!memcmp(v.ie_buf, bytes, 256));
    }
    {
        ENCODED(sm_disconnect_req, v,
                aic_put_disconnect(out, sizeof(out), 1, 0x0203));
        assert(v.reason_code == 0x0203 && v.vif_idx == 1);
    }
    {
        ENCODED(sm_external_auth_required_rsp, v,
                aic_put_external_auth(out, sizeof(out), 1, 0x0203));
        assert(v.status == 0x0203 && v.vif_idx == 1);
    }
    {
        ENCODED(mm_key_add_req, v, aic_put_key(out, sizeof(out), &key));
        assert(v.key_idx == 0 && v.sta_idx == 5 && v.key.length == 16);
        assert(!memcmp(v.key.array, bytes, 16));
        assert(v.cipher_suite == MAC_CIPHER_CCMP && v.inst_nbr == 1 &&
               !v.spp && v.pairwise);
    }
    {
        ENCODED(mm_key_del_req, v, aic_put_key_delete(out, sizeof(out), 9));
        assert(v.hw_key_idx == 9);
    }
    {
        ENCODED(me_set_control_port_req, v,
                aic_put_control_port(out, sizeof(out), 5, 1));
        assert(v.sta_idx == 5 && v.control_port_open);
    }
    {
        ENCODED(me_set_ps_mode_req, v,
                aic_put_power_save(out, sizeof(out), 2));
        assert(v.ps_state == 2);
    }
#ifdef AICWF_ARP_OFFLOAD
    {
        static const uint8_t host[4] = {10, 1, 2, 3};
        ENCODED(mm_set_arpoffload_en_req, v,
                aic_put_arp_answer(out, sizeof(out), 1, host));
        assert(!memcmp(&v.ipaddr, host, 4) && v.enable == 1 && v.vif_idx == 1);
        ID(AIC_MM_SET_ARPOFFLOAD_REQ, MM_SET_ARPOFFLOAD_REQ);
        ID(AIC_MM_SET_ARPOFFLOAD_CFM, MM_SET_ARPOFFLOAD_CFM);
    }
    {
        ENCODED(mm_set_filter_req, v, aic_put_receive_filter(out, sizeof(out), 0));
        assert(v.filter == 0x35038488);
        ID(AIC_MM_SET_FILTER_REQ, MM_SET_FILTER_REQ);
        ID(AIC_MM_SET_FILTER_CFM, MM_SET_FILTER_CFM);
    }
#endif
#ifdef AIC_VENDOR_WAKE
    {
        /* It ends with bytes of any number, and the vendor sends one more. */
        struct { struct mm_set_wakeup_info_req v; uint8_t more[12]; } wake;
        const uint8_t *bytes = wake.v.mask_and_pattern;

        memset(&wake, 0, sizeof(wake));
        assert(aic_put_wake_magic(out, sizeof(out)) == sizeof(wake.v) + 11);
        memcpy(&wake, out, AIC_WAKE_MAGIC_SIZE);
        assert(wake.v.hwconfig_id == WAKEUP_INFO_REQ && wake.v.code == 1 &&
               wake.v.offset == AIC_WAKE_OFFSET && wake.v.length == 6);
        for (int i = 0; i < 12; i++)
            assert(bytes[i] == 0xff);
    }
    ID(AIC_MM_SET_VENDOR_HWCONFIG_REQ, MM_SET_VENDOR_HWCONFIG_REQ);
    ID(AIC_MM_SET_VENDOR_HWCONFIG_CFM, MM_SET_VENDOR_HWCONFIG_CFM);
#endif
    {
        ENCODED(mm_cfg_rssi_req, v,
                aic_put_rssi_threshold(out, sizeof(out), 1, -70, 4));
        assert(v.vif_index == 1 && v.rssi_thold == -70 && v.rssi_hyst == 4);
    }
    {
        ENCODED(me_traffic_ind_req, v,
                aic_put_traffic(out, sizeof(out), 5, 1, 0));
        assert(v.sta_idx == 5 && v.tx_avail == 1 && !v.uapsd);
    }
#ifdef AIC_VENDOR_COMPAT_INFO
    {
        ENCODED(mm_get_sta_info_compat_req, v,
                aic_put_station_info(out, sizeof(out), 1, 5));
        assert(v.sta_idx == 5 && !memcmp(v.pattern, "sta", 3));
    }
#else
    {
        ENCODED(mm_get_sta_info_req, v,
                aic_put_station_info(out, sizeof(out), 0, 5));
        assert(v.sta_idx == 5);
    }
#endif
}

/* The decoder must take the exact size and refuse one byte less. */
#define DECODES(v, call)                                                      \
    do {                                                                      \
        const uint8_t *in = (const uint8_t *)&(v);                            \
        size_t length = sizeof(v) - 1;                                        \
        assert(!(call));                                                      \
        length = sizeof(v);                                                   \
        assert(call);                                                         \
    } while (0)

static void test_vendor_decoders(void)
{
    const aic_abi abi = AIC_VENDOR_ABI;
    uint8_t a, b, c;

    {
        struct sm_connect_ind v = {0};
        aic_connect_result r;

        memcpy(&v.bssid, mac, 6);
        v.roamed = 1;
        v.vif_idx = 1;
        v.ap_idx = 5;
        v.ch_idx = 2;
        v.acm = 4;
        v.assoc_req_ie_len = 300;
        v.assoc_rsp_ie_len = 500;
        v.aid = 7;
        v.band = 1;
        v.center_freq = 5180;
        v.width = 2;
        v.center_freq1 = 5210;
        v.center_freq2 = 9;
        v.ac_param[0] = 10;
        v.ac_param[3] = 13;
        DECODES(v, aic_get_connect_result(in, length, &r));
        assert(!r.status && !memcmp(r.bssid, mac, 6) && r.roamed == 1);
        assert(r.vif == 1 && r.station == 5 && r.context == 2 && !r.qos &&
               r.acm == 4 && r.association_id == 7);
        assert(r.band == 1 && r.frequency == 5180 && r.width == 2 &&
               r.center1 == 5210 && r.center2 == 9);
        assert(r.edca[0] == 10 && r.edca[3] == 13);
        assert(r.request_ies == (const uint8_t *)v.assoc_ie_buf &&
               r.request_length == 300 && r.response_length == 500);
        assert(r.response_ies == r.request_ies + 300);
    }
    {
        struct sm_disconnect_ind v = {0};
        aic_disconnect r;

        v.reason_code = 0x0203;
        v.vif_idx = 1;
        DECODES(v, aic_get_disconnect(in, length, abi, &r));
        assert(r.reason == 0x0203 && r.vif == 1 && !r.reassociating);
        v.reassoc = 1;
        DECODES(v, aic_get_disconnect(in, length, abi, &r));
        assert(r.reassociating);
    }
    {
        struct sm_external_auth_required_ind v = {0};
        aic_external_auth r;

        v.vif_idx = 1;
        v.ssid.length = 4;
        memcpy(v.ssid.array, "test", 4);
        memcpy(&v.bssid, mac, 6);
        v.akm = 0x01020304;
        DECODES(v, aic_get_external_auth(in, length, &r));
        assert(r.vif == 1 && r.ssid.length == 4 &&
               !memcmp(r.ssid.bytes, "test", 4) && !memcmp(r.bssid, mac, 6) &&
               r.akm == 0x01020304);
    }
    {
        struct mm_get_sta_info_cfm v = {0};
        aic_station_info r;

        v.rate_info = 7 | 1 << 7 | 1 << 9 | 2 << 11;
        v.txfailed = 1;
        v.rssi = (u8)-60;
        v.chan_time = 2;
        v.chan_busy_time = 3;
        v.ack_fail_stat = 4;
        v.ack_succ_stat = 5;
        DECODES(v, aic_get_station_info(in, length, abi, &r));
        assert(r.tx_rate == 1500 && r.tx_failed == 1 && r.rssi == -60);
        assert(r.channel_time == 2 && r.channel_busy == 3 &&
               r.ack_failed == 4 && r.ack_succeeded == 5);
    }
    {
        struct mm_key_add_cfm v = {0};

        v.status = 1;
        v.hw_key_idx = 9;
        assert(aic_get_key_confirm((const uint8_t *)&v, sizeof(v), &a, &b));
        assert(a == 1 && b == 9);
    }
    {
        struct mm_set_stack_start_cfm v = {0};

        v.is_5g_support = 1;
        assert(aic_get_stack_start((const uint8_t *)&v, sizeof(v), &a) && a);
    }
    {
        struct scanu_start_cfm v = {0};

        v.status = 2;
        assert(aic_get_scan_end((const uint8_t *)&v, sizeof(v), &a) && a == 2);
    }
    {
        struct sm_connect_cfm v = {0};

        v.status = 8;
        DECODES(v, aic_get_connect_confirm(in, length, &a));
        assert(a == 8);
    }
    {
        struct mm_rssi_status_ind v = {0};
        aic_rssi_event r;

        v.vif_index = 1;
        v.rssi_status = 1;
        v.rssi = -70;
        DECODES(v, aic_get_rssi_event(in, length, &r));
        assert(r.vif == 1 && r.low && r.rssi == -70);
    }
    {
        struct mm_traffic_req_ind v = {0};
        aic_traffic_request r;

        v.sta_idx = 5;
        v.pkt_cnt = 2;
        v.uapsd = 1;
        DECODES(v, aic_get_traffic_request(in, length, &r));
        assert(r.station == 5 && r.packets == 2 && r.uapsd);
    }
    {
        struct mm_ps_change_ind v = {0};
        aic_ps_change r;

        v.sta_idx = 5;
        v.ps_state = 1;
        DECODES(v, aic_get_ps_change(in, length, &r));
        assert(r.station == 5 && r.asleep);
    }
    {
        struct me_tx_credits_update_ind v = {0};
        aic_tx_credits r;

        v.sta_idx = 5;
        v.tid = 3;
        v.credits = -2;
        DECODES(v, aic_get_tx_credits(in, length, &r));
        assert(r.station == 5 && r.tid == 3 && r.credits == -2);
    }
    {
        struct mm_channel_switch_ind v = {0};
        aic_channel_switch r;

        v.chan_index = 2;
        v.roc = 1;
        v.vif_index = 3;
        assert(aic_get_channel_switch((const uint8_t *)&v, sizeof(v), &r));
        assert(r.context == 2 && r.remain_on_channel && r.vif == 3);
    }
    {
        struct mm_channel_pre_switch_ind v = {0};

        v.chan_index = 2;
        DECODES(v, aic_get_channel_pre_switch(in, length, &a));
        assert(a == 2);
    }
    {
        struct mm_csa_finish_ind v = {0};

        v.vif_index = 1;
        v.status = 7;
        v.chan_idx = 2;
        DECODES(v, aic_get_csa_finish(in, length, &a, &b, &c));
        assert(a == 1 && b == 7 && c == 2);
    }
    {
        struct mm_csa_traffic_ind v = {0};

        v.vif_index = 1;
        v.enable = 1;
        DECODES(v, aic_get_csa_traffic(in, length, &a, &b));
        assert(a == 1 && b == 1);
    }
    {
        struct mm_channel_survey_ind v = {0};
        aic_channel_survey r;

        v.freq = 5180;
        v.noise_dbm = -93;
        v.chan_time_ms = 0x01020304;
        v.chan_time_busy_ms = 0x05060708;
        DECODES(v, aic_get_channel_survey(in, length, &r));
        assert(r.frequency == 5180 && r.noise == -93 &&
               r.time_ms == 0x01020304 && r.busy_ms == 0x05060708);
    }
    {
        struct mm_pktloss_ind v = {0};
        aic_packet_loss r;

        v.vif_index = 1;
        memcpy(&v.mac_addr, mac, 6);
        v.num_packets = 0x01020304;
        DECODES(v, aic_get_packet_loss(in, length, &r));
        assert(r.vif == 1 && !memcmp(r.address, mac, 6) &&
               r.packets == 0x01020304);
    }
    {
        struct me_tkip_mic_failure_ind v = {0};
        aic_mic_failure r;

        memcpy(&v.addr, mac, 6);
        v.ga = 1;
        v.keyid = 2;
        v.vif_idx = 1;
        assert(aic_get_mic_failure((const uint8_t *)&v, sizeof(v), &r));
        assert(!memcmp(r.address, mac, 6) && r.group && r.key_index == 2 &&
               r.vif == 1);
    }
#ifdef AIC_VENDOR_PANIC
    ID(AIC_MM_FW_PANIC_IND, MM_FW_PANIC_IND);
    ID(AIC_MM_FW_ASSERT_IND, MM_FW_ASSERT_IND);
    {
        struct fw_assert_info_ind v = {0};
        char text[8];

        _Static_assert(sizeof(struct fw_panic_info_ind) == sizeof(v) &&
                       offsetof(struct fw_panic_info_ind, info) ==
                           offsetof(struct fw_assert_info_ind, info), "panic");
        v.len = 4;
        memcpy(v.info, "oops", 4);
        assert(aic_get_fw_text((const uint8_t *)&v, sizeof(v), text,
                               sizeof(text)));
        assert(!strcmp(text, "oops"));
    }
#endif
}
#endif

int main(void)
{
    test_encoders();
    test_decoders();
    test_random();
    test_board_replies();
    test_station_encoders();
    test_station_decoders();
    test_station_random();
#ifdef AIC_VENDOR_HEADERS
    test_vendor_encoders();
    test_vendor_decoders();
#endif
    puts("AIC8800 messages: passed");
    return 0;
}
