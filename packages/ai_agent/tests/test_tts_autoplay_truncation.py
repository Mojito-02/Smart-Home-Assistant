#!/usr/bin/env python3
#
# Regression guard for TTS auto-play and reply truncation.
#
# (1) Truncation: long LLM replies were cut to ~3s because the batch TTS HTTP
#     response buffer was too small. The HTTP response buffer must be large
#     enough for multi-sentence replies and surface visible truncation warnings.
# (2) Auto-play: board testing showed the generated PCM is playable with
#     nxplayer playraw, while the media_player buffer-mode helper returned -EIO.
#     ask_llm must therefore use the proven nxplayer raw-file path.
# (3) Long replies: board testing then showed per-segment playback can block
#     after the first segment while waiting for AUDIO_MSG_COMPLETE. ask_llm must
#     synthesize all segments into one PCM file first, then play once.
# (4) Speech text should be normalized for the Chinese TTS prompt: do not split
#     decimal numbers across segments, remove LED/RGB parenthesized asides, and
#     expand CO2/TVOC units into Chinese phrases.
# (5) Consecutive asks must not overwrite the file a previous async nxplayer
#     playback is still reading.

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AGENT_CONFIG = ROOT / "include" / "agent_config.h"
AGENT_MAIN = ROOT / "src" / "agent_main.c"
VOICE_CHANNEL = ROOT / "src" / "voice" / "voice_channel.c"
VOICE_CHANNEL_H = ROOT / "src" / "voice" / "voice_channel.h"
CMD_VOICE = ROOT / "src" / "channels" / "cmd_voice.c"
VOLC_TTS = ROOT / "src" / "voice" / "volc_tts.c"


def _define(text, name):
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("#define") and name in s:
            return s
    return ""


def _func(text, sig, span):
    i = text.index(sig)
    return text[i:i + span]


def main() -> int:
    config = AGENT_CONFIG.read_text(encoding="utf-8")
    main_src = AGENT_MAIN.read_text(encoding="utf-8")
    vc = VOICE_CHANNEL.read_text(encoding="utf-8")
    vc_h = VOICE_CHANNEL_H.read_text(encoding="utf-8")
    cmd = CMD_VOICE.read_text(encoding="utf-8")
    volc = VOLC_TTS.read_text(encoding="utf-8")

    # (1) PCM can stay 1MB, but the HTTP response carries base64/JSON overhead
    # and must be larger than the decoded PCM cap.
    pcm_val = _define(config, "AGENT_VOICE_PCM_BUF_SIZE")
    if "1024 * 1024" not in pcm_val:
        print("tts regression: PCM buffer not 1MB (%s)" % pcm_val)
        return 1
    resp_val = _define(config, "AGENT_VOICE_RESP_BUF_SIZE")
    if "2 * 1024 * 1024" not in resp_val:
        print("tts regression: response buffer not 2MB (%s)" % resp_val)
        return 1
    if "TTS response truncated" not in volc or "body_len >= AGENT_VOICE_RESP_BUF_SIZE - 1" not in volc:
        print("tts regression: truncated TTS response is not shell-visible")
        return 1

    # (2) tts_speak atomically publishes one combined PCM and transfers it to
    # the resident output service. The one-shot NSH task must not own NxPlayer.
    ts = _func(main_src, "static void tts_speak(const char *text)", 3600)
    if "audio_output_submit" not in ts:
        print("tts regression: tts_speak does not submit to resident audio output")
        return 1
    if "tool_music_play_execute(" in ts:
        print("tts regression: tts_speak still calls tool_music_play_execute")
        return 1
    if '#include "voice/voice_tts.h"' not in main_src:
        print("tts regression: tts_speak uses voice_tts_speak without header")
        return 1
    for tok in ("tts_prepare_text", "tts_is_numeric_dot",
                "tts_expand_air_quality_terms", "tts_strip_parenthesized",
                "tts_parenthetical_is_status", "tts_mem_contains",
                "二氧化碳浓度百万分之", "总挥发性有机物浓度为十亿分之"):
        if tok not in main_src:
            print("tts regression: missing speech normalization token %s" % tok)
            return 1
    for tok in ("TTS_SEGMENT_MAX_BYTES", "tts_next_segment",
                "while (*cursor)", "voice_tts_speak(segment, pcm",
                "tts_write_all(fd, pcm, pcm_len)",
                "audio_output_prepare_paths",
                "rename(", "audio_output_submit"):
        if tok not in ts:
            print("tts regression: tts_speak missing segmentation token %s" % tok)
            return 1
    if "audio_output_next_request_id" not in ts:
        print("tts regression: TTS playback does not use a unique request id")
        return 1
    loop_start = ts.index("while (*cursor)")
    play_idx = ts.index("audio_output_submit")
    if play_idx < loop_start:
        print("tts regression: tts_speak plays before synthesis loop")
        return 1
    loop_body = ts[loop_start:play_idx]
    if "audio_output_submit" in loop_body:
        print("tts regression: tts_speak still plays each segment")
        return 1
    if "open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC" not in ts:
        print("tts regression: tts_speak does not rebuild one combined PCM file")
        return 1
    if "AGENT_DATA_DIR \"/tts_out.pcm\"" in ts:
        print("tts regression: tts_speak still uses one fixed PCM output file")
        return 1
    if "tts_prepare_text(text)" not in ts:
        print("tts regression: tts_speak does not normalize speech text")
        return 1
    splitter = _func(main_src, "static bool tts_is_break_at", 1200)
    if "tts_is_numeric_dot(p, start)" not in splitter:
        print("tts regression: decimal numbers can still be split at '.'")
        return 1

    # (3) Compatibility play helper delegates to the resident service. NxPlayer
    # exists only in audio_output_service.c's independent task group.
    if "int voice_channel_play_pcm_file(const char* path)" not in vc:
        print("tts regression: voice_channel_play_pcm_file not defined")
        return 1
    if "int voice_channel_play_pcm_file(const char *path)" not in vc_h:
        print("tts regression: voice_channel_play_pcm_file not declared in header")
        return 1
    pb = _func(vc, "int voice_channel_play_pcm_file(const char* path)", 2200)
    for tok in ("audio_output_prepare_paths", "audio_output_submit"):
        if tok not in pb:
            print("tts regression: play helper missing %s" % tok)
            return 1
    for bad in ("nxplayer_create", "nxplayer_playraw", "s_tts_player",
                "audio_playback_open", "audio_playback_write",
                "audio_playback_close"):
        if bad in pb:
            print("tts regression: play helper still uses %s" % bad)
            return 1

    # (4) cmd_voice_play_tts uses the same working path (was equally broken).
    cp = _func(cmd, "void cmd_voice_play_tts(int argc, char** argv)", 700)
    if "voice_channel_play_pcm_file" not in cp:
        print("tts regression: cmd_voice_play_tts does not use play_pcm_file")
        return 1
    if "tool_music_play_execute(" in cp:
        print("tts regression: cmd_voice_play_tts still calls tool_music_play_execute")
        return 1

    # (5) No regression: test_tts and the streaming speak path still exist.
    if "int voice_channel_test_tts(const char* text, const char* out_path)" not in vc:
        print("tts regression: voice_channel_test_tts removed")
        return 1
    if "int voice_channel_speak(const char* text)" not in vc:
        print("tts regression: voice_channel_speak removed")
        return 1

    print("tts autoplay + truncation regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
