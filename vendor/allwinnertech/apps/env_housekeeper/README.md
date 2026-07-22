# Gemini-S1 AI Environment Housekeeper

This app provides the hardware tool layer for the competition scenario
"Gemini-S1 smart environment housekeeper".

## What It Covers

- SHTC3 temperature/humidity readout through uORB.
- LTR553 light/proximity readout through uORB.
- SGP30 equivalent CO2/TVOC air-quality readout through uORB.
- RGB LED control through `/dev/leds0`, backed by the board LEDC/WS2812
  support.
- JSON command output that can be parsed by an AI Agent Tool wrapper.
- Two Markdown Skills for Agent reasoning:
  - `skills/environment_monitor.md`
  - `skills/smart_home_control.md`

## Build Targets

The app is enabled in both Gemini-S1 display configs:

```sh
./build.sh vendor/allwinnertech/boards/r528/r528s3-gemini-s1/configs/nsh/ -j8
./build.sh vendor/allwinnertech/boards/r528/r528s3-gemini-s1/configs/nsh_minidisplay/ -j8
```

## NSH Commands

Read SHTC3:

```sh
env_housekeeper read_shtc3
```

Read LTR553:

```sh
env_housekeeper read_ltr553
```

Read SGP30:

```sh
env_housekeeper read_sgp30
```

Set RGB LED:

```sh
env_housekeeper set_rgb_led blue
env_housekeeper set_rgb_led white
env_housekeeper set_rgb_led 0xff0000
env_housekeeper set_rgb_led off
```

Run full diagnosis and update LED automatically:

```sh
env_housekeeper diagnose --auto-led
```

Keep watching light/proximity and update the LED automatically:

```sh
env_housekeeper watch start
env_housekeeper watch status
env_housekeeper watch stop
```

The watch loop reads temperature, humidity, light, and proximity every 1000
ms. Proximity has LED priority: when `proximity_cm <= 10`, red stays on and
white stays off. When nothing is near, ambient light controls white brightness:
weaker light means brighter white, and bright ambient turns white off.
SGP30 readings are included in `diagnose` output when the air-quality sensor is
available; SGP30 failures do not change the automatic LED rule.

## Example End-to-End Demo

User:

```text
帮我看看当前环境，如果有人靠近且环境太暗就开灯。
```

Agent steps:

1. Call `env_housekeeper read_shtc3`.
2. Call `env_housekeeper read_ltr553`.
3. Call `env_housekeeper read_sgp30` if air quality is part of the request.
4. Apply `environment_monitor.md` rules.
5. Apply `smart_home_control.md` rules.
5. Apply red priority first: if `proximity_cm <= 10`, call
   `env_housekeeper set_rgb_led red` and keep white off. Otherwise map
   `light_lux` to white brightness or off; `env_housekeeper diagnose --auto-led`
   applies this rule directly.
6. Return a short explanation to the user.

Shortcut for live demo:

```sh
env_housekeeper diagnose --auto-led
```

## AI Agent Demo on Gemini-S1

After flashing the image, first verify the AI Agent command does not disturb
ADB shell input:

```sh
ai_agent
echo ok
```

The no-argument command only prints help. Use one-shot Agent commands for
ADB testing:

On ADB shell, do not start the Agent as a background daemon. Use the foreground
one-shot command so the process exits after one reply and the `nsh>` prompt
remains usable.

Without network, verify the local hardware loop first:

```sh
ai_agent env --auto-led
```

Full background services are available only for debugging with
`ai_agent start_full`. The foreground `vela>` console is also available for
debugging with `ai_agent console`, but it occupies the current shell session.

Configure DeepSeek at runtime. Do not hard-code the key into the image:

```sh
ai_agent set_llm deepseek <your_api_key>
ai_agent config_show
```

Run the smart furniture / smart home closed-loop demo:

```sh
ai_agent ask 帮我看看当前环境并自动处理，说明你读取了哪些传感器以及执行了什么动作
```

Expected Agent flow:

1. Use the built-in `smart-furniture-cn` or `smart-home-control` Skill.
2. For an explicit automatic-handling request, call `diagnose_environment`
   with `auto_led=true`; this enables both Power and Red Alert. Ordinary
   environment questions use `auto_led=false`. Alternatively, call
   `read_shtc3`, `read_ltr553`, then `set_rgb_led`.
3. Return a Chinese summary with humidity/temperature/light/proximity data and
   LED action.

`ai_agent ask ...` waits for a CLI reply and prints it back to the current NSH
session. If it times out, check WiFi/TLS and LLM configuration.

## Competition Positioning

Use this as the second-stage AI Agent hardware closed loop on top of the
Gemini-S1 openvela platform adaptation:

- Custom Skill 1: `environment_monitor.md`.
- Custom Skill 2: `smart_home_control.md`.
- Custom C Tool entry point: `env_housekeeper`.
- Multi-tool reasoning: SHTC3 read + LTR553 read + RGB LED action.

If `packages/ai_agent` is available in the manifest, copy the Markdown files
under `skills/` into the AI Agent Skills directory and wrap these NSH commands
as Agent Tools. In the current `trunk-5.4` checkout, `packages/ai_agent` is not
mounted in the worktree, so this directory keeps the competition assets near
the Gemini-S1 hardware implementation.
