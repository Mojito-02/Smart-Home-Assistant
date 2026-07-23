#!/usr/bin/env python3
from pathlib import Path

source = (Path(__file__).resolve().parents[1] / "luncher_mini.c").read_text()

assert "sensor_worker_main" in source
assert "sensor_snapshot_copy" in source
assert "env_housekeeper_diagnose_timeout(false, 250" in source

dashboard_start = source.rindex("static void update_dashboard(bool auto_led)")
dashboard = source[dashboard_start:source.index("static void update_dashboard_cb",
                                                dashboard_start)]
environment_start = source.rindex("static void update_environment_window(bool auto_led)")
environment = source[environment_start:source.index(
    "static void update_environment_diagnosis_cb", environment_start)]
assert "env_housekeeper_diagnose_timeout" not in dashboard
assert "env_housekeeper_diagnose_timeout" not in environment
assert "sensor_snapshot_copy" in dashboard
assert "sensor_snapshot_copy" in environment

assert "lv_btn_create(main_area)" in source
assert "LV_EVENT_PRESSED" in source
assert "lv_obj_clear_flag(main_area, LV_OBJ_FLAG_SCROLLABLE)" in source
assert "lv_obj_set_size(close_btn, 48, 40)" in source
assert "lv_obj_set_size(back, 56, 40)" in source
assert "lv_obj_set_size(btn, 96, 42)" in source
assert "lv_obj_set_height(row, 40)" in source
assert "sensor_worker_shutdown" in source
assert "aircon_worker_shutdown" in source
assert "aircon_close_dialog();" in source
assert '"Error"' in source
assert "snapshot.last_operation_rc" in source

print("Resistive touch nonblocking UI contract OK")
