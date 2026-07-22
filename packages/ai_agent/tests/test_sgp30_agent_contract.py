#!/usr/bin/env python3
"""Regression guard for quality-aware SGP30 Agent decisions."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    registry = (ROOT / "src/tools/tool_registry.c").read_text(encoding="utf-8")
    loader = (ROOT / "src/tools/skill_loader.c").read_text(encoding="utf-8")
    agent = (ROOT / "src/agent_main.c").read_text(encoding="utf-8")

    read_tool = registry[registry.index('"read_sgp30"') :]
    read_tool = read_tool[: read_tool.index("tool_read_sgp30_execute")]
    assert "equivalent CO2" in read_tool
    assert "sgp30_quality" in read_tool
    assert "sgp30_usable" in read_tool

    environment = loader[
        loader.index("#define BUILTIN_ENVIRONMENT_MONITOR") :
        loader.index("#define BUILTIN_SMART_HOME_CONTROL")
    ]
    assert "sgp30_usable" in environment
    assert "sgp30_quality" in environment
    assert "SATURATED" in environment
    assert "sensor is saturated" in environment.lower()

    threshold = "co2eq_ppm >= 1000 or tvoc_ppb >= 600"
    assert threshold in environment
    threshold_pos = environment.index(threshold)
    usable_pos = environment.rfind("sgp30_usable", 0, threshold_pos)
    assert usable_pos >= 0, "numeric thresholds must be gated by sgp30_usable"

    smart_prompt = agent[
        agent.index("硬件工具 diagnose_environment 已执行") :
        agent.index("不要再调用工具，不要输出 Markdown 表格")
    ]
    assert "sgp30_usable" in smart_prompt
    assert "SATURATED" in smart_prompt
    assert "无法量化" in smart_prompt

    print("SGP30 Agent quality contract regression: OK")


if __name__ == "__main__":
    main()
