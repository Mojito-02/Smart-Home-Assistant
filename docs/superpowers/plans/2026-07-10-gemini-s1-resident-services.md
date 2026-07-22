# Gemini-S1 Resident Services Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make repeated LLM/TTS calls, speaker playback, direct PTT capture, and SGP30 readings reliable on Gemini-S1 without changing the user-facing commands.

**Architecture:** Two independent NuttX task groups own NxPlayer and NxRecorder and communicate with one-shot NSH commands through named message queues. HTTPS connections are owned by explicit origin-bound sessions, while the existing R528 SGP30 kthread becomes the only measurement owner and publishes a quality-aware snapshot.

**Tech Stack:** NuttX/openvela C, POSIX task/message-queue APIs, NxPlayer/NxRecorder, mbedTLS, uORB, cJSON, Python structural regressions, Gemini-S1 R528 firmware build.

## Global Constraints

- Preserve `ai_agent ask_llm`, `voice_start`, `voice_stop`, `voice_status`, environment UI, and LED behavior.
- Audio command queue is `/ai_audio_cmd`; capture command queue is `/ai_cap_cmd`; reply queues use `/ai_r_<pid>_<request_id>` and carry values, never pointers or file descriptors.
- Capture FIFO is `/dev/voice_cap.pcm` and is opened reader-first.
- PCM is s16le, 16 kHz, mono; ownership transfers after a successful MQ enqueue and the service deletes every terminal file.
- TLS sessions are bound to one `(host, port)` and one `getpid()` owner; POST is not retried after any application byte is written.
- TLS connect/handshake is bounded by 15 seconds, write by 15 seconds, read idle by 30 seconds, and a whole request by 120 seconds using `CLOCK_MONOTONIC` absolute deadlines.
- SGP30 measurement start-to-start period is one second and the 0x2008 response wait is 12 ms; only the R528 service kthread may trigger air-quality measurement.
- Only `SGP30_QUALITY_VALID` produces `sgp30_usable=true`; non-valid values are diagnostic raw fields and never numeric Agent conclusions.
- Preserve unrelated dirty files in `apps` and `vendor/allwinnertech`; do not reset or stage them.

---

### Task 1: Task-Scoped TLS and Observable LLM Requests

**Files:**
- Create: `packages/ai_agent/tests/test_tls_task_scope.py`
- Modify: `packages/ai_agent/src/infra/vela_tls.h`
- Modify: `packages/ai_agent/src/infra/vela_tls.c`
- Modify: `packages/ai_agent/src/llm/llm_proxy.c`
- Modify: `packages/ai_agent/src/channels/nsh_commands.c`
- Modify: `packages/ai_agent/Kconfig`

**Interfaces:**
- Produces: `vela_tls_session_init(session, host, port)`, `vela_https_request_session(session, method, path, headers, body, body_len, response, capacity, out_len, options)`, `vela_tls_session_close(session)`.
- Preserves: `vela_https_request()`, `vela_https_get()`, and `vela_https_post_json()` as one-request compatibility wrappers.

- [ ] **Step 1: Write the failing TLS ownership regression**

```python
tls = (ROOT / "src/infra/vela_tls.c").read_text()
hdr = (ROOT / "src/infra/vela_tls.h").read_text()
nsh = (ROOT / "src/channels/nsh_commands.c").read_text()
assert "s_pool[" not in tls and "pool_acquire" not in tls
assert "vela_tls_session_init" in hdr and "getpid()" in tls
assert "CLOCK_MONOTONIC" in tls and "120000" in tls
assert "application_bytes_written" in tls
assert "fflush(stdout)" in nsh[nsh.index("cmd_llm_test"):nsh.index("cmd_llm_test") + 1800]
```

- [ ] **Step 2: Run it and verify RED**

Run: `python3 packages/ai_agent/tests/test_tls_task_scope.py`

Expected: failure on the existing static pool and missing session API.

- [ ] **Step 3: Implement session ownership and compatibility wrappers**

```c
struct vela_tls_session_s {
  pid_t owner;
  char host[128];
  char port[8];
  void *impl;
};

struct vela_https_options_s {
  bool retry_safe;
  const char *dedup_request_id;
  uint32_t total_timeout_ms;
};
```

