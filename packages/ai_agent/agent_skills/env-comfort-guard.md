# Environment Comfort Guard

Gemini-S1 环境舒适守护：综合温湿度与光照，给出舒适度评估并用 RGB 灯做可视化反馈。

## When to use
When user asks about room comfort, environment status, 现在环境怎么样, 房间舒不舒服,
温湿度, 光线如何, or requests a full environment check on the Gemini-S1 board.

## How to use
This skill MUST chain multiple hardware tools to reason about the environment.
Do not call diagnose_environment as a shortcut — call the individual sensor tools
so the reasoning is explicit and auditable.

1. read_shtc3 → get temperature (°C) and humidity (%RH)
2. read_ltr553 → get ambient light (lux) and proximity
3. Reason about comfort:
   - Temperature: <18 偏冷, 18-26 舒适, >26 偏热
   - Humidity: <30 偏干, 30-60 舒适, >60 偏潮
   - Light: <50 lux 偏暗, 50-500 适中, >500 明亮
4. Pick an RGB color that summarizes overall comfort:
   - green  = 整体舒适
   - yellow = single dimension borderline (轻微不适)
   - red    = any dimension out of range (明显不适)
   - blue   = 偏冷 / 偏暗 为主
5. set_rgb_led with the chosen color to give physical feedback
6. Report a one-line summary: 温度/湿度/光照三项读数 + 综合结论 + 灯色含义

## Example
User: "现在房间环境怎么样？"
→ read_shtc3 → {"temp":29.4,"humi":34}
→ read_ltr553 → {"light":120,"prox":"far"}
→ reasoning: 温度 29.4 偏热，湿度 34 舒适，光照 120 适中 → 综合：偏热
→ set_rgb_led {"color":"red"}
→ "当前温度 29.4°C 偏热，湿度 34% 舒适，光照 120 lux 适中。整体偏热，已把 RGB 灯设为红色提示注意降温。"
