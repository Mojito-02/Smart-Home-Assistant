# Smart Home Control

## Purpose

Map user intent and environment readings to Gemini-S1 hardware actions.

## Hardware Actions

Use the RGB LED as the visible actuator:

```sh
env_housekeeper set_rgb_led off
env_housekeeper set_rgb_led blue
env_housekeeper set_rgb_led green
env_housekeeper set_rgb_led yellow
env_housekeeper set_rgb_led red
env_housekeeper set_rgb_led white
```

Use this one-step diagnostic command when the user asks for automatic handling:

```sh
env_housekeeper diagnose --auto-led
```

Use SGP30 when the user asks about air quality:

```sh
env_housekeeper read_sgp30
```

## Policy

- Power is the master RGB output gate. Power off forces red and white off but
  does not stop sensor sampling.
- Red Alert only permits the proximity warning. When Power and Red Alert are
  enabled, a nearby user/object (`proximity_cm <= 10`) selects red with the
  highest priority and forces white off.
- With Power on and Red Alert off, or when no nearby object is detected, white
  follows ambient light. Lower lux means brighter white.
- Off means no nearby user/object was detected and ambient light is bright
  enough, or the user asked to disable the indicator.
- Temperature and humidity are reported as environment status only; they do
  not change the automatic LED color.
- CO2 and TVOC are reported as air quality only; they do not change the
  automatic LED color.

## Multi-step Flow

For commands such as "check the room and handle it":

1. Read SHTC3 with `env_housekeeper read_shtc3`.
2. Read LTR553 with `env_housekeeper read_ltr553`.
3. Read SGP30 with `env_housekeeper read_sgp30` when air quality is relevant.
4. For explicit automatic handling, use `env_housekeeper diagnose --auto-led`;
   this enables both Power and Red Alert.
5. With both gates enabled, decide whether `proximity_cm <= 10` first. If true,
   choose red and force white off. Otherwise map `light_lux` to white
   brightness: weaker ambient light means brighter white; bright ambient means
   off.
6. Explain the action and the reason to the user.

## Safety

Do not claim that an air conditioner, heater, or external appliance was
controlled unless an IR or MQTT tool is available and was actually called.
