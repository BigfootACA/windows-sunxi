#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of chip/ against a simulated chip, with the address and undefined
# behaviour sanitizers. With AIC_VENDOR (the unpacked repository of the
# vendor's Linux driver) set, it also runs with the real firmware files, and
# compares every write with what the vendor's own loader does.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sanitize=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for name in aic_chip aic_dcdw aic_load; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror \
        "${sanitize[@]}" -c -o "$tmp/$name.o" "$root/chip/$name.c"
    objects+=("$tmp/$name.o")
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -o "$tmp/test" "$root/tests/test_chip.c" "${objects[@]}"
"$tmp/test"

# usb-firmware.csv lists the same files as firmware_hashes.inc. Rows without
# an ABI are files that the driver does not load.
"$tmp/test" -l | LC_ALL=C sort > "$tmp/table"
sed -e 1d -e '/,$/d' "$root/usb-firmware.csv" | LC_ALL=C sort |
    diff - "$tmp/table"
echo "usb-firmware.csv: $(wc -l < "$tmp/table") files, as in the driver"

# The boot INF names every device whose boot ROM we load, and their files. The
# lines of the chips that no one has tried begin with ";U ".
inf=$tmp/all.inf
sed 's/^;U //' "$root/aic8800_usb_boot.inf" | grep -v '^;' > "$inf"
grep -o 'USB.VID_[^,]*' "$inf" | LC_ALL=C sort > "$tmp/models"
"$tmp/test" -i | LC_ALL=C sort | diff "$tmp/models" -
# Only the chip that was tried on a board is not such a line.
sed '/^;/d' "$root/aic8800_usb_boot.inf" | grep -o 'USB.VID_[^,]*' |
    diff - <(echo 'USB\VID_A69C&PID_8D80')
for chip in 8800 D80 D80X2; do
    section=${chip}Firmware
    [ $chip != 8800 ] || section=U8800Firmware
    sed -n "/^\[$section\]/,/^\(\[.*Install.*\)\{0,1\}\$/p" "$inf" |
        grep '\.bin$' | LC_ALL=C sort > "$tmp/section"
    LC_ALL=C sort "$tmp/section" |
        diff - <(grep ",$chip,USB\$" "$tmp/table" | cut -d, -f1)
done
sed -n '/^\[SourceDisksFiles\]/,/^$/s/\.bin=1$/.bin/p' "$inf" | LC_ALL=C sort |
    diff - <(grep -E ',(8800|D80|D80X2),USB$' "$tmp/table" | cut -d, -f1)
echo "aic8800_usb_boot.inf: $(wc -l < "$tmp/models") devices, as in the driver"

