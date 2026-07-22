#!/usr/bin/env python3
"""Regression guards for WebSocket control frames and stream fallback audio."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VOLC_ASR = ROOT / "src" / "voice" / "volc_asr.c"
VOICE_ASR = ROOT / "src" / "voice" / "voice_asr.c"
VOICE_ASR_H = ROOT / "include" / "voice" / "voice_asr.h"
VOICE_CHANNEL = ROOT / "src" / "voice" / "voice_channel.c"


def main() -> int:
    asr = VOLC_ASR.read_text(encoding="utf-8")
    voice_asr = VOICE_ASR.read_text(encoding="utf-8")
    voice_asr_h = VOICE_ASR_H.read_text(encoding="utf-8")
    voice_channel = VOICE_CHANNEL.read_text(encoding="utf-8")

    required = [
        "#define WS_OPCODE_PING 0x09",
        "#define WS_OPCODE_PONG 0x0A",
        "static int ws_send_control(",
        "if (opcode == WS_OPCODE_PING)",
        "opcode != WS_OPCODE_BINARY",
        "voice_asr_stream_copy_recovery_audio",
        "volc_asr_stream_copy_recovery_audio",
        "unsigned char recovery[AGENT_ASR_CHUNK_SIZE * 2]",
        "copy_recovery_audio",
    ]

    sources = asr + voice_asr + voice_asr_h + voice_channel
    missing = [token for token in required if token not in sources]
    if missing:
        print("volc asr control/recovery regression: missing " + ", ".join(missing))
        return 1

    print("volc asr control/recovery regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
