#!/usr/bin/env python3
"""Guard the Gemini-S1 2.8-inch SPI resistive-touch configuration."""

from pathlib import Path


REPO = Path(__file__).resolve().parents[5]
DEFCONFIG = (
    REPO
    / "vendor/allwinnertech/boards/r528/r528s3-gemini-s1/configs"
    / "nsh_minidisplay/defconfig"
)
LUNCHER = REPO / "vendor/allwinnertech/apps/luncher_mini/luncher_mini.c"
LVGLDEMO_KCONFIG = REPO / "apps/examples/lvgldemo/Kconfig"


def main() -> int:
    config = DEFCONFIG.read_text(encoding="utf-8")
    luncher = LUNCHER.read_text(encoding="utf-8")
    lvgldemo_kconfig = LVGLDEMO_KCONFIG.read_text(encoding="utf-8")

    required_config = (
        "CONFIG_DRIVERS_TPADC=y",
        "CONFIG_LCD_ILI9341=y",
        "CONFIG_LCD_ILI9341_IFACE0=y",
        "CONFIG_LV_USE_NUTTX_TOUCHSCREEN=y",
    )
    missing = [token for token in required_config if token not in config]
    if missing:
        print("resistive touch config regression: missing " + ", ".join(missing))
        return 1

    if "CONFIG_GT911_IIC_TOUCH=y" in config:
        print(
            "resistive touch config regression: GT911 and TPADC both claim "
            "/dev/input0; the 2.8-inch resistive panel must use TPADC only"
        )
        return 1

    if (
        "#define TOUCH_DEVICE_PATH CONFIG_EXAMPLES_LVGLDEMO_INPUT_DEVPATH"
        not in luncher
        or 'default "/dev/input0"' not in lvgldemo_kconfig
    ):
        print("resistive touch config regression: LVGL is not bound to /dev/input0")
        return 1

    required_ui = ("#define SCREEN_WIDTH   320", "#define SCREEN_HEIGHT  240")
    missing = [token for token in required_ui if token not in luncher]
    if missing:
        print("resistive touch config regression: UI is not 320x240: "
              + ", ".join(missing))
        return 1

    print("resistive touch config regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