[ -n "${AIC_VENDOR:-}" ] || exit 0
source=$AIC_VENDOR/src/USB/driver_fw
grep -oE '"[^"]+\.bin"' "$root/firmware_hashes.inc" | tr -d '"' |
    while read -r name; do
        sha256sum "$source"/fw/*/"$name"
    done > "$tmp/files"

# Cut the loading code out of the vendor's drivers; body and table
# print one definition of a file.
body() { sed -n "/^[a-z].*[ *]$2(struct [^;]*\$/,/^}/p" "$1"; }
table() { sed -n "/^\(static \)\{0,1\}\(struct\|u32\) .*$2\[/,/^};/p" "$1"; }
no_include() { grep -hv '^#include' "$@"; }
# Drop the branches of the test modes, up to the end of the function.
normal_mode() {
    sed '/^    }else if(testmode == FW_TEST_MODE){/,/^}/c\    }\n    return 0;\n}'
}
# With two fixes of the distribution: the MCU variant of the AIC8800DC and
# missing device ids. Our driver contains both.
ids=$tmp/src/USB/driver_fw/drivers/aic8800
mkdir -p "$ids/aic8800_fdrv" "$ids/aic_load_fw"
for name in aic8800_fdrv/{aicwf_compat_8800dc.c,aicwf_usb.c,aicwf_usb.h} \
    aic_load_fw/aicwf_usb.c; do
    cat "$source/drivers/aic8800/$name" > "$ids/$name"
done
for name in fix-usb-aic8800dc-mcu-variant fix-usb-add-missing-device-ids; do
    patch -s -d "$tmp" -p1 < "$AIC_VENDOR/debian/patches/$name.patch"
done
{
    echo '#define AIC_VENDOR_SHIM'
    echo '#include "test_chip.h"'
    dir=$source/drivers/aic8800/aic_load_fw
    echo 'struct aic_usb_dev { int chipid; u32 fw_version_uint; struct device *dev; };'
    sed -n '/^#define CHIP_REV_U01/,/^#if 0/p' "$dir/aicwf_usb.h" | sed '$d'
    no_include "$dir/aic_compat_8800d80.h" "$dir/aic_compat_8800d80x2.h"
    sed -n -e '/^struct aicbt_patch_table {/,/^};/p' "$dir/aicbluetooth.h"
    sed -n -e '/^struct aicbt_patch_info_t {/,/^};/p' \
        -e '/^#define AICBT_PT/p' "$dir/aicbluetooth_cmds.h"
    echo '#define aic_load_firmware(b, n, d) load_file(b, n)'
    echo '#define rwnx_plat_userconfig_upload_android(d, n) 0'
    echo 'enum { HOST_START_APP_AUTO = 1 };'
    echo 'static int testmode, adap_test; static u8 chip_id, chip_sub_id, chip_mcu_id;'
    sed -n -e '/^struct aicbt_info_t {/,/^#define FW_PATH_MAX/p' \
        "$dir/aicbluetooth.c" | sed '$d'
    echo 'static struct aicbsp_info_t aicbsp_info = { AICBSP_HWINFO_DEFAULT, AICBSP_CPMODE_DEFAULT };'
    table "$dir/aicbluetooth.c" aicbt_info
    for name in rwnx_plat_bin_fw_upload_android aicbt_patch_table_free \
        aicbt_patch_table_alloc aicbt_patch_table_load \
        aicbt_patch_info_unpack rwnx_plat_bin_fw_patch_table_upload_android
    do
        case $name in
        aicbt_patch_table_free)
            sed -n "/^int $name(/,/^}/p" "$dir/aicbluetooth.c" ;;
        *) sed -n "/^[a-z].*$name(struct .*[^;]\$/,/^}/p" "$dir/aicbluetooth.c" ;;
        esac
    done
    for name in syscfg_tbl_pmic_u02 syscfg_tbl_u04 syscfg_tbl rf_tbl_masked \
        adaptivity_patch_tbl; do
        table "$dir/aicwf_usb.c" "$name"
    done
    sed -n '/^u32 patch_tbl\[\]\[2\] ={/,/^};/p' "$dir/aicwf_usb.c"
    body "$dir/aicwf_usb.c" system_config_8800
    body "$dir/aicwf_usb.c" rf_config
    body "$dir/aicwf_usb.c" patch_config
    # Only the normal mode of this function.
    echo 'static int aicfw_download_fw_8800(struct aic_usb_dev *usb_dev)'
    echo '{ const u32 fw_addr = RAM_FW_ADDR; if (0) {'
    sed -n '/^int aicfw_download_fw_8800(/,/^}/p' "$dir/aicwf_usb.c" |
        sed -n '/^        }else {/,$p'
    no_include "$dir/aic_compat_8800d80.c" | normal_mode
    # Both files define the same helpers.
    echo '#undef USER_CHAN_MAX_TXPWR_EN_FLAG'
    no_include "$dir/aic_compat_8800d80x2.c" |
        normal_mode | sed -e '/^typedef struct {/,/^} aic_patch_t;/d' \
            -e 's/aicbt_ext_patch_data_load/ext_patch_data_load_x2/'
    grep '^#define USB_' "$dir/aicwf_usb.h"
    table "$ids/aic_load_fw/aicwf_usb.c" aicwf_usb_id_table
    body "$ids/aic_load_fw/aicwf_usb.c" aicloadfw_chipmatch
    cat <<'EOC'
int vendor_boot_id(int index, uint16_t *vendor, uint16_t *product, int *boot)
{
    struct aic_usb_dev dev;
    *vendor = aicwf_usb_id_table[index].idVendor;
    *product = aicwf_usb_id_table[index].idProduct;
    if (!*vendor)
        return 0;
    if (aicloadfw_chipmatch(&dev, *vendor, *product))
        abort();
    /* As in aicfw_download_fw(). */
    *boot = dev.chipid == PRODUCT_ID_AIC8800 ||
            dev.chipid == PRODUCT_ID_AIC8800D80 ||
            dev.chipid == PRODUCT_ID_AIC8800D80X2;
    return 1;
}
EOC
    cat <<'EOC'
