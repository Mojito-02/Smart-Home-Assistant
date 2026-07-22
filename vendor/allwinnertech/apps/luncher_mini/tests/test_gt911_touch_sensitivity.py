#!/usr/bin/env python3
#
# Regression guard for pen/stylus touch responsiveness on the Gemini-S1 UI.
#
# A light pen tap can be misclassified as movement if the first DOWN event does
# not seed last_x/last_y. That prevents LVGL from reporting a click reliably.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
GT911 = ROOT / "boards" / "r528" / "drivers" / "gt911_iic_touch.c"


def _block(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i)]


def main() -> int:
    source = GT911.read_text(encoding="utf-8")

    if "#define POLL_MINDELAY  (2)" not in source:
        print("gt911 touch regression: POLL_MINDELAY is not 2 ticks")
        return 1
    if "#define POLL_MAXDELAY  (20)" not in source:
        print("gt911 touch regression: POLL_MAXDELAY is not 20 ticks")
        return 1
    if "#define POLL_INCREMENT (2)" not in source:
        print("gt911 touch regression: POLL_INCREMENT is not 2 ticks")
        return 1
    if "#define GT911_MOVE_THRESH_PIX 2" not in source:
        print("gt911 touch regression: move threshold is not 2 px")
        return 1

    down_block = _block(source, "case TOUCH_INVALID:", "case TOUCH_VALID:")
    for token in (
        "sample->point[0].flags |= TOUCH_DOWN",
        "priv->last_x = sample->point[0].x",
        "priv->last_y = sample->point[0].y",
        "priv->last_state = TOUCH_VALID",
        "touch_event(priv->lower.priv, sample)",
    ):
        if token not in down_block:
            print("gt911 touch regression: first DOWN block missing " + token)
            return 1

    if down_block.index("priv->last_x") > down_block.index("touch_event"):
        print("gt911 touch regression: first DOWN saves last_x after event")
        return 1
    if down_block.index("priv->last_y") > down_block.index("touch_event"):
        print("gt911 touch regression: first DOWN saves last_y after event")
        return 1

    print("gt911 touch sensitivity regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