Every request and close checks `session->owner == getpid()` before touching `impl`. The compatibility wrapper initializes a temporary session, performs one request, and closes it on one cleanup path.

- [ ] **Step 4: Add absolute deadlines and safe retry rules**

Use one `CLOCK_MONOTONIC` request deadline. Configure socket timeouts from the remaining time before every blocking phase. Record whether any header/body application byte was written; retry GET/HEAD once on a fresh context, but retry POST only while that count is zero or the options explicitly provide both `retry_safe=true` and a non-empty deduplication ID.

- [ ] **Step 5: Flush and expose stages**

Add `fflush(stdout)` immediately after `LLM minimal test: ...`. Log `init`, `dns`, `connect`, `handshake`, `write`, `first_byte`, `read`, and `done` with elapsed milliseconds and rc, without credentials.

- [ ] **Step 6: Verify GREEN and regression**

Run: `python3 packages/ai_agent/tests/test_tls_task_scope.py`

Run: `python3 -m py_compile packages/ai_agent/tests/*.py`

Expected: both commands exit 0.

### Task 2: NxPlayer Lifecycle and Resident Audio Output

**Files:**
- Create: `packages/ai_agent/src/voice/audio_output_service.h`
- Create: `packages/ai_agent/src/voice/audio_output_service.c`
- Create: `packages/ai_agent/tests/test_audio_output_service.py`
- Modify: `apps/include/system/nxplayer.h`
- Modify: `apps/system/nxplayer/nxplayer.c`
- Modify: `packages/ai_agent/src/agent_main.c`
- Modify: `packages/ai_agent/src/voice/voice_channel.c`
- Modify: `packages/ai_agent/src/channels/cmd_voice.c`
- Modify: `packages/ai_agent/CMakeLists.txt`
- Modify: `packages/ai_agent/Makefile`

**Interfaces:**
- Produces: `audio_output_service_ensure_started()`, `audio_output_submit()`, `audio_output_suspend()`, `audio_output_resume()`, and `audio_output_get_status()`.
- Produces: NxPlayer `STARTED` after `AUDIOIOC_START`, and `FINISHED(rc)` after cleanup.

- [ ] **Step 1: Write and run the failing audio service regression**

Assert the service task name `ai_audio_out`, `/ai_audio_cmd`, named reply queues, SUBMIT/SUSPEND/RESUME barriers, unique `audio_out/tts_<generation>_<request>` paths, and absence of direct one-shot `nxplayer_playraw()` from Agent/TTS call sites.

Run: `python3 packages/ai_agent/tests/test_audio_output_service.py`

Expected: failure because the service files and NxPlayer lifecycle callback do not exist.

- [ ] **Step 2: Add NxPlayer STARTING and lifecycle events**

Set STARTING while holding the player lock before `pthread_create()`. Emit STARTED only after `AUDIOIOC_START` succeeds. Preserve the terminal rc and emit FINISHED after device, queue, and file cleanup. Make `nxplayer_stop()` stop both STARTING and PLAYING sessions.

- [ ] **Step 3: Implement the resident command service**

Use `task_create("ai_audio_out", ...)`, `/ai_audio_cmd`, `mq_maxmsg=4`, fixed-size command/reply structures, and bounded send/receive. Coalesce only adjacent SUBMIT commands. SUSPEND is a barrier that deletes queued PCM, stops current playback, waits for FINISHED, and then rejects new SUBMIT with `-EBUSY` until matching generation RESUME.

- [ ] **Step 4: Route all TTS playback through the service**

Write each answer to `tts_<generation>_<request>.tmp`, close and rename to `.pcm`, then call `audio_output_submit()`. Remove static four-file rotation and direct NxPlayer ownership from the one-shot command.

- [ ] **Step 5: Verify GREEN**

Run: `python3 packages/ai_agent/tests/test_audio_output_service.py`

Run: `python3 packages/ai_agent/tests/test_tts_autoplay_truncation.py`

Expected: both exit 0.

### Task 3: Reader-First FIFO and Resident PTT Capture

