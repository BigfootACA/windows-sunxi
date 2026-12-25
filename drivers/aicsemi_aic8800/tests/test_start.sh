#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the start messages of every USB chip, with the address and
# undefined behaviour sanitizers, and of the INF part that names the chips.
# With AIC_VENDOR (the unpacked repository of the vendor's Linux driver) set,
# it also compares every byte with what the vendor's own code sends after it
# has read the settings files of its firmware package.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for name in chip/aic_chip chip/aic_dcdw chip/aic_start core/aic_msg; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror \
        "${sanitize[@]}" -c -o "$tmp/${name#*/}.o" "$root/$name.c"
    objects+=("$tmp/${name#*/}.o")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_start.c" "${objects[@]}"
"$tmp/test"

# The INF part names every device that runs or loads its firmware under its own
# number, except the one that the INF of the Wi-Fi driver has, and the files of
# those that load it here.
inx=$root/aic8800_usb_wifi.inx
"${CC:-cc}" -std=c11 -o "$tmp/devices" -x c - "$root/chip/aic_chip.c" \
    "$root/chip/aic_dcdw.c" "$root/core/aic_msg.c" -I"$root/chip" <<'EOC'
#include "aic_chip.h"
#include <stdio.h>
int main(void)
{
    const aic_device_id *id;

    for (size_t i = 0; (id = aic_device_get(i)) != NULL; i++)
        if (id->stage != AIC_STAGE_BOOT)
            printf("USB\\VID_%04X&PID_%04X\n", id->vendor, id->product);
    return 0;
}
EOC
ids() { grep -v '^;' "$1" | grep -oE 'USB.VID_[0-9A-F]{4}&PID_[0-9A-F]{4}' || :; }
if [ -n "$(ids "$inx")" ]; then
    echo "$inx enables a chip" >&2
    exit 1
fi
sed 's/^;U //' "$inx" > "$tmp/on.inx"
{ ids "$tmp/on.inx"; ids "$root/wifi/aic8800_wifi.inf"; } | LC_ALL=C sort |
    diff - <("$tmp/devices" | LC_ALL=C sort)
for section in UsbDcdwFirmware:DCDW UsbDlnFirmware:DLN UsbD80nFirmware:D80N; do
    sed -n "/^\[${section%:*}\]/,/^\$/p" "$tmp/on.inx" | sed -e 1d -e '/^$/d' |
        LC_ALL=C sort |
        diff - <(grep ",${section#*:},USB\$" "$root/usb-firmware.csv" |
            cut -d, -f1 | LC_ALL=C sort)
done
sed -n 's/\.bin=1$/.bin/p' "$tmp/on.inx" | LC_ALL=C sort |
    diff - <(grep -E ',(DCDW|DLN|D80N),USB$' "$root/usb-firmware.csv" |
        cut -d, -f1 | LC_ALL=C sort)
echo "aic8800_usb_wifi.inx: $(ids "$tmp/on.inx" | wc -l) devices, all off, as in the driver"

