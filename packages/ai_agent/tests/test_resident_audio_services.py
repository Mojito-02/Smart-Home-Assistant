#!/usr/bin/env python3
"""Regression guards for task-group-safe speaker and direct PTT services."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT_MAIN = ROOT / "src" / "agent_main.c"
VOICE_CHANNEL = ROOT / "src" / "voice" / "voice_channel.c"
AUDIO_SERVICE = ROOT / "src" / "voice" / "audio_output_service.c"
AUDIO_SERVICE_H = ROOT / "src" / "voice" / "audio_output_service.h"
NXPLAYER = ROOT.parents[1] / "apps" / "system" / "nxplayer" / "nxplayer.c"
NXPLAYER_H = ROOT.parents[1] / "apps" / "include" / "system" / "nxplayer.h"
NXRECORDER = ROOT.parents[1] / "apps" / "system" / "nxrecorder" / "nxrecorder.c"
MAKEFILE = ROOT / "Makefile"
CMAKE = ROOT / "CMakeLists.txt"


def require(path: Path, tokens: tuple[str, ...]) -> list[str]:
    if not path.exists():
        return [str(path)]
    source = path.read_text(encoding="utf-8")
    return [token for token in tokens if token not in source]


def main() -> int:
    missing = []
    missing += require(AUDIO_SERVICE_H, (
        "audio_output_service_ensure_started",
        "audio_output_submit",
        "audio_output_suspend",
        "audio_output_resume",
        "audio_output_get_status",
    ))
    missing += require(AUDIO_SERVICE, (
        '"/ai_audio_cmd"',
        'task_create("ai_audio_out"',
        "mq_open",
        "nxplayer_playraw",
        "nxplayer_stop",
        "unlink",
        "AUDIO_OUTPUT_SUSPENDED",
    ))
    missing += require(NXPLAYER_H, (
        "NXPLAYER_EVENT_STARTED",
        "NXPLAYER_EVENT_FINISHED",
        "nxplayer_set_event_callback",
    ))
    missing += require(NXPLAYER, (
        "NXPLAYER_STATE_STARTING",
        "NXPLAYER_EVENT_STARTED",
        "NXPLAYER_EVENT_FINISHED",
        "pplayer->state = NXPLAYER_STATE_STARTING",
        "pplayer->mq = (mqd_t)-1",
        "pplayer->mq != (mqd_t)-1 && pplayer->play_id > 0",
    ))
    missing += require(NXRECORDER, (
        "NXRECORDER_STATE_STARTING",
        "precorder->state = NXRECORDER_STATE_STARTING",
        "precorder->mq = (mqd_t)-1",
        "precorder->mq != (mqd_t)-1 && precorder->record_id > 0",
    ))
    missing += require(MAKEFILE, ("src/voice/audio_output_service.c",))
    missing += require(CMAKE, ("src/voice/audio_output_service.c",))
    if missing:
        print("resident audio service regression: missing " + ", ".join(missing))
        return 1

    agent = AGENT_MAIN.read_text(encoding="utf-8")
    voice = VOICE_CHANNEL.read_text(encoding="utf-8")
    if "audio_output_submit" not in agent or "rename(" not in agent:
        print("resident audio service regression: one-shot TTS does not "
              "atomically publish and submit PCM to the resident service")
        return 1
    forbidden = ("s_tts_player", "nxplayer_playraw(s_tts_player")
    present = [token for token in forbidden if token in voice]
    if present:
        print("resident audio service regression: voice channel still owns "
              "one-shot NxPlayer state: " + ", ".join(present))
        return 1

    speak_start = voice.index("int voice_channel_speak(const char* text)")
    speak_end = voice.index("int voice_channel_test_tts", speak_start)
    speak = voice[speak_start:speak_end]
    if "audio_output_submit" not in speak or "rename(" not in speak:
        print("resident audio service regression: background/UI speak path "
              "does not publish PCM to the resident service")
        return 1
    if "audio_playback_open" in speak:
        print("resident audio service regression: background/UI speak still "
              "owns a media player in the caller task group")
        return 1

    print("resident audio service regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
