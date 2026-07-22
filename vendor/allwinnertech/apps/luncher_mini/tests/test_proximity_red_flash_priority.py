#!/usr/bin/env python3
#
# Regression guard for proximity red priority and white brightness fallback.
#
# Red has the highest priority and is level-triggered: while proximity is near,
# the LED must stay red and white brightness control must not run. When
# proximity is far, red turns off and lux-based white brightness resumes.
# Detection sensitivity is governed by CONFIG_ENV_HOUSEKEEPER_NEAR_PROX_CM and
# must stay at <=10 cm.
# The dashboard refresh interval must stay short enough to catch a far->near
# movement promptly.

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LUNCHER = ROOT / "luncher_mini.c"
ENV = ROOT.parent / "env_housekeeper"
ENV_CORE = ENV / "env_housekeeper_core.c"
ENV_KCONFIG = ENV / "Kconfig"
SKILLS = ENV / "skills"
AI_AGENT_MAIN = ROOT.parents[3] / "packages" / "ai_agent" / "src" / "agent_main.c"


def main() -> int:
    luncher = LUNCHER.read_text(encoding="utf-8")
    core = ENV_CORE.read_text(encoding="utf-8")
    kconfig = ENV_KCONFIG.read_text(encoding="utf-8")

    # (1) Sensitivity: threshold is <=10 cm in both Kconfig and #define.
    after = kconfig.split("config ENV_HOUSEKEEPER_NEAR_PROX_CM", 1)[1][:120]
    if "default 10" not in after:
        print("red priority regression: Kconfig NEAR_PROX_CM default is not 10")
        return 1
    if "#  define CONFIG_ENV_HOUSEKEEPER_NEAR_PROX_CM 10" not in core:
        print("red priority regression: core.c NEAR_PROX_CM fallback is not 10")
        return 1

    # (1b) Responsiveness: main dashboard/proximity loop is 200 ms.
    if "#define DASHBOARD_UPDATE_MS 200" not in luncher:
        print("red priority regression: dashboard update interval is not 200 ms")
        return 1

    # (1c) The shared diagnosis/tool rule must match the dashboard rule.
    for tok in ("uint32_t env_housekeeper_lux_to_white(float lux)",
                "return ENV_HOUSEKEEPER_COLOR_RED",
                "return env_housekeeper_scale_white",
                "ENV_HOUSEKEEPER_COLOR_WHITE_DIM",
                "ENV_HOUSEKEEPER_COLOR_WHITE_MEDIUM",
                "return \"white_dim\"",
                "return \"white_medium\""):
        if tok not in core:
            print("red priority regression: env core missing %s" % tok)
            return 1
    if "if (dark && near)" in core:
        print("red priority regression: old dark+near white rule remains")
        return 1
    for tok in ("lux > 200.0f", "lux > 80.0f", "lux > 30.0f"):
        if tok not in core:
            print("red priority regression: lux mapping missing %s" % tok)
            return 1

    # (2) Priority: color_to_brightness(RED) is non-zero (RED lights the LED).
    #     Formula takes the max RGB channel -> (max*100+127)/255; for RED
    #     (0xff0000) max=255 -> 100 (full brightness).
    if "uint8_t max = r" not in luncher or "(max * 100 + 127) / 255" not in luncher:
        print("red priority regression: color_to_brightness formula changed")
        return 1

    # (3) Dashboard delegates the complete priority decision to the shared
    #     policy, so UI, Agent diagnostics and direct controls cannot diverge.
    dash_start = luncher.index("Shared policy: master off -> off")
    dash_block = luncher[dash_start:luncher.index("update_comfort_status()",
                                                  dash_start)]
    if "env_housekeeper_recommended_color(sample)" not in dash_block:
        print("red priority regression: dashboard bypasses shared LED policy")
        return 1

    # (4) Each manual control updates only its own shared permission/scale,
    #     then immediately reapplies the same cached policy.
    switch_start = luncher.index("static void light_switch_event_cb(lv_event_t *e)\n{")
    red_switch_start = luncher.index("static void red_alert_switch_event_cb", switch_start)
    slider_start = luncher.index("static void brightness_slider_event_cb(lv_event_t *e)\n{")
    close_start = luncher.index("static void close_light_window_cb", slider_start)
    switch_body = luncher[switch_start:red_switch_start]
    red_switch_body = luncher[red_switch_start:slider_start]
    slider_body = luncher[slider_start:close_start]
    controls = (
        ("power", switch_body, "env_housekeeper_set_led_master_enabled(state)"),
        ("red alert", red_switch_body,
         "env_housekeeper_set_red_alert_enabled(state)"),
        ("slider", slider_body,
         "env_housekeeper_set_white_brightness_scale((uint8_t)value)"),
    )
    for name, body, setter in controls:
        if setter not in body or "apply_cached_led_policy()" not in body:
            print("red priority regression: %s does not reapply shared policy" % name)
            return 1

    # (5) Docs/skills match the 10 cm proximity threshold.
    for name in ("environment_monitor.md", "smart_home_control.md"):
        text = (SKILLS / name).read_text(encoding="utf-8")
        if "proximity_cm <= 10" not in text and "proximity_cm<=10" not in text:
            print("red priority regression: %s does not document 10 cm threshold" % name)
            return 1

    # (6) The direct ask_llm/smart-env prompt must not describe the old rule.
    agent_main = AI_AGENT_MAIN.read_text(encoding="utf-8")
    if "只有有人靠近且环境暗时开白灯" in agent_main:
        print("red priority regression: ai_agent smart-env prompt uses old dark+near white rule")
        return 1
    for tok in ("红灯最高优先级", "白灯熄灭", "light_lux 调节白灯亮度"):
        if tok not in agent_main:
            print("red priority regression: ai_agent smart-env prompt missing %s" % tok)
            return 1

    print("proximity red priority regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
