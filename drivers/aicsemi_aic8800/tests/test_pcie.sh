#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the PCIe protocol and the firmware loading for PCIe devices,
# with the address and undefined behaviour sanitizers. With AIC_VENDOR (the
# unpacked repository of the vendor's Linux drivers) set, it also compares the
# shared memory with the vendor's headers, runs with the real firmware files,
# and compares every word with what the vendor's own loaders write.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for name in chip/aic_chip chip/aic_dcdw chip/aic_load core/aic_data \
    core/aic_rx bus/aic_pcie; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror \
        "${sanitize[@]}" -c -o "$tmp/${name#*/}.o" "$root/$name.c"
    objects+=("$tmp/${name#*/}.o")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_pcie.c" "${objects[@]}"
"$tmp/test"
"$tmp/test" -l | LC_ALL=C sort > "$tmp/table"
sed 1d "$root/pcie-firmware.csv" | LC_ALL=C sort | diff - "$tmp/table"
echo "pcie-firmware.csv: $(wc -l < "$tmp/table") files, as in the driver"

[ -n "${AIC_VENDOR:-}" ] || exit 0
source=$AIC_VENDOR/src/PCIE/driver_fw
old=$source/driver/aic8800/aic8800_fdrv
new=$source/driver/aic8800d80x2/aic8800_fdrv
no_include() { grep -hv '^#include' "$@"; }

# The options of the vendor's makefiles that change the layout.
for tree in "$old" "$new"; do
    x2=
    [ "$tree" = "$old" ] || x2=1
    {
        cat <<'EOC'
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define BIT(n) (1u << (n))
#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
#define __ALIGN4 __aligned(4)
#define ETH_ALEN 6
#define KERNEL_VERSION(a, b, c) ((a) * 65536 + (b) * 256 + (c))
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 6, 0)
#define NX_REMOTE_STA_MAX_FOR_OLD_IC 32
typedef uint8_t u8, u8_l; typedef uint16_t u16, u16_l;
typedef uint32_t u32, u32_l; typedef uint64_t u64, u64_l;
typedef int8_t s8, s8_l; typedef int16_t s16, s16_l;
typedef int32_t s32, s32_l; typedef bool bool_l;
EOC
        no_include "$tree/lmac_mac.h"
        no_include "$tree/ipc_shared.h"
        cat <<'EOC'
#define S(m) offsetof(struct ipc_shared_env_tag, m)
#define T(m) offsetof(struct txdesc_host, m)
int main(void)
{
    printf("%#zx %#zx %#zx %#zx %#zx %#zx %#zx %#zx %#zx %zu %d %zu %zu %zu"
           " %#zx %#zx", S(msg_a2e_buf), S(msg_e2a_hostbuf_addr),
           S(dbg_hostbuf_addr), S(pattern_addr), S(radarbuf_hostbuf),
           S(unsuprxvecbuf_hostbuf), S(host_rxdesc), S(host_rxbuf), S(txdesc),
           sizeof(struct txdesc_host), IPC_TXDMA_DESC_CNT,
           T(api.host.packet_len),
#ifdef X2
           T(api.host.packet_addr),
#else
           T(packet_dma_addr),
#endif
           T(ready), S(fw_init_done), sizeof(struct ipc_shared_env_tag));
#ifdef X2
    printf(" %#zx %#zx %#zx", S(txdesc_addr), S(txc_cnt), S(rxc_cnt));
#endif
    puts("");
}
EOC
    } > "$tmp/layout.c"
    "${CC:-cc}" -std=gnu11 -w -DCONFIG_RWNX_FULLMAC -DCONFIG_USER_MAX=1 \
        -DNX_TXQ_CNT=5 ${x2:+-DX2 -DCONFIG_RWNX_SPLIT_TX_BUF} \
        -o "$tmp/layout" "$tmp/layout.c"
    "$tmp/layout"
done > "$tmp/layouts"
"$tmp/test" -s | diff - "$tmp/layouts"
echo "shared memory: both layouts as in the vendor's headers"

