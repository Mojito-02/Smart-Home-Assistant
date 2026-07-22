#!/usr/bin/env python3
#
# Regression guard for Volcengine TTS diagnostics.
#
# Board-side NSH only showed "TTS failed: -5", hiding the HTTP status or
# service error body that explains bad credentials, resource IDs, or speaker
# IDs. Keep the direct test path observable from the shell.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VOLC_TTS = ROOT / "src" / "voice" / "volc_tts.c"


def main() -> int:
    source = VOLC_TTS.read_text(encoding="utf-8")

    required = [
        '"Content-Type", "application/json"',
        '"X-Api-Request-Id"',
        "printf(\"TTS HTTP %d",
        "printf(\"TTS service error %d",
    ]

    missing = [token for token in required if token not in source]
    if missing:
        print("volc tts diagnostics regression: missing " + ", ".join(missing))
        return 1

    print("volc tts diagnostics regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