**Files:**
- Create: `packages/ai_agent/src/voice/voice_capture_service.h`
- Create: `packages/ai_agent/src/voice/voice_capture_service.c`
- Create: `packages/ai_agent/tests/test_voice_capture_service.py`
- Modify: `packages/ai_agent/src/voice/audio_capture.h`
- Modify: `packages/ai_agent/src/voice/audio_capture.c`
- Modify: `packages/ai_agent/src/voice/voice_channel.c`
- Modify: `packages/ai_agent/src/voice/voice_channel.h`
- Modify: `apps/include/system/nxrecorder.h`
- Modify: `apps/system/nxrecorder/nxrecorder.c`
- Modify: `packages/ai_agent/CMakeLists.txt`
- Modify: `packages/ai_agent/Makefile`

**Interfaces:**
- Produces: `voice_capture_service_ensure_started()`, `voice_capture_start()`, `voice_capture_stop_with_text()`, and `voice_capture_get_status()`.
- Consumes: `audio_output_suspend(capture_generation, 3000)` and matching `audio_output_resume()`.

- [ ] **Step 1: Strengthen and run the failing capture tests**

Require `/dev/voice_cap.pcm`, no `audio_capture_run_fifo_probe`, reader-first ordering, separate `writer_started`/`first_chunk`, `/ai_cap_cmd`, 512-byte by-value text reply, and stop-writer-before-reader-join.

Run: `python3 packages/ai_agent/tests/test_audio_capture_backend.py`

Run: `python3 packages/ai_agent/tests/test_voice_capture_service.py`

Expected: failure on the old `/data` path/probe and missing capture service.

- [ ] **Step 2: Fix FIFO and recorder lifecycle**

Create and open `/dev/voice_cap.pcm` with `O_RDONLY | O_NONBLOCK` before `nxrecorder_recordinternal()`. Add NxRecorder STARTING under its lock so stop handles the pre-RECORDING window. Do not convert the FIFO reader to permanently blocking mode.

- [ ] **Step 3: Implement capture MQ service**

The `ai_voice_cap` task owns recorder, FIFO and ASR. START first obtains audio SUSPENDED, starts the writer, and replies RECORDING only after the first non-empty chunk within three seconds. STOP starts recorder shutdown while the sole reader drains to EOF, then joins, releases, closes and unlinks before ASR finalization.

- [ ] **Step 4: Guarantee resume on every exit**

Use one cleanup path that calls `audio_output_resume(capture_generation)` for success, empty text, start failure, stop failure, ASR failure, and service restart. A stale generation cannot resume a newer capture.

- [ ] **Step 5: Verify GREEN**

Run: `for t in packages/ai_agent/tests/test_audio_capture_backend.py packages/ai_agent/tests/test_voice_capture_service.py packages/ai_agent/tests/test_ptt_direct_session_lifecycle.py packages/ai_agent/tests/test_ptt_voice_direct_command.py; do python3 "$t" || exit 1; done`

Expected: all four scripts exit 0.

### Task 4: SGP30 Single Owner and Quality Snapshot

**Files:**
- Create: `vendor/allwinnertech/chips/r528/drivers/rtos-hal/hal/source/sensor/sgp30/test_sgp30_service.py`
- Modify: `nuttx/include/nuttx/sensors/sgp30.h`
- Modify: `vendor/allwinnertech/chips/r528/drivers/rtos-hal/hal/source/sensor/sgp30/sgp30.c`
- Modify: `vendor/allwinnertech/chips/r528/drivers/rtos-hal/hal/source/sensor/sgp30/sgp30_uorb.c`
- Modify: `vendor/allwinnertech/apps/env_housekeeper/env_housekeeper_core.h`
- Modify: `vendor/allwinnertech/apps/env_housekeeper/env_housekeeper_core.c`
- Modify: `vendor/allwinnertech/apps/luncher_mini/luncher_mini.c`
- Modify: `vendor/allwinnertech/apps/luncher_mini/tests/test_luncher_sgp30_dashboard.py`

**Interfaces:**
- Produces: `sgp30_service_get_snapshot()` and `sgp30_service_wait_next()` with paired values, sequences, timestamps, quality, error and flags.
- Produces: housekeeper `sgp30_quality`, `sgp30_usable`, `sgp30_age_ms`, `sgp30_last_error`, and diagnostic raw JSON fields.

