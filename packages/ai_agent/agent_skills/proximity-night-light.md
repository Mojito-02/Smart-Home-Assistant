# Proximity Night Light

Gemini-S1 接近感应夜灯：根据 LTR553 的接近与光照读数，自动决定是否点亮 RGB 灯，
适合夜间起身、桌面感应照明等场景。

## When to use
When user says 开夜灯, 感应灯, 有人靠近就亮灯, night light, motion light,
or asks the device to light up when someone approaches in the dark.

## How to use
This skill chains a sensor-read tool and an actuator tool, with a decision step
in between — a minimal multi-step reasoning loop.

1. read_ltr553 → get proximity (near/far) and ambient light (lux)
2. Decide:
   - proximity = near  AND  light < 50 lux  → 有人靠近且环境暗 → turn light ON (warm white)
   - proximity = near  AND  light >= 50 lux  → 有人但已够亮 → keep OFF, 说明无需开灯
   - proximity = far                          → 无人 → turn light OFF to save power
3. Act:
   - turn ON  → set_rgb_led {"color":"white"}
   - turn OFF → set_rgb_led {"color":"off"}
4. Report the decision and the reason (读数 + 动作 + 原因)

## Example
User: "开一下感应夜灯"
→ read_ltr553 → {"light":12,"prox":"near"}
→ reasoning: 接近=near 且 光照 12 lux < 50 → 暗处有人靠近，应点亮
→ set_rgb_led {"color":"white"}
→ "检测到有人靠近且环境较暗（12 lux），已点亮夜灯。离开后会自动熄灭以省电。"
