#!/usr/bin/env python3
"""Host-side contract checks for the independent IR scene service."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "ir_scene_manager.c").read_text()
HEADER = (ROOT / "ir_scene_manager.h").read_text()


def require(text: str, needle: str) -> None:
    assert needle in text, f"missing contract: {needle}"


def test_public_operations_are_scene_level_only():
    for name in (
        "ir_scene_manager_get_snapshot",
        "ir_scene_manager_learn_begin",
        "ir_scene_manager_learn_cancel",
        "ir_scene_manager_send",
        "ir_scene_manager_set_default",
        "ir_scene_manager_set_auto_cooling",
        "ir_scene_manager_delete_scene",
    ):
        require(HEADER, name)
    for name in ("IR_SCENE_BY_ID", "IR_SCENE_DEFAULT_ON", "IR_SCENE_OFF", "IR_SCENE_AUTO_COOL"):
        require(HEADER, name)


def test_learning_contract_is_bounded_and_single_capture():
    require(SOURCE, "IR_SCENE_MAX_EVENTS")
    require(SOURCE, "IR_CAPTURE_TIMEOUT_MS")
    require(SOURCE, "LIRC_IS_TIMEOUT")
    require(SOURCE, "total < IR_MIN_FRAME_US || total > IR_MAX_FRAME_US")
    require(SOURCE, 'stage = "capture"')
    require(SOURCE, 'stage = "persist"')
    require(
        " ".join(SOURCE.split()),
        "catalog_add_learned(runtime, &work->metadata, captured, captured_count);",
    )
    assert "wait_for_quiet(runtime)" not in SOURCE
    assert "validate_capture_pair(" not in SOURCE
    assert "second_count" not in SOURCE
    assert "average = calloc" not in SOURCE


def test_learning_failure_reports_single_frame_statistics():
    require(SOURCE, "learning failed stage=%s")
    require(SOURCE, "event_count=%u total_us=%")
    assert "first_count=%u first_total=%" not in SOURCE
    assert "second_count=%u second_total=%" not in SOURCE
    assert "pair mismatch reason=" not in SOURCE


def test_capture_range_failure_reports_real_frame_statistics():
    require(SOURCE, "capture range error reason=%s")
    require(SOURCE, 'total < IR_MIN_FRAME_US ? "short" : "long"')
    require(SOURCE, "total > UINT32_MAX ? UINT32_MAX : (uint32_t)total")
    range_check = SOURCE.index(
        "if (total < IR_MIN_FRAME_US || total > IR_MAX_FRAME_US)"
    )
    assert SOURCE.index("*count_out = count;") < range_check
    assert SOURCE.index("*total_out =") < range_check


def test_persistence_syncfs_uses_regular_slot_file_fd():
    require(SOURCE, "open(target, O_RDONLY)")
    assert "open(IR_MOUNT_DIR, O_RDONLY | O_DIRECTORY)" not in SOURCE
    assert 'stage = "open_dir"' not in SOURCE
    assert 'stage = "syncfs_dir"' not in SOURCE
    assert 'stage = "close_dir"' not in SOURCE


def test_persistence_failure_reports_exact_stage():
    for stage in (
        "serialize",
        "allocate_verify",
        "open_tmp",
        "write_tmp",
        "fsync_tmp",
        "close_tmp",
        "rename_slot",
        "open_sync_file",
        "syncfs_file",
        "close_sync_file",
        "verify_slot",
        "compare_catalog",
    ):
        require(SOURCE, f'stage = "{stage}"')
    require(SOURCE, "persist failed stage=%s")
    require(SOURCE, "target=%s tmp=%s")


def test_storage_contract_uses_two_verified_slots():
    for name in ("IR_SLOT_A", "IR_SLOT_B", "IR_SLOT_A_TMP", "IR_SLOT_B_TMP"):
        require(SOURCE, name)
    for name in ("fsync(fd)", "syncfs(fd)", "load_slot(target, verify)", "ir_crc32"):
        require(SOURCE, name)
    require(SOURCE, "IR_SCENE_STORAGE_SPLIT_BRAIN")
    require(SOURCE, "IR_SCENE_STORAGE_INCOMPATIBLE")


def test_send_selectors_have_truthful_success_result():
    require(SOURCE, "result->sent = 1")
    require(SOURCE, "written == expected")
    require(SOURCE, "IR_SCENE_AUTO_COOL")
    require(SOURCE, "mode != IR_SCENE_MODE_COOL")


if __name__ == "__main__":
    for test in (
        test_public_operations_are_scene_level_only,
        test_learning_contract_is_bounded_and_single_capture,
        test_learning_failure_reports_single_frame_statistics,
        test_capture_range_failure_reports_real_frame_statistics,
        test_persistence_syncfs_uses_regular_slot_file_fd,
        test_persistence_failure_reports_exact_stage,
        test_storage_contract_uses_two_verified_slots,
        test_send_selectors_have_truthful_success_result,
    ):
        test()
    print("IR scene manager contract OK")
