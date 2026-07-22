#!/usr/bin/env python3
#
# Regression guard for one-shot AI Agent voice commands.
#
# The NSH entry path `ai_agent <cli-cmd>` used to dispatch commands such as
# `voice_test_tts` without calling `voice_channel_init()`, so no TTS backend was
# registered and the command failed with -ENODEV.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT_MAIN = ROOT / "src" / "agent_main.c"


def main() -> int:
    source = AGENT_MAIN.read_text(encoding="utf-8")

    required = [
        "ai_agent_is_voice_command",
        "ai_agent_prepare_direct_command",
        "voice_channel_init()",
        "ai_agent_prepare_direct_command(cmd)",
    ]

    missing = [token for token in required if token not in source]
    if missing:
        print("one-shot voice init regression: missing " + ", ".join(missing))
        return 1

    prepare_pos = source.index("ai_agent_prepare_direct_command(cmd)")
    dispatch_pos = source.index("return nsh_commands_dispatch(direct_argc, direct_argv);")
    if prepare_pos > dispatch_pos:
        print("one-shot voice init regression: prepare call is after dispatch")
        return 1

    print("one-shot voice init regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
