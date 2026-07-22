#!/usr/bin/env python3
#
# Regression guard for the NSH `luncher_mini` entry point.
#
# Bare `luncher_mini` should not trap the current ADB/NSH session in the
# foreground LVGL loop. Use `luncher_mini foreground` for that explicit mode.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "luncher_mini.c"


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")

    required = [
        "luncher_start_background()",
        'strcmp(argv[1], "foreground")',
        'task_create("luncher_ui"',
        "CONFIG_LUNCHER_MINI_APP_PRIORITY",
        "CONFIG_LUNCHER_MINI_APP_STACKSIZE",
    ]

    missing = [token for token in required if token not in source]
    if missing:
        print("luncher nonblocking start regression: missing " +
              ", ".join(missing))
        return 1

    main_pos = source.index("int luncher_mini_main(int argc")
    main_body = source[main_pos:source.index("#endif /* CONFIG_LUNCHER_MINI_APP */",
                                             main_pos)]
    if "while (1)" in main_body:
        print("luncher nonblocking start regression: public CLI entry still "
              "contains a foreground loop")
        return 1

    start_pos = main_body.index("return luncher_start_background();")
    foreground_pos = main_body.index('strcmp(argv[1], "foreground")')
    if start_pos < foreground_pos:
        print("luncher nonblocking start regression: default start occurs "
              "before explicit foreground handling")
        return 1

    print("luncher nonblocking start regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