grep -oE '"[^"]+\.bin"' "$root/pcie_firmware_hashes.inc" | tr -d '"' |
    while read -r name; do
        sha256sum "$source"/fw/*/"$name"
    done > "$tmp/files"

# cut_function NAME FILE
cut_function() { sed -n "/^[a-z].*[ *]$1(/,/^}/p" "$2"; }
cut_common() {
    echo '#define AIC_VENDOR_SHIM'
    echo '#include "test_pcie.h"'
    echo 'static int testmode, adap_test;'
    sed -n '/^enum AICWF_IC/,/^};/p' "$1/aicwf_pcie.h"
    grep '^#define AIC_DMA_MPS' "$1/aicwf_pcie_api.h"
    sed -n '/^#define RAM_FMAC_FW_ADDR /,/^#define POWER_LEVEL_INVALID/p' \
        "$1/rwnx_platform.h"
    # The settings, up to the first function.
    sed -n '/^#define AIC_PATCH_MAGIG_NUM /,/^#ifdef CONFIG_RWNX_TL4/p' \
        "$1/rwnx_platform.c" | sed '$d'
}
{
    cut_common "$old"
    echo '#define NEW_PATCH_BUFFER_MAP 1'
    for name in rwnx_plat_bin_fw_upload_2 patch_config rwnx_plat_fmac_halt \
        rwnx_plat_fmac_clear pcie_reset_firmware; do
        cut_function "$name" "$old/rwnx_platform.c"
    done
    cat <<'EOC'
/* rwnx_platform_on() without Bluetooth. */
int vendor_load_d80(uint16_t subsystem_vendor)
{
    struct pci_dev pci = { subsystem_vendor };
    struct aic_pci_dev dev = { &pci, PRODUCT_ID_AIC8800D80, 1,
                               (u8 *)0x40500000, (u8 *)0x40035000 };
    struct rwnx_hw hw = { &dev };

    rwnx_plat_fmac_halt(&hw);
    rwnx_plat_fmac_clear(&hw);
    if (rwnx_plat_bin_fw_upload_2(&hw, RAM_FMAC_FW_ADDR, RWNX_PCIE_FW_NAME) ||
        patch_config(&hw))
        return -1;
    return pcie_reset_firmware(&hw, RAM_FMAC_FW_ADDR);
}
/* The other driver writes the same registers; it only waits differently. */
int vendor_start_d80x2(uint32_t address)
{
    struct aic_pci_dev dev = { NULL, PRODUCT_ID_AIC8800D80X2, 1,
                               (u8 *)0x40500000, (u8 *)0x40035000 };
    struct rwnx_hw hw = { &dev };

    return pcie_reset_firmware(&hw, address);
}
EOC
} > "$tmp/vendor_old.c"
{
    cut_common "$new"
    cat <<'EOC'
#define CONFIG_USE_BT
#define aic_load_firmware(buffer, path, name, dev) \
    rwnx_request_firmware_common(rwnx_hw, buffer, name)
EOC
    sed -n '/^struct aicbt_patch_table {/,/^#define AICBT_TXPWR_LVL_DEFAULT/p' \
        "$new/rwnx_platform.h"
    sed -n '/^struct bt_patch_file_name *{/,/^}/p' "$new/rwnx_platform.h"
    sed -n '/^struct aicbsp_info_t aicbsp_info/,/^#ifdef CONFIG_LOAD/p' \
        "$new/rwnx_platform.c" | sed '$d'
    for name in rwnx_plat_bin_fw_upload_2 patch_config_d80x2 \
        aicbt_patch_table_free aicbt_patch_table_alloc aicbt_patch_table_load \
        aicbt_patch_info_unpack; do
        cut_function "$name" "$new/rwnx_platform.c"
    done
    no_include "$new/aicwf_bt_init.c" | grep -v '^extern int testmode'
    cat <<'EOC'
/* rwnx_platform_on() without the update of a flash. */
int vendor_start_d80x2(uint32_t address);
int vendor_load_d80x2(void)
{
    struct aic_pci_dev dev = { NULL, PRODUCT_ID_AIC8800D80X2, 1 };
    struct rwnx_hw hw = { &dev };

    if (aicwf_bt_init(&hw) ||
        rwnx_plat_bin_fw_upload_2(&hw, RAM_FMAC_FW_ADDR_D80X2,
                                  RWNX_8800D80X2_PCIE_FW_NAME) ||
        patch_config_d80x2(&hw))
        return -1;
    return vendor_start_d80x2(RAM_FMAC_FW_ADDR_D80X2);
}
EOC
} > "$tmp/vendor_new.c"
for name in vendor_old vendor_new; do
    # Both have functions and tables of the same names.
    "${CC:-cc}" -std=gnu11 -w -O1 -g -I"$root/tests" -DCONFIG_USE_FW_REQUEST \
        -DCONFIG_AP_LOWPOWER -fvisibility=hidden -c -o "$tmp/$name.o" \
        "$tmp/$name.c"
    objcopy -G vendor_load_d80 -G vendor_load_d80x2 -G vendor_start_d80x2 \
        "$tmp/$name.o"
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -DAIC_VENDOR_SOURCE -o "$tmp/vendor" "$root/tests/test_pcie.c" \
    "${objects[@]}" "$tmp/vendor_old.o" "$tmp/vendor_new.o"
# The vendor's loaders do not free everything.
ASAN_OPTIONS=detect_leaks=0 "$tmp/vendor" "$tmp/files"
