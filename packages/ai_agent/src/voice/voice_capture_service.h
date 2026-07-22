/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum voice_capture_service_state_e {
    VOICE_CAPTURE_STOPPED = 0,
    VOICE_CAPTURE_STARTING,
    VOICE_CAPTURE_IDLE,
    VOICE_CAPTURE_RECORDING,
    VOICE_CAPTURE_STOPPING,
    VOICE_CAPTURE_RECOGNIZING,
    VOICE_CAPTURE_ERROR,
    VOICE_CAPTURE_UNHEALTHY,
};

struct voice_capture_service_status_s {
    enum voice_capture_service_state_e state;
    int service_pid;
    uint32_t service_generation;
    uint64_t request_id;
    int last_rc;
    char last_stage[24];
};

int voice_capture_service_ensure_started(void);
int voice_capture_service_start(int timeout_ms);
int voice_capture_service_stop_with_text(char* text, size_t text_size,
    int timeout_ms);
int voice_capture_service_get_status(
    struct voice_capture_service_status_s* status);
const char* voice_capture_service_state_name(
    enum voice_capture_service_state_e state);

#ifdef __cplusplus
}
#endif