[ -n "${AIC_VENDOR:-}" ] || exit 0
drivers=$AIC_VENDOR/src/USB/driver_fw/drivers/aic8800
dir=$drivers/aic8800_fdrv
# cut_function NAME FILE
cut_function() { sed -n "/^[a-z].*[ *\t]$1(.*[^;]\$/,/^}/p" "$2"; }
# The settings for the AIC8800 are read by the other of the two modules.
{
    echo '#define AIC_VENDOR_SHIM'
    echo '#include "test_start.h"'
    echo 'struct aic_usb_dev { struct device *dev; };'
    echo '#define aic_load_firmware(b, n, d) load_package_file(b, n)'
    loader=$drivers/aic_load_fw
    sed -n '/^typedef struct/,/^} xtal_cap_conf_t;/p' "$loader/aicbluetooth.h"
    sed -n '/^txpwr_idx_conf_t userconfig_txpwr_idx/,/^};/p' "$loader/aicbluetooth.c"
    sed -n '/^txpwr_ofst_conf_t userconfig_txpwr_ofst/,/^};/p' "$loader/aicbluetooth.c"
    sed -n '/^xtal_cap_conf_t userconfig_xtal_cap/,/^};/p' "$loader/aicbluetooth.c"
    echo 'enum { INIT, CMD, PRINT, GET_VALUE };'
    for name in rwnx_atoi get_userconfig_txpwr_idx get_userconfig_txpwr_ofst \
        rwnx_plat_userconfig_set_value rwnx_plat_userconfig_parsing \
        rwnx_plat_userconfig_upload_android; do
        cut_function "$name" "$loader/aicbluetooth.c"
    done
    grep '^#define FW_USERCONFIG_NAME ' "$loader/aicwf_usb.h"
    echo 'void vendor_settings_8800(void)'
    echo '{ struct aic_usb_dev dev = { 0 };'
    echo '  rwnx_plat_userconfig_upload_android(&dev, FW_USERCONFIG_NAME); }'
} > "$tmp/vendor_load.c"
{
    echo '#define AIC_VENDOR_SHIM'
    echo '#include "test_start.h"'
    grep -hv '^#include' "$dir/lmac_types.h" "$dir/lmac_mac.h" "$dir/lmac_msg.h"
    grep -hE '^#define (CHIP_ID_H_MASK|IS_CHIP_ID_H)' "$dir/rwnx_main.h"
    sed -n '/^enum AICWF_IC/,/^};/p' "$dir/aicwf_usb.h"
    sed -n '/^enum {/,/^};/p' "$dir/rwnx_platform.h"
    cat <<'EOC'
struct aic_usb_dev { int chipid; };
struct rwnx_hw { struct aic_usb_dev *usbdev; bool fwlog_en; };
int testmode;
static char aic_fw_path[200];
#undef sprintf /* the directory: the test looks into all of them */
#define sprintf(...) ((void)0)
u8 chip_id, chip_sub_id;
#define CO_BIT(n) (1u << (n))
#define rwnx_request_firmware_common(h, b, n) load_package_file(b, n)
#define rwnx_release_firmware_common(b) free(*(b))
struct request { u16 id, destination; size_t length; u32 payload[256]; };
static struct request request;
static void *rwnx_msg_zalloc(u16 id, u16 destination, u16 source, u16 length)
{
    if (length > sizeof(request.payload))
        abort();
    memset(&request, 0, sizeof(request));
    request.id = id;
    request.destination = destination;
    request.length = length;
    return request.payload;
}
static void rwnx_msg_free(struct rwnx_hw *hw, const void *payload) { }
/* Only in the test modes. */
static struct { u32 bit_mask[2]; } dpd_res;
static int aicwf_dpd_result_apply_8800dc(struct rwnx_hw *hw, void *result)
{ abort(); }
static int rwnx_send_msg(struct rwnx_hw *hw, const void *payload, int wait,
                         u16 confirm, void *answer)
{
    if (payload != request.payload || !wait)
        abort();
    sent(request.id, request.destination, confirm, payload, request.length);
    return 0;
}
EOC
    sed -n '/^typedef struct/,/^} userconfig_info_t;/p' "$dir/rwnx_platform.h"
    sed -n '/^userconfig_info_t userconfig_info/,/^};/p' "$dir/rwnx_platform.c"
    echo 'enum { INIT, CMD, PRINT, GET_VALUE };'
    echo 'static' # rwnx_atoi() is in both modules
    for name in rwnx_atoi get_userconfig_txpwr_lvl_v2_in_fdrv \
        get_userconfig_txpwr_lvl_v3_in_fdrv \
        get_userconfig_txpwr_lvl_v4_in_fdrv \
        get_userconfig_txpwr_lvl_adj_in_fdrv \
        get_userconfig_txpwr_lvl_adj_v2_in_fdrv \
        get_userconfig_txpwr_ofst_in_fdrv \
        get_userconfig_txpwr_ofst2x_in_fdrv \
        get_userconfig_txpwr_ofst2x_v2_in_fdrv \
        get_userconfig_txpwr_ofst2x_v3_in_fdrv get_userconfig_txpwr_loss \
        get_userconfig_xtal_cap rwnx_plat_nvram_set_value \
        rwnx_plat_nvram_set_value_8800d80x2 \
        rwnx_plat_userconfig_parsing_8800d80x2 rwnx_plat_userconfig_parsing; do
        cut_function "$name" "$dir/rwnx_platform.c"
    done
    echo 'void get_userconfig_txpwr_idx(txpwr_idx_conf_t *);'
    echo 'void get_userconfig_txpwr_ofst(txpwr_ofst_conf_t *);'
    for name in rwnx_send_rf_config_req rwnx_send_rf_config_v2_req \
        rwnx_send_rf_calib_req rwnx_send_set_stack_start_req \
        rwnx_send_txpwr_idx_req rwnx_send_txpwr_lvl_req \
        rwnx_send_txpwr_lvl_v3_req rwnx_send_txpwr_lvl_v4_req \
        rwnx_send_txpwr_lvl_adj_req rwnx_send_txpwr_lvl_adj_v2_req \
        rwnx_send_txpwr_ofst_req rwnx_send_txpwr_ofst2x_req \
        rwnx_send_txpwr_ofst2x_v2_req rwnx_send_txpwr_ofst2x_v3_req \
        rwnx_send_dbg_mem_mask_write_req; do
        cut_function "$name" "$dir/rwnx_msg_tx.c"
    done
    sed -n '/^u\(int32_t\|32\) wifi_[rt]xgain_table.*\[/,/^};/p' "$dir/aicwf_compat_8800dc.c"
    grep -hE '^#define (FW_USERCONFIG|WF_[RT]XGAIN|RWNX_MAC_FW_GAINTBL)' \
        "$dir"/aicwf_compat_8800{dc,dln,d80,d80n,d80x2}.c | sort -u
    cut_function aicwf_plat_gain_table_load_8800dln "$dir/aicwf_compat_8800dln.c"
    cut_function rwnx_plat_userconfig_load_8800dw "$dir/aicwf_compat_8800dc.c"
    for chip in dc dln d80 d80n d80x2; do
        cut_function "rwnx_plat_userconfig_load_8800$chip" \
            "$dir/aicwf_compat_8800$chip.c"
        cut_function "aicwf_set_rf_config_8800$chip" \
            "$dir/aicwf_compat_8800$chip.c"
    done
    cut_function rwnx_plat_userconfig_load "$dir/rwnx_platform.c"
    sed -n '/^int rwnx_ic_rf_init(/,/^}/p' "$dir/rwnx_main.c"
    # The branch of rwnx_cfg80211_init() for USE_5G, and that of rwnx_open().
    echo 'static int stack_start(struct rwnx_hw *rwnx_hw) {'
    echo 'struct mm_set_stack_start_cfm set_start_cfm; int ret;'
    sed -n '/^\tif(rwnx_hw->usbdev->chipid == PRODUCT_ID_AIC8800DC ||$/,/^#else/p' "$dir/rwnx_main.c" |
        sed '/^#else/,$d'
    echo 'return ret; }'
    echo 'static int running(struct rwnx_hw *rwnx_hw) { int error;'
    sed -n '/^static int rwnx_open(/,/^}/p' "$dir/rwnx_main.c" |
        grep -E '^ *u8 rwnx_rx_gain'
    sed -n '/^static int rwnx_open(/,/^}/p' "$dir/rwnx_main.c" |
        sed -n '/^ *if (rwnx_hw->usbdev->chipid == PRODUCT_ID_AIC8800DC || rwnx_hw->usbdev->chipid == PRODUCT_ID_AIC8800DW) {/,/^#ifdef/p' |
        sed '/^#ifdef/,$d'
    echo 'return 0; }'
    cat <<'EOC'
void vendor_settings_8800(void);
static const int ics[IC_COUNT] = {
    [IC_8801] = PRODUCT_ID_AIC8801, [IC_DC] = PRODUCT_ID_AIC8800DC,
    [IC_DW] = PRODUCT_ID_AIC8800DW, [IC_DLN] = PRODUCT_ID_AIC8800DLN,
    [IC_D80] = PRODUCT_ID_AIC8800D81, [IC_D80N] = PRODUCT_ID_AIC8800D80N,
    [IC_D80X2] = PRODUCT_ID_AIC8800D81X2, [IC_D89X2] = PRODUCT_ID_AIC8800D89X2
};
int vendor_stack_start(vendor_ic ic)
{
    struct aic_usb_dev dev = { ics[ic] };
    struct rwnx_hw hw = { &dev };

    return stack_start(&hw);
}
int vendor_radio(vendor_ic ic, uint8_t id, uint8_t sub_id)
{
    static userconfig_info_t built_in;
    static bool saved;
    struct aic_usb_dev dev = { ics[ic] };
    struct rwnx_hw hw = { &dev };

    if (!saved)
        built_in = userconfig_info;
    saved = true;
    userconfig_info = built_in;
    chip_id = id;
    chip_sub_id = sub_id;
    if (ic == IC_8801)
        vendor_settings_8800();
    rwnx_plat_userconfig_load(&hw);
    return rwnx_ic_rf_init(&hw);
}
int vendor_running(vendor_ic ic)
{
    struct aic_usb_dev dev = { ics[ic] };
    struct rwnx_hw hw = { &dev };

    return running(&hw);
}
EOC
} > "$tmp/vendor_wifi.c"
# The options of the vendor's makefiles that matter here.
vendor=(-std=gnu11 -w -O1 -g -I"$root/tests" -DAICWF_USB_SUPPORT
    -DCONFIG_USB_BT -DUSE_5G -DCONFIG_RWNX_FULLMAC -DCONFIG_DPD
    -DCONFIG_FORCE_DPD_CALIB -DCONFIG_COEX -DNX_TXQ_CNT=5
    -DNX_REMOTE_STA_MAX=32 -DNX_VIRT_DEV_MAX=4)
"${CC:-cc}" "${vendor[@]}" -c -o "$tmp/vendor_load.o" "$tmp/vendor_load.c"
"${CC:-cc}" "${vendor[@]}" -Drwnx_plat_userconfig_parsing=wifi_parsing \
    -c -o "$tmp/vendor_wifi.o" "$tmp/vendor_wifi.c"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -DAIC_VENDOR_SOURCE -o "$tmp/vendor" "$root/tests/test_start.c" \
    "${objects[@]}" "$tmp/vendor_load.o" "$tmp/vendor_wifi.o"
"$tmp/vendor" "$AIC_VENDOR/src/USB/driver_fw/fw"
