#!/usr/bin/env python3

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "sgp30.c"
UORB = ROOT / "sgp30_uorb.c"
REPO = next(parent for parent in Path(__file__).resolve().parents
            if (parent / "nuttx/include/nuttx/sensors/sgp30.h").exists())
HEADER = REPO / "nuttx/include/nuttx/sensors/sgp30.h"


def require(text: str, token: str, errors: list[str]) -> None:
    if token not in text:
        errors.append(f"missing {token!r}")


def main() -> int:
    driver = DRIVER.read_text(encoding="utf-8")
    uorb = UORB.read_text(encoding="utf-8")
    header = HEADER.read_text(encoding="utf-8")
    errors: list[str] = []

    require(driver, "0x2008, 12000", errors)
    if "0x2008, 1000000" in driver:
        errors.append("production driver still busy-waits one second")

    for token in (
        "enum sgp30_quality_e",
        "struct sgp30_snapshot_s",
        "update_sequence",
        "sample_sequence",
        "sample_timestamp_us",
        "sgp30_service_get_snapshot",
    ):
        require(header, token, errors)

    require(uorb, "sgp30_service_get_snapshot", errors)
    require(uorb, "CLOCK_MONOTONIC", errors)
    require(uorb, "TIMER_ABSTIME", errors)
    require(uorb, "data.tvoc_ppb / 1000.0f", errors)
    require(uorb, "SGP30_REINIT_FAILURE_THRESHOLD", errors)
    require(uorb, "SGP30_REINIT_MIN_INTERVAL_US", errors)
    require(uorb, "priv->warmup_samples < SGP30_WARMUP_SAMPLES", errors)

    fetch_start = uorb.find("static int sgp30_fetch(")
    fetch_end = uorb.find("static int sgp30_activate(", fetch_start)
    if fetch_start >= 0 and fetch_end >= 0:
        fetch = uorb[fetch_start:fetch_end]
        if "SNIOC_READ_CONVERT_DATA" in fetch:
            errors.append("uORB fetch still triggers a hardware measurement")

    thread_start = uorb.find("static int sgp30_thread(")
    thread_end = uorb.find("int sgp30_uorb_register(", thread_start)
    thread = uorb[thread_start:thread_end]
    if thread.count("sgp30_measure_for_service") != 1:
        errors.append("the owner thread must contain exactly one measurement call")
    require(driver, "sgp30_service_get_snapshot(&snapshot)", errors)
    ioctl_start = driver.find("case SNIOC_READ_CONVERT_DATA:")
    ioctl_end = driver.find("case SNIOC_READ_RAW_DATA:", ioctl_start)
    if ioctl_start >= 0 and ioctl_end >= 0 and \
            "sgp30_measure_airq" in driver[ioctl_start:ioctl_end]:
        errors.append("character ioctl still triggers a hardware measurement")

    require(driver,
            "sgp30_set_command_param(buf + 0, baseline->tvoc_baseline)",
            errors)
    require(driver,
            "sgp30_set_command_param(buf + 1, baseline->co2eq_baseline)",
            errors)

    if errors:
        print("SGP30 single-owner regression: FAIL")
        for error in errors:
            print(f" - {error}")
        return 1

    print("SGP30 single-owner regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