- [ ] **Step 1: Write and run the failing SGP30 contract tests**

Assert 12000 us response delay, only the service thread invokes measurement, `CLOCK_MONOTONIC` absolute one-second cadence, paired sequence/timestamp, quality priority, stale-on-get, TVOC ppb-to-ppm publishing, TVOC/CO2eq SET baseline wire order, and no permanent UI number cache.

Run: `python3 vendor/allwinnertech/chips/r528/drivers/rtos-hal/hal/source/sensor/sgp30/test_sgp30_service.py`

Expected: failure on the one-second busy wait and duplicate measurement paths.

- [ ] **Step 2: Implement measurement timing and snapshot**

The R528 worker performs one measure per absolute one-second deadline and pushes both topics from one response. Each attempt updates attempt sequence/time/error; successful pairs update sample sequence/time/value. Getter copies under lock and recomputes stale against current monotonic time.

- [ ] **Step 3: Implement quality and recovery**

Apply priority IO_ERROR, STALE, WARMING_UP, SATURATED, VALID. Reset after three consecutive failures, no more often than once per 30 seconds, and continue on the absolute cadence. SET baseline serializes TVOC first and CO2eq second.

- [ ] **Step 4: Integrate housekeeper and UI**

Read the snapshot directly. Only VALID emits compatible numeric conclusion fields and `sgp30_usable=true`; other qualities emit status and optional raw fields. UI displays the quality state and never keeps an old number after snapshot expiry.

- [ ] **Step 5: Verify GREEN**

Run: `python3 vendor/allwinnertech/chips/r528/drivers/rtos-hal/hal/source/sensor/sgp30/test_sgp30_service.py`

Run: `python3 vendor/allwinnertech/apps/luncher_mini/tests/test_luncher_sgp30_dashboard.py`

Expected: both exit 0.

### Task 5: Agent Contract, Build, Package and Board Handoff

**Files:**
- Modify: `packages/ai_agent/src/tools/tool_registry.c`
- Modify: `packages/ai_agent/src/tools/skill_loader.c`
- Modify: `packages/ai_agent/skills/environment/SKILL.md`
- Modify: `task_plan.md`
- Modify: `findings.md`
- Modify: `progress.md`

**Interfaces:**
- Consumes: quality-aware housekeeper JSON, task-scoped LLM, resident audio and capture services.
- Produces: Agent prompts that use numeric thresholds only when `sgp30_usable=true`.

- [ ] **Step 1: Add the Agent contract regression and make it fail**

Assert tool descriptions and environment skill distinguish equivalent CO2 from real CO2, require `sgp30_usable`, and describe SATURATED as non-quantifiable.

- [ ] **Step 2: Update Agent descriptions and prompts**

Remove unconditional 1000 ppm / 600 ppb conclusions. Keep temperature, humidity, light, proximity, and LED decisions operational when SGP30 is unavailable.

- [ ] **Step 3: Run all source regressions**

Run: `for test in packages/ai_agent/tests/test_*.py; do python3 "$test" || exit 1; done`

Run: `python3 -m py_compile packages/ai_agent/tests/*.py`

- [ ] **Step 4: Build firmware**

Run: `./build.sh vendor/allwinnertech/boards/r528/r528s3-gemini-s1/configs/nsh_minidisplay -j8`

Expected: exit 0 and a newly generated `nuttx/vela.bin`.

- [ ] **Step 5: Pack and verify**

Run the existing R528 Gemini-S1 NAND `pack_img.sh` command recorded in `progress.md`. Verify `sha256sum nuttx/vela.bin vendor/allwinnertech/lichee/out/r528s3/gemini-s1_nand/image/nsh.fex` reports identical hashes and record final image path, size, timestamp and SHA256.

- [ ] **Step 6: Leave board-only acceptance explicit**

Provide commands for 10 `llm_test`, 10 `ask_llm`, three complete PTT cycles, one fast PTT cycle, and SGP30 cold-start/state checks. Do not mark speaker, microphone or sensor acceptance complete until the flashed board output is returned.