int vendor_boot(uint8_t chip)
{
    static struct aic_usb_dev dev;
    chip_id = chip_sub_id = chip_mcu_id = 0;
    if (chip == 0) {
        dev.chipid = PRODUCT_ID_AIC8800;
        return system_config_8800(&dev) || aicfw_download_fw_8800(&dev);
    }
    if (chip == 3) {
        dev.chipid = PRODUCT_ID_AIC8800D80;
        return system_config_8800d80(&dev) || aicfw_download_fw_8800d80(&dev);
    }
    dev.chipid = PRODUCT_ID_AIC8800D80X2;
    return system_config_8800d80x2(&dev) || aicfw_download_fw_8800d80x2(&dev);
}
EOC
} > "$tmp/vendor_boot.c"
{
    echo '#define AIC_VENDOR_SHIM'
    echo '#include "test_chip.h"'
    dir=$source/drivers/aic8800/aic8800_fdrv
    grep -hE '^#define (RAM|ROM)_' "$dir/reg_access.h"
    grep -hE '^#define (CHIP_ID_H_MASK|IS_CHIP_ID_H)' "$dir/rwnx_main.h"
    sed -n '/^enum AICWF_IC/,/^};/p' "$dir/aicwf_usb.h"
    sed -n -e '/^enum {/,/^};/p' "$dir/rwnx_platform.h"
    echo 'struct aic_usb_dev { int chipid; struct usb_device *udev; };'
    echo 'struct rwnx_plat { bool enabled; };'
    echo 'struct rwnx_hw { struct aic_usb_dev *usbdev; struct rwnx_plat *plat; };'
    echo 'enum { HOST_START_APP_AUTO = 1, HOST_START_APP_FNCALL = 4, HOST_START_APP_DUMMY };'
    echo 'int testmode; extern u8 chip_id, chip_sub_id, chip_mcu_id; char aic_fw_path[200];'
    echo '#define rwnx_request_firmware_common(h, b, n) ((void)(h), load_file(b, n))'
    echo '#define rwnx_release_firmware_common(b) free(*(b))'
    # Messages that follow after the firmware has started.
    for name in txpwr_lvl txpwr_lvl_v3 txpwr_lvl_adj txpwr_lvl_adj_v2 \
        txpwr_ofst txpwr_ofst2x txpwr_ofst2x_v3; do
        echo "#define rwnx_send_${name}_req(h) 0"
    done
    echo '#define rwnx_send_rf_config_req(h, o, s, t, n) (sim_rf_table(o, s, t, n), 0)'
    echo '#define rwnx_send_rf_config_v2_req(...) 0'
    echo '#define rwnx_send_rf_calib_req(h, c) 0'
    echo '#define rwnx_plat_userconfig_load(h) ((void)0)'
    echo '#define rwnx_plat_userconfig_parsing(b, n) ((void)0)'
    echo '#define rwnx_plat_userconfig_load_8800d80(h) ((void)0)'
    echo '#define rwnx_plat_userconfig_load_8800d80x2(h) ((void)0)'
    echo '#define system_config_8800d80(h) 0'
    echo 'int get_adap_test(void) { return 0; }'
    for name in dc d80n dln; do
        no_include "$dir/aicwf_compat_8800$name.h"
    done
    no_prototype='/^int rwnx_\(plat_bin_fw_upload_2\(_with_version\)\{0,1\}\|request_firmware_common\)(/{:n;/;/d;N;bn};/^void rwnx_\(release_firmware_common\|plat_userconfig_parsing\)(/d'
    echo 'int rwnx_plat_bin_fw_upload_2(struct rwnx_hw *, u32, char *);'
    echo 'int rwnx_plat_bin_fw_upload_2_with_version(struct rwnx_hw *, u32, char *, char *, int);'
    for file in "$ids/aic8800_fdrv/aicwf_compat_8800dc.c" "$dir/aicwf_compat_8800d80n.c" \
        "$dir/aicwf_compat_8800dln.c"; do
        no_include "$file" | sed -e "$no_prototype"
    done
    for name in rwnx_plat_bin_fw_upload_2 \
        rwnx_plat_bin_fw_upload_2_with_version; do
        sed -n "/^int $name(/,/^}/p" "$dir/rwnx_platform.c"
    done
    sed -n '/^static int rwnx_plat_patch_load(/,/^}/p' "$dir/rwnx_platform.c"
    sed -n '/^int rwnx_platform_on(/,/^}/p' "$dir/rwnx_platform.c"
    sed -n '/^#define CHIP_REV_U02/,/^int rwnx_ic_rf_init/p' "$dir/rwnx_main.c" |
        sed '$d'
    grep '^#define USB_' "$ids/aic8800_fdrv/aicwf_usb.h"
    echo 'static bool aicwf_usb_rx_aggr; static int aicwf_usb_max_pkt_size;'
    echo 'enum { AICWF_USB_MAX_AMSDU_PKT_SIZE };'
    table "$ids/aic8800_fdrv/aicwf_usb.c" aicwf_usb_id_table
    body "$ids/aic8800_fdrv/aicwf_usb.c" aicwf_usb_chipmatch
    cat <<'EOC'
int vendor_wifi_id(int index, uint16_t *vendor, uint16_t *product,
                   int single[2])
{
    *vendor = aicwf_usb_id_table[index].idVendor;
    *product = aicwf_usb_id_table[index].idProduct;
    for (int i = 0; *vendor && i < 2; i++) {
        struct usb_device usb = { i ? USB_SPEED_SUPER : USB_SPEED_HIGH };
        struct aic_usb_dev dev = { .udev = &usb };
        aicwf_usb_rx_aggr = false; /* CONFIG_USB_RX_AGGR is off */
        if (aicwf_usb_chipmatch(&dev, *vendor, *product))
            abort();
        single[i] = !aicwf_usb_rx_aggr;
    }
    return *vendor != 0;
}
EOC
    cat <<'EOC'
int vendor_rom(uint16_t product)
{
    static struct aic_usb_dev dev;
    static struct rwnx_plat plat;
    static struct rwnx_hw hw = { &dev, &plat };
    chip_id = chip_sub_id = chip_mcu_id = 0;
    dev.chipid = product == 0x8801 ? PRODUCT_ID_AIC8801
        : product == 0x88dc || product == 0x88de ? PRODUCT_ID_AIC8800DC
        : product == 0x88dd ? PRODUCT_ID_AIC8800DW
        : product == 0x8870 || product == 0x8871 ? PRODUCT_ID_AIC8800DLN
        : product == 0x8d81 ? PRODUCT_ID_AIC8800D81
        : PRODUCT_ID_AIC8800D80N;
    return rwnx_ic_system_init(&hw);
}
int vendor_rf(int h_variant)
{
    chip_id = h_variant ? 0xc3 : 3;
    return aicwf_set_rf_config_8800dc(NULL, NULL);
}
EOC
} > "$tmp/vendor_rom.c"
# The options of the vendor's makefiles that matter here.
vendor=(-std=gnu11 -w -O1 -g -I"$root/tests" -DAICWF_USB_SUPPORT -DCONFIG_USB_BT)
# Two modules, with some names in common.
rename=()
for name in syscfg_tbl syscfg_tbl_u04 rf_tbl_masked adaptivity_patch_tbl; do
    rename+=("-D$name=boot_$name")
