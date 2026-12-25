#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the access point in core/aic_ap.c against a synthetic firmware.
# It runs with the address and with the thread sanitizer.
# When the vendor's Linux driver is available, the messages are also compared
# with the structures of each of its four trees:
#   AIC_VENDOR_SOURCE=<radxa-pkg/aic8800>/src tests/test_ap.sh
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
vendor=${AIC_VENDOR_SOURCE:-$root/../../out/ref/radxa-aic8800/src}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for name in aic_msg aic_data aic_ap; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror \
        "${sanitize[@]}" -c -o "$tmp/$name.o" "$root/core/$name.c"
    objects+=("$tmp/$name.o")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_ap.c" "${objects[@]}"
"$tmp/test"
# Two access points at the same time.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=thread -pthread \
    -DAIC_AP_THREADS -o "$tmp/threads" "$root/tests/test_ap.c" \
    "$root/core/aic_msg.c" "$root/core/aic_data.c" "$root/core/aic_ap.c"
"$tmp/threads"

if [[ ! -d $vendor ]]; then
    echo "AIC8800 access point messages: not compared, no vendor source"
    exit 0
fi

mkdir -p "$tmp/stub/linux"
cat > "$tmp/stub/linux/types.h" <<'EOF'
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8, __u8;
typedef int8_t s8, __s8;
typedef uint16_t u16, __u16, __le16, __be16;
typedef int16_t s16, __s16;
typedef uint32_t u32, __u32, __le32, __be32;
typedef int32_t s32, __s32;
typedef uint64_t u64, __u64, __le64, __be64;
typedef int64_t s64, __s64;
#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
#define BIT(n) (1UL << (n))
#define ETH_ALEN 6
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 12, 0)
EOF
for name in bitops bits version ieee80211; do
    echo '#include <linux/types.h>' > "$tmp/stub/linux/$name.h"
