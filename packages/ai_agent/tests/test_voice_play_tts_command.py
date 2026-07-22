#!/usr/bin/env python3
#
# Regression guard for the one-shot TTS playback command.
#
# `voice_test_tts` intentionally only writes a PCM file. `voice_play_tts` must
# exercise the full synthesize -> speaker path. Playback goes through the
# nxplayer raw-file path (voice_channel_play_pcm_file), NOT
# tool_music_play_execute or the media_player buffer-mode helper. On Gemini-S1
# the generated PCM plays with `nxplayer playraw ...`, while buffer-mode
# playback returned -EIO.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT_MAIN = ROOT / "src" / "agent_main.c"
CMD_VOICE = ROOT / "src" / "channels" / "cmd_voice.c"
CMD_VOICE_H = ROOT / "src" / "channels" / "cmd_voice.h"
NSH_COMMANDS = ROOT / "src" / "channels" / "nsh_commands.c"


def require_tokens(path: Path, tokens: list[str]) -> list[str]:
    source = path.read_text(encoding="utf-8")
    return [token for token in tokens if token not in source]


def main() -> int:
    missing = []
    missing += require_tokens(
        AGENT_MAIN,
        [
            'strcmp(cmd, "voice_play_tts")',
            "ai_agent_prepare_direct_command(cmd)",
        ],
    )
    missing += require_tokens(
        CMD_VOICE,
        [
            "cmd_voice_play_tts",
            "voice_channel_test_tts(argv[1], pcm_path)",
            "voice_channel_play_pcm_file(pcm_path)",
        ],
    )
    missing += require_tokens(CMD_VOICE_H, ["cmd_voice_play_tts"])
    missing += require_tokens(
        NSH_COMMANDS,
        [
            "voice_play_tts <text>",
            'strcmp(cmd, "voice_play_tts")',
            "cmd_voice_play_tts(argc, argv)",
        ],
    )

    # The old broken media-player path must be gone from cmd_voice.c.
    if "tool_music_play_execute(" in CMD_VOICE.read_text(encoding="utf-8"):
        print("voice_play_tts regression: cmd_voice.c still calls "
              "tool_music_play_execute")
        return 1

    if missing:
        print("voice_play_tts regression: missing " + ", ".join(missing))
        return 1

    print("voice_play_tts regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
