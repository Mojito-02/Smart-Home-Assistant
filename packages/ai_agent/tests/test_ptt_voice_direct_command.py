#!/usr/bin/env python3
#
# Regression guard for command/PTT voice interaction.
#
# Direct one-shot commands such as `ai_agent voice_stop` cannot rely on a
# long-running Agent loop to consume AGENT_CHAN_VOICE messages. The direct
# command path must synchronously collect ASR text, pass it to the existing
# LLM path, and let that path trigger TTS playback.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT_MAIN = ROOT / "src" / "agent_main.c"
CMD_VOICE = ROOT / "src" / "channels" / "cmd_voice.c"
VOICE_CHANNEL = ROOT / "src" / "voice" / "voice_channel.c"
VOICE_CHANNEL_H = ROOT / "src" / "voice" / "voice_channel.h"


def main() -> int:
    agent = AGENT_MAIN.read_text(encoding="utf-8")
    cmd = CMD_VOICE.read_text(encoding="utf-8")
    voice = VOICE_CHANNEL.read_text(encoding="utf-8")
    voice_h = VOICE_CHANNEL_H.read_text(encoding="utf-8")

    required_agent_tokens = [
        "ai_agent_run_voice_stop_direct",
        "voice_channel_direct_stop_with_text",
        'printf("ASR: %s\\n", text)',
        "ai_agent_is_smart_env_request(text)",
        "ai_agent_run_smart_env_llm(3, voice_argv)",
        "ai_agent_run_plain_llm(3, voice_argv)",
        'if (strcmp(cmd, "voice_stop") == 0)',
        "return ai_agent_run_voice_stop_direct();",
    ]

    missing = [token for token in required_agent_tokens if token not in agent]
    if missing:
        print("ptt direct command regression: missing " + ", ".join(missing))
        return 1

    branch_pos = agent.index('if (strcmp(cmd, "voice_stop") == 0)')
    dispatch_pos = agent.index("return nsh_commands_dispatch(direct_argc, direct_argv);")
    if branch_pos > dispatch_pos:
        print("ptt direct command regression: direct voice_stop hook is after generic dispatch")
        return 1

    if "cmd_voice_stop" not in cmd or "voice_channel_stop();" not in cmd:
        print("ptt direct command regression: console/background voice_stop path changed unexpectedly")
        return 1

    if "int voice_channel_stop_with_text(char* text_out, size_t text_cap)" not in voice:
        print("ptt direct command regression: synchronous ASR helper missing in implementation")
        return 1

    if "voice_channel_stop_with_text" not in voice_h:
        print("ptt direct command regression: synchronous ASR helper missing in header")
        return 1

    if "voice_channel_direct_stop_with_text" not in voice_h:
        print("ptt direct command regression: direct PTT stop helper missing in header")
        return 1

    stop_start = voice.index(
        "int voice_channel_stop_with_text(char* text_out, size_t text_cap)"
    )
    stop_body = voice[stop_start:voice.index("/* Strip Markdown", stop_start)]
    if "return ret;" not in stop_body:
        print("ptt direct command regression: ASR failures are swallowed as success")
        return 1
    if "ret == 0 && text[0] == '\\0'" not in stop_body:
        print("ptt direct command regression: successful empty ASR is not explicit")
        return 1

    init_required = [
        "static int s_voice_initialized",
        "if (s_voice_initialized)",
        "s_voice_initialized = 1",
    ]
    missing_init = [token for token in init_required if token not in voice]
    if missing_init:
        print("ptt direct command regression: voice init is not idempotent; missing "
              + ", ".join(missing_init))
        return 1

    init_start = voice.index("int voice_channel_init(void)")
    init_body = voice[init_start:voice.index("int voice_channel_start(void)", init_start)]
    if init_body.index("if (s_voice_initialized)") > init_body.index("s_voice.state = VOICE_IDLE"):
        print("ptt direct command regression: repeated voice init can reset active recording")
        return 1

    print("ptt direct command regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
