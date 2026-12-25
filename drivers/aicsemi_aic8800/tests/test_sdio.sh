#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the firmware loading for SDIO devices, with the address and
# undefined behaviour sanitizers. With AIC_VENDOR (the unpacked repository of
# the vendor's Linux driver) set, it also runs with the real firmware files,
# and compares every write with what the vendor's own loader does.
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
    -o "$tmp/test" "$root/tests/test_sdio.c" "${objects[@]}"
"$tmp/test"
"$tmp/test" -l | LC_ALL=C sort > "$tmp/table"
sed 1d "$root/sdio-firmware.csv" | LC_ALL=C sort | diff - "$tmp/table"
echo "sdio-firmware.csv: $(wc -l < "$tmp/table") files, as in the driver"

[ -n "${AIC_VENDOR:-}" ] || exit 0
source=$AIC_VENDOR/src/SDIO/driver_fw
bsp=$source/driver/aic8800/aic8800_bsp
grep -oE '"[^"]+\.bin"' "$root/sdio_firmware_hashes.inc" | tr -d '"' |
    while read -r name; do
        sha256sum "$source"/fw/*/"$name"
    done > "$tmp/files"

no_include() { grep -hv '^#include' "$@"; }
{
    echo '#define AIC_VENDOR_SHIM'
    echo '#include "test_sdio.h"'
    sed -n -e '/^typedef struct {/,/^} rf_misc_ram_lite_t;/p' \
        -e '/^#define MEMBER_SIZE/p' "$bsp/aic_bsp_export.h"
    # Constants, types and file names, up to the guard at the end.
    echo 'enum {'
    sed -n '/^	HOST_START_APP_/p' "$bsp/aic_bsp_driver.h"
    echo '};'
    sed -n '/^#define RAM_FMAC_FW_ADDR /,$p' "$bsp/aic_bsp_driver.h" |
        sed -e '$d' -e '/^extern struct mutex/d'
    sed -n '/^enum AICWF_IC/,/^};/p' "$bsp/aicsdio.h"
    for name in dc d80 d80n d80x2; do
        no_include "$bsp/aic8800${name}_compat.h"
    done
    echo 'int testmode, adap_test;'
    echo 'struct aicbsp_info_t aicbsp_info = { AICBSP_HWINFO_DEFAULT, 0, AICBSP_CPMODE_DEFAULT };'
    echo 'const struct aicbsp_firmware *aicbsp_firmware_list;'
    sed -n '/^const struct aicbsp_firmware fw_.*\[\]/,/^};/p' \
        "$bsp/aic_bsp_main.c"
    for name in dc d80 d80n d80x2; do
        # Several files have a type and macros of the same names.
        no_include "$bsp/aic8800${name}_compat.c" |
            sed "s/aic_patch_t/aic_patch_${name}_t/g"
        grep -oE '^#define (AIC_PATCH_|USER_|CFG_)[A-Z0-9_]+' \
            "$bsp/aic8800${name}_compat.c" | sed 's/define/undef/' || true
    done
    grep -E '^#define SDIO_(VENDOR|DEVICE)_ID' "$bsp/aicsdio.c"
    echo 'static bool fdrv_no_reg_sdio;'
    sed -n '/^static int aicwf_sdio_chipmatch(/,/^}/p' "$bsp/aicsdio.c"
    # Load the files, up to the end of the choice of the sequence.
    sed -n '/^int aicwf_patch_table_load(/,/^static int aicbsp_system_config(/p' \
        "$bsp/aic_bsp_driver.c" | sed '$d'
    sed -n -e '/^static int aicbsp_system_config(/,/^}/p' \
        -e '/^int aicbsp_driver_fw_init(/,/^}/p' "$bsp/aic_bsp_driver.c"
    cat <<'EOC'
int vendor_load(uint16_t vendor, uint16_t product)
{
    static struct aic_sdio_dev dev;
    chip_id = chip_sub_id = chip_mcu_id = 0;
    aicbsp_firmware_list = fw_u02;
    if (aicwf_sdio_chipmatch(&dev, vendor, product))
        abort();
    return aicbsp_driver_fw_init(&dev);
}
EOC
} > "$tmp/vendor.c"
# The options of the vendor's makefile that matter here.
"${CC:-cc}" -std=gnu11 -w -O1 -g -I"$root/tests" -I"$bsp" \
    -DCONFIG_LINK_DET_5G -DCONFIG_VRF_DCDC_MODE -DCONFIG_DPD \
    -DCONFIG_FORCE_DPD_CALIB -DCONFIG_AMSDU_RX -DAICWF_SDIO_SUPPORT \
    -DCONFIG_PLATFORM_UBUNTU -fpermissive \
    -Wno-implicit-function-declaration -c -o "$tmp/vendor.o" "$tmp/vendor.c"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${sanitize[@]}" \
    -DAIC_VENDOR_SOURCE -o "$tmp/vendor" "$root/tests/test_sdio.c" \
    "${objects[@]}" "$tmp/vendor.o"
# The vendor's loader does not free everything.
ASAN_OPTIONS=detect_leaks=0 "$tmp/vendor" "$tmp/files"
