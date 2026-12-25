#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the Wi-Fi Direct device role and of the arbiter in aic_share.c,
# with the address and undefined behaviour sanitizers. When the vendor's Linux
# driver is available, the messages are also compared with what the code of each
# of its four trees sends:
#   AIC_VENDOR_SOURCE=<radxa-pkg/aic8800>/src tests/test_p2p.sh
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
vendor=${AIC_VENDOR_SOURCE:-$root/../../out/ref/radxa-aic8800/src}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for name in aic_msg aic_share aic_p2p; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror \
        "${sanitize[@]}" -c -o "$tmp/$name.o" "$root/core/$name.c"
    objects+=("$tmp/$name.o")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_p2p.c" "${objects[@]}"
"$tmp/test"

if [[ ! -d $vendor ]]; then
    echo "AIC8800 Wi-Fi Direct messages: not compared, no vendor source"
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
# cut_function NAME FILE
cut_function() { sed -n "/^[a-z].*[ *\t]$1(.*[^;]\$/,/^}/p" "$2"; }
# compare <ABI> <tree>
compare() {
    local dir=$vendor/$2/aic8800_fdrv
    {
        cat <<'EOF'
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "lmac_types.h"
#include "lmac_mac.h"
#include "lmac_msg.h"
#define RWNX_DBG(...) ((void)0)
#define dev_err(...) ((void)0)
enum { NL80211_CHAN_WIDTH_20_NOHT, NL80211_CHAN_WIDTH_20,
       NL80211_CHAN_WIDTH_40, NL80211_CHAN_WIDTH_80,
       NL80211_CHAN_WIDTH_80P80, NL80211_CHAN_WIDTH_160 };
enum { NL80211_CHAN_NO_HT };
struct ieee80211_channel { int band; u16 center_freq; int max_power;
                           u32 flags; };
struct cfg80211_chan_def { struct ieee80211_channel *chan; int width;
                           u32 center_freq1, center_freq2; };
struct rwnx_hw { void *dev; };
struct rwnx_vif { u8 vif_index; };
/* As in the kernel for a channel without HT. */
static void cfg80211_chandef_create(struct cfg80211_chan_def *def,
                                    struct ieee80211_channel *chan, int type)
{
    memset(def, 0, sizeof(*def));
    def->chan = chan;
    def->width = NL80211_CHAN_WIDTH_20_NOHT;
    def->center_freq1 = chan->center_freq;
}
void sent(uint16_t id, uint16_t confirm, const void *payload, size_t length);
static struct { u16 id; size_t length; u32 payload[256]; } request;
static void *rwnx_msg_zalloc(u16 id, u16 destination, u16 source, u16 length)
{
    if (length > sizeof(request.payload))
        abort();
    memset(&request, 0, sizeof(request));
    request.id = id;
    request.length = length;
    return request.payload;
}
static int rwnx_send_msg(struct rwnx_hw *hw, const void *payload, int wait,
                         u16 confirm, void *answer)
{
    if (payload != request.payload || !wait)
        abort();
    sent(request.id, confirm, payload, request.length);
    return 0;
}
EOF
        sed -n '/^const int bw2chnl/,/^};/p' "$dir/rwnx_msg_tx.c"
        for name in get_chan_flags chan_to_fw_pwr cfg80211_to_rwnx_chan \
            rwnx_send_roc rwnx_send_cancel_roc rwnx_send_p2p_noa_req \
            rwnx_send_p2p_oppps_req; do
            cut_function "$name" "$dir/rwnx_msg_tx.c"
        done
        cat <<'EOF'
int vendor_remain(uint8_t vif, int band, uint16_t frequency, int power,
                  unsigned duration)
{
    struct ieee80211_channel channel = { band, frequency, power, 0 };
    struct rwnx_vif v = { vif };
    struct rwnx_hw hw = { 0 };
    return rwnx_send_roc(&hw, &v, &channel, duration, NULL);
}
int vendor_cancel(void)
{
    struct rwnx_hw hw = { 0 };
    return rwnx_send_cancel_roc(&hw);
}
int vendor_noa(uint8_t vif, int count, int interval, int duration, int dynamic)
{
    struct rwnx_vif v = { vif };
    struct rwnx_hw hw = { 0 };
    return rwnx_send_p2p_noa_req(&hw, &v, count, interval, duration, dynamic,
                                 NULL);
}
int vendor_oppps(uint8_t vif, uint8_t window)
{
    struct rwnx_vif v = { vif };
    struct rwnx_hw hw = { 0 };
    return rwnx_send_p2p_oppps_req(&hw, &v, window, NULL);
}
int vendor_feature_bits(void) { return MM_FEAT_P2P_BIT | MM_FEAT_P2P_GO_BIT << 8; }
size_t vendor_expired_size(void)
{ return sizeof(struct mm_remain_on_channel_exp_ind); }
size_t vendor_remain_confirm_size(void)
{ return sizeof(struct mm_remain_on_channel_cfm); }
size_t vendor_noa_update(uint8_t *out)
{
    struct mm_p2p_noa_upd_ind ind;
    memset(&ind, 0, sizeof(ind));
    ind.vif_index = 1; ind.noa_inst_nb = 2; ind.noa_type = 3; ind.count = 4;
    ind.duration_us = 0x11223344; ind.interval_us = 0x55667788;
    ind.start_time = 0x99aabbcc;
    memcpy(out, &ind, sizeof(ind));
    return sizeof(ind);
}
const int vendor_ids[] = { MM_REMAIN_ON_CHANNEL_EXP_IND, MM_P2P_NOA_UPD_IND,
                           MM_CHANNEL_SWITCH_IND };
EOF
    } > "$tmp/vendor.c"
    "${CC:-cc}" -std=gnu11 -w -O1 -g -DCONFIG_RWNX_FULLMAC \
        -DNX_VIRT_DEV_MAX=4 -DNX_REMOTE_STA_MAX=32 -DNX_CHAN_CTXT_CNT=3 \
        -include "$tmp/stub/linux/types.h" -I"$tmp/stub" -I"$dir" \
        -c -o "$tmp/vendor.o" "$tmp/vendor.c"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
        -DAIC_VENDOR_ABI="$1" -o "$tmp/vendor" "$root/tests/test_p2p.c" \
        "${objects[@]}" "$tmp/vendor.o"
    "$tmp/vendor"
}
compare AIC_ABI_USB USB/driver_fw/drivers/aic8800
compare AIC_ABI_SDIO SDIO/driver_fw/driver/aic8800
compare AIC_ABI_PCIE PCIE/driver_fw/driver/aic8800
compare AIC_ABI_PCIE_X2 PCIE/driver_fw/driver/aic8800d80x2
