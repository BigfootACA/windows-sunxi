#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Compares the capabilities that the firmware is given with those of the
# vendor's Linux driver, for every USB chip:
#   AIC_VENDOR_SOURCE=<radxa-pkg/aic8800>/src tests/test_capabilities.sh
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
vendor=${AIC_VENDOR_SOURCE:-$root/../../out/ref/radxa-aic8800/src}
tree=$vendor/USB/driver_fw/drivers/aic8800/aic8800_fdrv
if [[ ! -d $tree ]]; then
    echo "AIC8800 capabilities: skipped, no vendor source"
    exit 0
fi
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/stub/linux"
cat > "$tmp/stub/linux/types.h" <<'END'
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
END
for name in bitops bits version ieee80211; do
    echo '#include <linux/types.h>' > "$tmp/stub/linux/$name.h"
done

# part <file> <first line> <last line>: the first such part of a file
part() {
    awk -v from="$2" -v to="$3" '
        !on && $0 ~ from { on = 1 }
        on { print }
        on && $0 ~ to { exit }' "$tree/$1"
}
{
    echo 'enum {'
    grep -E '^[[:space:]]+PRODUCT_ID_AIC' "$tree/aicwf_usb.h"
    echo '};'
    part rwnx_mod_params.h '^struct rwnx_mod_params [{]' '^};'
    part rwnx_mod_params.c '^struct rwnx_mod_params rwnx_mod_params' '^};'
    part rwnx_mod_params.c '^static const int mcs_map_to_rate' '^};'
    part rwnx_mod_params.c '^#define MAX_VHT_RATE' MAX_VHT_RATE
    part rwnx_main.c '^#define RWNX_HT_CAPABILITIES' '^}'
    part rwnx_main.c '^#define RWNX_VHT_CAPABILITIES' '^}'
    part rwnx_main.c '^#define RWNX_HE_CAPABILITIES' '^}'
    part rwnx_mod_params.c '^static void rwnx_set_vht_capa' '^}'
    part rwnx_mod_params.c '^static void rwnx_set_ht_capa' '^}'
    part rwnx_mod_params.c '^static void rwnx_set_he_capa' '^}'
    # What the chips cannot do, from the middle of a longer function.
    echo 'static void vendor_limits(struct rwnx_hw *rwnx_hw) {'
    part rwnx_mod_params.c 'check he_mcs max' 'Set wiphy parameters'
    echo '}'
    part rwnx_msg_tx.c '^int rwnx_send_me_config_req' '^}'
} > "$tmp/vendor.inc"
"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-sign-compare \
    -Wno-misleading-indentation -Wno-unused-variable \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DCONFIG_RWNX_FULLMAC -DNX_VIRT_DEV_MAX=4 -DNX_REMOTE_STA_MAX=32 \
    -DNX_CHAN_CTXT_CNT=3 -include "$tmp/stub/linux/types.h" \
    -isystem "$tmp/stub" -isystem "$tree" -I "$tmp" \
    -o "$tmp/test" "$root/tests/test_capabilities.c" \
    "$root"/core/aic_{msg,sta}.c "$root"/chip/aic_{chip,dcdw,start}.c
"$tmp/test"
