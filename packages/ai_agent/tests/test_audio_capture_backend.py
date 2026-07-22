#!/usr/bin/env python3
#
# Regression guard for Gemini-S1 PTT capture startup.
#
# Board evidence:
#   - /dev/audio/pcm0c records successfully through nxrecorder.
#   - ai_agent voice_start still returned -EIO before this guard.
#
# The AI Agent capture wrapper should use the board-verified nxrecorder path:
# /dev/audio/pcm0c + nxrecorder_recordinternal(AUDIO_FMT_PCM, 1, 16, 16000, 1).
# The media_recorder source path failed on board before prepare/start.

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AUDIO_CAPTURE = ROOT / "src" / "voice" / "audio_capture.c"
VOICE_CHANNEL = ROOT / "src" / "voice" / "voice_channel.c"
NXRECORDER = ROOT.parents[1] / "apps" / "system" / "nxrecorder" / "nxrecorder.c"


def require(source: str, tokens: list[str], label: str) -> bool:
    missing = [token for token in tokens if token not in source]
    if missing:
        print("audio capture backend regression: "
              + label + " missing " + ", ".join(missing))
        return False
    return True


def main() -> int:
    capture = AUDIO_CAPTURE.read_text(encoding="utf-8")
    voice = VOICE_CHANNEL.read_text(encoding="utf-8")
    nxrecorder = NXRECORDER.read_text(encoding="utf-8")

    if '#define CAP_FIFO_PATH "/dev/voice_cap.pcm"' not in capture:
        print("audio capture backend regression: capture FIFO must live at "
              "/dev/voice_cap.pcm, not below the mounted /data filesystem")
        return 1

    forbidden_diagnostics = [
        "audio_capture_run_fifo_probe",
        "voice_cap_probe",
        'AGENT_DATA_DIR "/voice_cap.pcm"',
        "audio_capture_set_fifo_blocking",
    ]
    present = [token for token in forbidden_diagnostics if token in capture]
    if present:
        print("audio capture backend regression: production capture still "
              "contains the destructive probe or an unbounded FIFO read: "
              + ", ".join(present))
        return 1

    forbidden = [
        "media_recorder_open(MEDIA_SOURCE_MIC)",
        'media_recorder_open("cap")',
        "media_recorder_prepare",
        "media_recorder_start",
        "media_recorder_read_data",
    ]
    present = [token for token in forbidden if token in capture]
    if present:
        print("audio capture backend regression: media_recorder path still present: "
              + ", ".join(present))
        return 1

    if not require(capture, [
        "nxrecorder_create",
        "mkfifo",
        "CAP_FIFO_PATH",
        "nxrecorder_setdevice",
        "nxrecorder_recordinternal",
        "nxrecorder_stop",
        "nxrecorder_release",
        "audio_capture_stop_writer",
        "AUDIO_FMT_PCM",
        "O_RDONLY | O_NONBLOCK",
        "read(cap->fifo_fd",
        "Audio capture open failed",
        "Audio capture start failed",
    ], "nxrecorder capture backend"):
        return 1

    open_body = capture[capture.index("audio_capture_t* audio_capture_open"):
                        capture.index("int audio_capture_start")]
    start_body = capture[capture.index("int audio_capture_start"):
                         capture.index("int audio_capture_read")]

    if not (open_body.index("nxrecorder_create") < open_body.index("mkfifo")):
        print("audio capture backend regression: open must create recorder "
              "before creating the FIFO")
        return 1

    # Open the FIFO reader before the recording consumer thread can run.
    # Opening it inside audio_capture_start() is too late: recording_thread
    # posts rec_ready and can immediately read fifo_fd while it is still -1,
    # then concurrently free the capture object used by the starter.
    if "audio_capture_open_fifo_reader" not in open_body:
        print("audio capture backend regression: FIFO reader is not opened "
              "before the consumer thread can run")
        return 1
    reader_pos = open_body.index("audio_capture_open_fifo_reader")
    mkfifo_pos = open_body.index("mkfifo")
    setdev_open_pos = open_body.index("nxrecorder_setdevice")
    if not (mkfifo_pos < reader_pos < setdev_open_pos):
        print("audio capture backend regression: FIFO reader must open after "
              "mkfifo and before device binding/thread creation")
        return 1
    if "audio_capture_open_fifo_reader" in start_body:
        print("audio capture backend regression: FIFO reader still opens in "
              "start after the consumer thread is running")
        return 1

    # Start only binds the device and starts nxrecorder. The already-open
    # reader remains before nxrecorder's blocking O_WRONLY output open.
    setdev_pos = start_body.index("nxrecorder_setdevice")
    start_pos = start_body.index("nxrecorder_recordinternal")
    if not (setdev_pos < start_pos):
        print("audio capture backend regression: start must bind device before "
              "starting nxrecorder")
        return 1

    if "AGENT_AUDIO_CAPTURE_DEV" not in capture:
        print("audio capture backend regression: capture backend must use "
              "configured AGENT_AUDIO_CAPTURE_DEV")
        return 1

    if "[nxrec-debug]" in nxrecorder:
        print("audio capture backend regression: temporary NxRecorder debug "
              "instrumentation remains after root-cause confirmation")
        return 1

    if not require(voice, [
        "Audio capture open failed",
        "Audio capture start failed",
        "audio_capture_stop_writer",
        "first_chunk",
        "sem_timedwait(&s_voice.first_chunk",
    ], "voice_channel visible capture failure hints"):
        return 1

    for signature in (
        "int voice_channel_stop(void)",
        "int voice_channel_stop_with_text(char* text_out, size_t text_cap)",
    ):
        start = voice.index(signature)
        body = voice[start:start + 5200]
        stop_pos = body.find("audio_capture_stop_writer")
        join_pos = body.find("pthread_join(s_voice.rec_thread")
        if stop_pos < 0 or join_pos < 0 or stop_pos > join_pos:
            print("audio capture backend regression: %s must stop the FIFO "
                  "writer before joining the reader" % signature)
            return 1

    print("audio capture backend regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