done
for wake in '' -DCONFIG_WOWLAN; do
    "${CC:-cc}" "${vendor[@]}" -DCONFIG_RFTEST \
        -DCONFIG_USB_MSG_EP -DCONFIG_LINK_DET_5G -DCONFIG_PLATFORM_UBUNTU \
        "${rename[@]}" $wake \
        -c -o "$tmp/vendor_boot$wake.o" "$tmp/vendor_boot.c"
done
"${CC:-cc}" "${vendor[@]}" -DCONFIG_START_FROM_BOOTROM \
    -DCONFIG_VRF_DCDC_MODE -DCONFIG_ROM_PATCH_EN -DCONFIG_DPD \
    -DCONFIG_FORCE_DPD_CALIB -DUSE_5G -DANDROID_PLATFORM \
    -c -o "$tmp/vendor_rom.o" "$tmp/vendor_rom.c"
for wake in '' -DCONFIG_WOWLAN; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
        -DAIC_VENDOR_SOURCE -o "$tmp/vendor$wake" "$root/tests/test_chip.c" \
        "${objects[@]}" "$tmp/vendor_boot$wake.o" "$tmp/vendor_rom.o"
done
# The vendor's loader does not free everything.
ASAN_OPTIONS=detect_leaks=0 "$tmp/vendor" "$tmp/files"
ASAN_OPTIONS=detect_leaks=0 "$tmp/vendor-DCONFIG_WOWLAN" -w "$tmp/files"