done
# compare <ABI> <tree>
compare() {
    local dir=$vendor/$2/aic8800_fdrv
    cat > "$tmp/vendor.c" <<'EOF'
#include <string.h>
#include "lmac_types.h"
#include "lmac_mac.h"
#include "lmac_msg.h"
#define DONE(m) do { memcpy(out, &m, sizeof(m)); return sizeof(m); } while (0)
size_t vendor_interface(uint8_t *out, const uint8_t *mac, int ap, int p2p)
{
    struct mm_add_if_req m;
    memset(&m, 0, sizeof(m));
    m.type = ap ? MM_AP : MM_STA;
    memcpy(&m.addr, mac, 6);
    m.p2p = p2p;
    DONE(m);
}
size_t vendor_beacon(uint8_t *out, int vif, const uint8_t *beacon, int length)
{
    struct apm_set_bcn_ie_req m;
    memset(&m, 0, sizeof(m));
    m.vif_idx = vif;
    m.bcn_ie_len = length;
    memcpy(m.bcn_ie, beacon, length);
    DONE(m);
}
size_t vendor_start(uint8_t *out, const uint8_t *rates, int count, int freq,
                    int band, int power, int center, int width, int length,
                    int tim, int interval, int flags, int vif)
{
    struct apm_start_req m;
    memset(&m, 0, sizeof(m));
    m.basic_rates.length = count;
    memcpy(m.basic_rates.array, rates, count);
    m.chan.freq = freq;
    m.chan.band = band;
    m.chan.tx_power = power;
    m.center_freq1 = center;
    m.ch_width = width;
    m.bcn_len = length;
    m.tim_oft = tim;
    m.bcn_int = interval;
    m.flags = flags;
    /* cfg80211 hands it over in network order: cpu_to_be16(ETH_P_PAE). */
    m.ctrl_port_ethertype = 0x8e88;
    m.tim_len = 6;
    m.vif_idx = vif;
    DONE(m);
}
size_t vendor_stop(uint8_t *out, int vif)
{
    struct apm_stop_req m;
    m.vif_idx = vif;
    DONE(m);
}
size_t vendor_change(uint8_t *out, int vif, int length, int tim, int csa,
                     int extended)
{
    struct mm_bcn_change_req m;
    memset(&m, 0, sizeof(m));
    m.bcn_len = length;
    m.tim_oft = tim;
    m.tim_len = 6;
    m.inst_nbr = vif;
    m.csa_oft[0] = csa;
    m.csa_oft[1] = extended;
    DONE(m);
}
size_t vendor_edca(uint8_t *out, int vif, int queue, unsigned value)
{
    struct mm_set_edca_req m;
    memset(&m, 0, sizeof(m));
    m.ac_param = value;
    m.hw_queue = queue;
    m.inst_nbr = vif;
    DONE(m);
}
size_t vendor_peer(uint8_t *out, const uint8_t *mac, const uint8_t *rates,
                   int count, const uint8_t *ht, const uint8_t *vht,
                   int flags, int aid, int queues, int period, int opmode,
                   int vif)
{
    struct me_sta_add_req m;
    memset(&m, 0, sizeof(m));
    memcpy(&m.mac_addr, mac, 6);
    m.rate_set.length = count;
    memcpy(m.rate_set.array, rates, count);
    m.ht_cap.ht_capa_info = ht[0] | ht[1] << 8;
    m.ht_cap.a_mpdu_param = ht[2];
    memcpy(m.ht_cap.mcs_rate, ht + 3, 16);
    m.ht_cap.ht_extended_capa = ht[19] | ht[20] << 8;
    m.ht_cap.tx_beamforming_capa =
        ht[21] | ht[22] << 8 | ht[23] << 16 | (unsigned)ht[24] << 24;
    m.ht_cap.asel_capa = ht[25];
    m.vht_cap.vht_capa_info =
        vht[0] | vht[1] << 8 | vht[2] << 16 | (unsigned)vht[3] << 24;
    m.vht_cap.rx_mcs_map = vht[4] | vht[5] << 8;
    m.vht_cap.rx_highest = vht[6] | vht[7] << 8;
    m.vht_cap.tx_mcs_map = vht[8] | vht[9] << 8;
    m.vht_cap.tx_highest = vht[10] | vht[11] << 8;
    m.flags = flags;
    m.aid = aid;
    m.uapsd_queues = queues;
    m.max_sp_len = period * 2;
    m.opmode = opmode;
    m.vif_idx = vif;
    DONE(m);
}
size_t vendor_peer_delete(uint8_t *out, int station)
{
    struct me_sta_del_req m;
    memset(&m, 0, sizeof(m));
    m.sta_idx = station;
    DONE(m);
}
size_t vendor_start_confirm(uint8_t *out)
{
    struct apm_start_cfm m = {.status = 0, .vif_idx = 1, .ch_idx = 2,
                              .bcmc_idx = 33};
    DONE(m);
}
size_t vendor_peer_confirm(uint8_t *out)
{
    struct me_sta_add_cfm m;
    memset(&m, 0, sizeof(m));
    m.sta_idx = 7;
    m.pm_state = 1;
    DONE(m);
}
size_t vendor_lost(uint8_t *out)
{
    struct mm_apm_staloss_ind m;
    memset(&m, 0, sizeof(m));
    m.sta_idx = 9;
    m.vif_idx = 3;
    DONE(m);
}
size_t vendor_absent(uint8_t *out)
{
    struct mm_p2p_vif_ps_change_ind m = {.vif_index = 2, .ps_state = 1};
    DONE(m);
}
const int vendor_ids[] = {
    MM_SET_EDCA_REQ, MM_SET_EDCA_CFM, MM_BCN_CHANGE_REQ, MM_BCN_CHANGE_CFM,
    MM_APM_STALOSS_IND, ME_STA_ADD_REQ, ME_STA_ADD_CFM, ME_STA_DEL_REQ,
    ME_STA_DEL_CFM, APM_START_REQ, APM_START_CFM, APM_STOP_REQ, APM_STOP_CFM,
    APM_SET_BEACON_IE_REQ, APM_SET_BEACON_IE_CFM, MM_P2P_VIF_PS_CHANGE_IND,
    STA_QOS_CAPA, STA_HT_CAPA, STA_VHT_CAPA, STA_MFP_CAPA, STA_OPMOD_NOTIF};
EOF
    "${CC:-cc}" -std=gnu11 -w -O1 -g -DCONFIG_RWNX_FULLMAC \
        -DNX_VIRT_DEV_MAX=4 -DNX_REMOTE_STA_MAX=32 -DNX_CHAN_CTXT_CNT=3 \
        -include "$tmp/stub/linux/types.h" -I"$tmp/stub" -I"$dir" \
        -c -o "$tmp/vendor.o" "$tmp/vendor.c"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
        -DAIC_VENDOR_ABI="$1" -o "$tmp/vendor" "$root/tests/test_ap.c" \
        "${objects[@]}" "$tmp/vendor.o"
    "$tmp/vendor"
}
compare AIC_ABI_USB USB/driver_fw/drivers/aic8800
compare AIC_ABI_SDIO SDIO/driver_fw/driver/aic8800
compare AIC_ABI_PCIE PCIE/driver_fw/driver/aic8800
compare AIC_ABI_PCIE_X2 PCIE/driver_fw/driver/aic8800d80x2
