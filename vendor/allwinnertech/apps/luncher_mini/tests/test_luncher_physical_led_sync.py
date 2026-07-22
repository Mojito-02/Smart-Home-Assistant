#!/usr/bin/env python3
#
# Regression guard for automatic dashboard/proximity LED control.
#
# Updating the LVGL status label is not enough. Automatic white brightness and
# red proximity priority must initialize the LED adapter and write /dev/leds0.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "luncher_mini.c"


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")

    required = [
        "sync_led_state_from_env(uint32_t color, int led_ret)",
        "ensure_led_adapter_initialized()",
        "led_adapter_set_brightness(color_to_brightness(color))",
        "led_set_color(base_color)",
        "ENV_HOUSEKEEPER_COLOR_WHITE",
        "ENV_HOUSEKEEPER_COLOR_RED",
    ]
    missing = [token for token in required if token not in source]
    if missing:
        print("luncher physical LED sync regression: missing " +
              ", ".join(missing))
        return 1

    sync_start = source.index(
        "static void sync_led_state_from_env(uint32_t color, int led_ret)\n{"
    )
    sync_body = source[sync_start:source.index("static void update_comfort_status",
                                               sync_start)]
    if "if (!light_initialized) {\n        update_led_status_label();\n        return;\n    }" in sync_body:
        print("luncher physical LED sync regression: sync still exits before "
              "hardware initialization")
        return 1

    init_pos = sync_body.index("ensure_led_adapter_initialized()")
    color_pos = sync_body.index("led_set_color(base_color)")
    on_pos = sync_body.index("led_on()")
    if not (init_pos < color_pos < on_pos):
        print("luncher physical LED sync regression: hardware write order is "
              "not init -> color -> on")
        return 1

    print("luncher physical LED sync regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
