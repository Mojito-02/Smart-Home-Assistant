#!/usr/bin/env python3
#
# Regression guard for dashboard CO2/TVOC updates.
#
# SGP30 is sampled by its resident owner. The dashboard consumes the quality
# snapshot directly and must never preserve old numbers in a private cache.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
LUNCHER = ROOT / "luncher_mini.c"
CORE = ROOT.parents[0] / "env_housekeeper" / "env_housekeeper_core.c"


def main() -> int:
    luncher = LUNCHER.read_text(encoding="utf-8")
    core = CORE.read_text(encoding="utf-8")

    required_luncher = [
        "env_housekeeper_sgp30_usable",
        "env_housekeeper_sgp30_quality_name",
        "sample->quality",
    ]
    missing_luncher = [token for token in required_luncher
                       if token not in luncher]
    if missing_luncher:
        print("luncher SGP30 dashboard regression: missing " +
              ", ".join(missing_luncher))
        return 1

    forbidden = [
        "g_dashboard_sgp30",
        "update_dashboard_sgp30",
        "ENV_SGP30_BLOCKING_READ_MIN_MS",
        "env_read_sgp30_char_dev",
    ]
    present = [token for token in forbidden if token in luncher or token in core]
    if present:
        print("luncher SGP30 dashboard regression: stale cache/read path: " +
              ", ".join(present))
        return 1

    required_core = [
        "sgp30_service_get_snapshot",
        r"\"sgp30_quality\"",
        r"\"sgp30_usable\"",
        r"\"sgp30_age_ms\"",
        r"\"sgp30_last_error\"",
        r"\"sgp30_raw_co2eq_ppm\"",
        r"\"sgp30_raw_tvoc_ppb\"",
    ]
    missing_core = [token for token in required_core if token not in core]
    if missing_core:
        print("luncher SGP30 dashboard regression: missing quality contract: " +
              ", ".join(missing_core))
        return 1

    print("luncher SGP30 dashboard regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
