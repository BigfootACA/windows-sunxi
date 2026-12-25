#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the portable message code with the address and undefined
# behaviour sanitizers. When the vendor's Linux driver is available, the
# message layouts are also compared with each of its four trees:
#   AIC_VENDOR_SOURCE=<radxa-pkg/aic8800>/src tests/test_msg.sh
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
vendor=${AIC_VENDOR_SOURCE:-$root/../../out/ref/radxa-aic8800/src}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-fsanitize=address,undefined -fno-sanitize-recover=all)
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Wconversion -Werror \
    "${sanitize[@]}" -c -o "$tmp/msg.o" "$root/core/aic_msg.c"
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror \
    "${sanitize[@]}" -o "$tmp/test" "$root/tests/test_msg.c" "$tmp/msg.o"
"$tmp/test"

if [[ ! -d $vendor ]]; then
    echo "AIC8800 vendor layouts: skipped, no vendor source"
    exit 0
fi

# The few kernel definitions that the vendor's message headers need.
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

# check <ABI> <tree> [definitions]
check() {
    local abi=$1 tree=$2
    shift 2
    "${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror "${sanitize[@]}" \
        -DAIC_VENDOR_HEADERS -DAIC_VENDOR_ABI="$abi" "$@" \
        -DCONFIG_RWNX_FULLMAC -DNX_VIRT_DEV_MAX=4 -DNX_REMOTE_STA_MAX=32 \
        -DNX_CHAN_CTXT_CNT=3 -include "$tmp/stub/linux/types.h" \
        -isystem "$tmp/stub" -isystem "$vendor/$tree/aic8800_fdrv" \
        -o "$tmp/vendor" "$root/tests/test_msg.c" "$tmp/msg.o"
    "$tmp/vendor" > /dev/null
    echo "AIC8800 vendor layouts, $abi: passed"
}
check AIC_ABI_USB USB/driver_fw/drivers/aic8800 \
    -DAIC_VENDOR_COMPAT_INFO -DAIC_VENDOR_PANIC -DAIC_VENDOR_WAKE \
    -DAICWF_ARP_OFFLOAD
check AIC_ABI_SDIO SDIO/driver_fw/driver/aic8800 \
    -DAIC_VENDOR_COMPAT_INFO -DAIC_VENDOR_PANIC -DAIC_VENDOR_WAKE \
    -DAICWF_ARP_OFFLOAD
check AIC_ABI_PCIE PCIE/driver_fw/driver/aic8800
check AIC_ABI_PCIE_X2 PCIE/driver_fw/driver/aic8800d80x2 -DAIC_VENDOR_PANIC
