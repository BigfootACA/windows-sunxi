#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run portable driver tests. Audio, camera and Cedar have their own suites."""
from pathlib import Path
import subprocess
import tempfile

from driver_host import DRIVERS, build


def iso_source(controller: str) -> tuple[str, ...]:
    # Older EHCI/OHCI source trees have only the base hardware tests.
    source = f"{controller}_iso.c"
    return (source,) if (DRIVERS / f"sunxi_{controller}" / source).is_file() else ()


SUITES = {
    "sunxi_axp_battery": [
        ("test_telemetry.c", "telemetry.c"),
    ],
    "sunxi_axp_pmic": [
        ("tests/test_pek_v2_fifo.c", "pek_v2_fifo.c"),
    ],
    "sunxi_crypto": [
        ("test_ce_core.c", "ce_core.c"),
        ("test_ce_hw.c", "ce_hw.c"),
    ],
    "sunxi_deinterlacer": [
        ("test_deinterlacer_hw.c", "deinterlacer_hw.c", "deinterlacer_validate.c"),
        ("test_deinterlacer_validate.c", "deinterlacer_hw.c", "deinterlacer_validate.c"),
    ],
    "sunxi_dw_pcie": [
        ("test_pcie_hw.c", "pcie_hw.c"),
        ("test_pcie_mapping.c",),
    ],
    "sunxi_ehci": [
        ("test_ehci_hw.c", "ehci_hw.c", *iso_source("ehci")),
    ],
    "sunxi_g2d": [
        ("test_blit_validate.c", "blit_validate.c"),
        ("test_g2d_hw.c", "g2d_hw.c", "blit_validate.c", "-lm"),
    ],
    "sunxi_gmac": [
        ("test_gmac_core.c", "gmac_core.c"),
    ],
    "sunxi_gpadc": [
        ("test_gpadc.c",),
    ],
    "sunxi_gpu/dod": [
        ("hotplug/test_hotplug.c", "hotplug/sunxi_hotplug.c", "mode_lab/sink.c"),
        ("mode_lab/test_plan.c", "mode_lab/plan.c"),
        ("mode_lab/test_sink.c", "mode_lab/sink.c"),
        ("modeset/test_transaction.c", "modeset/transaction.c", "mode_lab/plan.c"),
        ("modeset/test_witness.c", "modeset/witness.c", "mode_lab/plan.c"),
        ("tests/test_de352_planes.c", "de352_planes.c"),
        ("tests/test_dp_dsi.c", "dp_calc.c", "dsi_calc.c"),
        ("tests/test_edid_hw.c", "edid.c", "sun60i_hw_calc.c"),
    ],
    "sunxi_gpu/gpu": [
        (
            "tests/test_pvr_gpu.c", "pvr_bvnc.c", "pvr_mmu.c", "pvr_fw.c",
            "pvr_fw_mips.c", "pvr_fwif_submit.c", "pvr_ccb.c",
        ),
    ],
    "sunxi_infrared_remote": [
        ("test_ir_decode.c", "ir_decode.c"),
        ("test_ir_request.c", "ir_request.c"),
        ("test_ir_rx.c", "ir_rx.c", "ir_decode.c"),
        ("test_ir_tx.c", "ir_tx.c", "ir_decode.c", "ir_request.c"),
    ],
    "sunxi_msgbox": [
        ("test_msgbox_hw.c", "msgbox_hw.c"),
    ],
    "sunxi_musb": [
        ("test_musb_hw.c", "musb_hw.c"),
    ],
    "sunxi_ohci": [
        ("test_handoff.c", "handoff.c"),
        ("test_ohci_hw.c", "ohci_hw.c", *iso_source("ohci")),
    ],
    "sunxi_pep": [
        ("test_clock_gate.c", "clock_gate.c"),
        ("test_dmc_bandwidth.c",),
        ("test_ve_clock.c",),
    ],
    "sunxi_pwm": [
        ("test_power_lifecycle.c",),
    ],
    "sunxi_rgb_led": [
        ("test_ledc_core.c", "ledc_core.c"),
    ],
    "sunxi_usb_role_switch": [
        ("test_role_model.c", "role_model.c"),
    ],
    "sunxi_vivante_npu": [
        ("test_npu_core.c", "npu_core.c"),
        ("test_npu_hw.c", "npu_hw.c"),
        ("test_vip_v83.c", "npu_hw.c", "vip_v83.c"),
        ("tests/test_coefficients.c", "npu_hw.c", "vip_v83.c"),
        # These two translation units use bool in the shared UAPI before stdbool.h.
        ("tests/test_compact.c", "-include", "stdbool.h"),
        ("tests/test_gpuva_layout.c", "-include", "stdbool.h"),
        ("tests/test_nbg_output.c", "npu_hw.c", "vip_v83.c", "vip_nbg.c"),
        ("tests/test_power.c", "npu_hw.c", "vip_v83.c"),
        ("tests/test_tile_batch.c", "npu_hw.c", "vip_v83.c"),
        ("winml_ep/test_npu_ep_core.c", "winml_ep/npu_ep_core.c", "-DSUNXI_NPU_EP_STATIC", "-lm"),
    ],
    "sunxi_wireless_power": [
        ("test_policy.c",),
        ("tests/test_power.c", "bt_power.c", "-Itests"),
    ],
}


def test_nbg(tmp: Path) -> None:
    # Use the driver's synthetic fixture, never a device model or external file.
    driver = "sunxi_vivante_npu"
    src = tmp / "make_nbg.c"
    src.write_text("""#include "tests/nbg_fixture.h"
#include <stdio.h>

int main(void)
{
    uint8_t bytes[TEST_NBG_BYTES];
    const uint32_t len = MakeFixture(bytes, 0x10020, 2, 3);
    return fwrite(bytes, 1, len, stdout) == len ? 0 : 1;
}
""", encoding="ascii")
    generator = build(tmp, driver, str(src), "vip_nbg.c")
    model = tmp / "fixture.nbg"
    with model.open("wb") as stream:
        subprocess.run([generator], cwd=tmp, stdout=stream, check=True)
    test = build(tmp, driver, "test_nbg.c", "vip_nbg.c")
    subprocess.run([test, model], cwd=tmp, check=True)


def main() -> None:
    count = 0
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        for driver, cases in SUITES.items():
            for case in cases:
                test = build(tmp, driver, *case)
                subprocess.run([test], cwd=tmp, check=True)
                count += 1
        test_nbg(tmp)
        count += 1
    print(f"PASS: {count} portable driver C tests.")


if __name__ == "__main__":
    main()
