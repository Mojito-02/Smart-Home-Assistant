#!/usr/bin/env python3
"""Guard smart-environment prompts against byte-level UTF-8 truncation."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT_MAIN = ROOT / "src" / "agent_main.c"


def main() -> int:
    source = AGENT_MAIN.read_text(encoding="utf-8")
    start = source.index("static int ai_agent_run_smart_env_llm")
    end = source.index("static int ai_agent_run_voice_stop_direct", start)
    smart_env = source[start:end]

    forbidden = [
        "char prompt[1280]",
        "snprintf(prompt, sizeof(prompt)",
    ]
    required = [
        "AI_AGENT_SMART_ENV_PROMPT_TEMPLATE",
        "size_t prompt_cap",
        "prompt = malloc(prompt_cap)",
        "snprintf(prompt, prompt_cap",
        "free(prompt)",
    ]

    present = [token for token in forbidden if token in smart_env]
    missing = [token for token in required if token not in source]
    if present or missing:
        details = []
        if present:
            details.append("fixed-byte prompt remains: " + ", ".join(present))
        if missing:
            details.append("missing dynamic prompt handling: " + ", ".join(missing))
        print("smart env UTF-8 prompt regression: " + "; ".join(details))
        return 1

    add_pos = smart_env.index(
        'cJSON_AddStringToObject(msg, "content", prompt);'
    )
    free_pos = smart_env.index("free(prompt)", add_pos)
    if free_pos < add_pos:
        print("smart env UTF-8 prompt regression: prompt freed before cJSON copy")
        return 1

    print("smart env UTF-8 prompt regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
