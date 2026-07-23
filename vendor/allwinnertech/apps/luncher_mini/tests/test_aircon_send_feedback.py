#!/usr/bin/env python3
"""Contract checks for observable, non-silent Aircon Send requests."""

from pathlib import Path

SOURCE = (Path(__file__).resolve().parents[1] / "luncher_mini.c").read_text()


def require(needle: str) -> None:
    assert needle in SOURCE, f"missing Aircon Send feedback contract: {needle}"


# Queue admission must be observable to the caller; a void queue silently
# discarded commands when another non-refresh operation was already pending.
require("static bool aircon_queue(int op, uint32_t id)")
require("return accepted;")
require("bool queued = aircon_queue(AIRCON_UI_SEND, aircon_selected_id);")
require("else if (op != AIRCON_UI_REFRESH) {")
require("aircon_set_send_feedback_locked(AIRCON_SEND_FEEDBACK_NONE, 0, 0);")

# Every Send press must produce an explicit state: no selection, queued, busy,
# sending, sent, or failed. Periodic refresh must not be the only status signal.
for marker in (
    "AIRCON_SEND_FEEDBACK_SELECT_SCENE",
    "AIRCON_SEND_FEEDBACK_QUEUED",
    "AIRCON_SEND_FEEDBACK_BUSY",
    "AIRCON_SEND_FEEDBACK_SENDING",
    "AIRCON_SEND_FEEDBACK_SENT",
    "AIRCON_SEND_FEEDBACK_FAILED",
):
    require(marker)

for text in (
    "Select a scene",
    "Queued scene=%lu",
    "Busy scene=%lu rc=%d",
    "Sending scene=%lu",
    "Sent scene=%lu rc=%d",
    "Send failed scene=%lu rc=%d",
):
    require(text)

# Successful feedback must depend on the scene-manager acknowledgement, not
# merely a zero IPC return code.
require("rc == 0 && result.sent")
require("aircon_send_feedback = AIRCON_SEND_FEEDBACK_SENT")
require("aircon_send_feedback = AIRCON_SEND_FEEDBACK_FAILED")

# Board logs must identify the selected scene and the completed result.
require("[aircon_ui] send queued scene=%lu")
require("[aircon_ui] send complete requested=%lu sent=%lu ack=%d rc=%d")

print("Aircon Send feedback contract OK")
