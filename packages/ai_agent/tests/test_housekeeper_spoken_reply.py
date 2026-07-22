#!/usr/bin/env python3

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src" / "agent_main.c"


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")

    required = [
        "AI_AGENT_HOUSEKEEPER_PROMPT",
        "智能家具管家",
        "自然、连贯的中文口语",
        "不要使用带冒号的标签式分项",
        "normalize_housekeeper_reply(response)",
    ]
    missing = [token for token in required if token not in source]
    if missing:
        print("housekeeper reply regression: missing " + ", ".join(missing))
        return 1

    if source.count("llm_chat(AI_AGENT_HOUSEKEEPER_PROMPT,") < 2:
        print("housekeeper reply regression: plain and smart ask_llm do not "
              "share the housekeeper prompt")
        return 1

    normalize_start = source.index(
        "static void normalize_housekeeper_reply(char *text)"
    )
    normalize_end = source.index("static int ai_agent_run_plain_llm", normalize_start)
    normalize_body = source[normalize_start:normalize_end]
    for token in ("0xef", "0xbc", "0x9a", "0x8c", "'\\n'", "'\\r'"):
        if token not in normalize_body.lower():
            print("housekeeper reply regression: normalizer missing " + token)
            return 1

    plain_start = source.index("static int ai_agent_run_plain_llm")
    smart_start = source.index("static int ai_agent_run_smart_env_llm")
    voice_start = source.index("static int ai_agent_run_voice_stop_direct")
    plain = source[plain_start:smart_start]
    smart = source[smart_start:voice_start]
    for name, block in (("plain", plain), ("smart", smart)):
        normalize = block.index("normalize_housekeeper_reply(response)")
        output = block.index('printf("[Agent]: %s\\n", response)')
        speech = block.index("tts_speak(response)")
        if not normalize < output < speech:
            print("housekeeper reply regression: %s response is not normalized "
                  "before output and TTS" % name)
            return 1

    print("housekeeper spoken reply regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
