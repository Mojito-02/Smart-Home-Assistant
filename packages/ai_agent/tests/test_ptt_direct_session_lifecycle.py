#!/usr/bin/env python3
#
# Regression guard for direct NSH PTT lifecycle.
#
# Separate commands such as:
#   ai_agent voice_start
#   ai_agent voice_stop
# must not rely on the transient one-shot command stack/thread staying alive.
# The direct command path needs a background PTT session with shell-visible
# diagnostics so board failures do not collapse into "Voice stop failed: -22".

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT_MAIN = ROOT / "src" / "agent_main.c"
CMD_VOICE = ROOT / "src" / "channels" / "cmd_voice.c"
CMD_VOICE_H = ROOT / "src" / "channels" / "cmd_voice.h"
VOICE_CHANNEL = ROOT / "src" / "voice" / "voice_channel.c"
VOICE_CHANNEL_H = ROOT / "src" / "voice" / "voice_channel.h"
CAPTURE_SERVICE = ROOT / "src" / "voice" / "voice_capture_service.c"
CAPTURE_SERVICE_H = ROOT / "src" / "voice" / "voice_capture_service.h"


def require(source: str, tokens: list[str], label: str) -> bool:
    missing = [token for token in tokens if token not in source]
    if missing:
        print(f"ptt direct session regression: {label} missing "
              + ", ".join(missing))
        return False
    return True


def main() -> int:
    agent = AGENT_MAIN.read_text(encoding="utf-8")
    cmd = CMD_VOICE.read_text(encoding="utf-8")
    cmd_h = CMD_VOICE_H.read_text(encoding="utf-8")
    voice = VOICE_CHANNEL.read_text(encoding="utf-8")
    voice_h = VOICE_CHANNEL_H.read_text(encoding="utf-8")
    if not CAPTURE_SERVICE.exists() or not CAPTURE_SERVICE_H.exists():
        print("ptt direct session regression: resident capture service missing")
        return 1
    service = CAPTURE_SERVICE.read_text(encoding="utf-8")
    service_h = CAPTURE_SERVICE_H.read_text(encoding="utf-8")

    if not require(voice_h, [
        "voice_channel_direct_start",
        "voice_channel_direct_stop_with_text",
        "voice_channel_state_name",
        "voice_channel_is_recording",
    ], "voice_channel.h direct-session API"):
        return 1

    if not require(voice, [
        "voice_channel_direct_start",
        "voice_channel_direct_stop_with_text",
        "voice_channel_state_name",
    ], "voice_channel.c background session"):
        return 1

    if not require(service_h, [
        "voice_capture_service_ensure_started",
        "voice_capture_service_start",
        "voice_capture_service_stop_with_text",
        "voice_capture_service_get_status",
    ], "voice_capture_service.h API"):
        return 1

    if not require(service, [
        '"/ai_cap_cmd"',
        'task_create("ai_voice_cap"',
        '"/ai_r_%d_%08" PRIx32',
        "mq_timedsend",
        "mq_timedreceive",
        "char text[512]",
        "voice_channel_start()",
        "voice_channel_stop_with_text",
    ], "voice_capture_service.c resident MQ owner"):
        return 1

    if "#define CAPTURE_REPLY_NAME_SIZE 32" not in service:
        print("ptt direct session regression: reply queue name exceeds "
              "NuttX's 31-character limit")
        return 1

    if "sizeof(struct capture_reply_s) <= 1024" not in service:
        print("ptt direct session regression: capture reply size is not guarded")
        return 1

    forbidden = [
        "static int voice_direct_task_main",
        'task_create("voice_ptt"',
        "s_direct.stop_requested",
        "s_direct.result_ready",
    ]
    present = [token for token in forbidden if token in voice]
    if present:
        print("ptt direct session regression: legacy cross-task globals remain: "
              + ", ".join(present))
        return 1

    if not require(voice, [
        "voice_capture_service_start",
        "voice_capture_service_stop_with_text",
    ], "voice_channel.c MQ compatibility wrappers"):
        return 1

    if not require(cmd, [
        "ret = voice_channel_start()",
        "Voice start failed: %d",
        "voice_channel_state_name()",
        "cmd_voice_status",
    ], "cmd_voice.c visible diagnostics"):
        return 1

    if "void cmd_voice_status(void);" not in cmd_h:
        print("ptt direct session regression: cmd_voice_status declaration missing")
        return 1

    if not require(agent, [
        'if (strcmp(cmd, "voice_start") == 0)',
        "ai_agent_run_voice_start_direct",
        "voice_channel_direct_start",
        "voice_channel_direct_stop_with_text",
        "No active recording",
    ], "agent_main.c direct command hooks"):
        return 1

    start_pos = agent.index('if (strcmp(cmd, "voice_start") == 0)')
    stop_pos = agent.index('if (strcmp(cmd, "voice_stop") == 0)')
    dispatch_pos = agent.index("return nsh_commands_dispatch(direct_argc, direct_argv);")
    if not (start_pos < dispatch_pos and stop_pos < dispatch_pos):
        print("ptt direct session regression: direct PTT hooks must run before generic dispatch")
        return 1

    print("ptt direct session regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
