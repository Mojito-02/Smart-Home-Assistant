/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum audio_output_state_e {
    AUDIO_OUTPUT_STOPPED = 0,
    AUDIO_OUTPUT_STARTING,
    AUDIO_OUTPUT_IDLE,
    AUDIO_OUTPUT_STARTING_PLAYBACK,
    AUDIO_OUTPUT_PLAYING,
    AUDIO_OUTPUT_SUSPENDING,
    AUDIO_OUTPUT_SUSPENDED,
    AUDIO_OUTPUT_UNHEALTHY,
};

struct audio_output_status_s {
    enum audio_output_state_e state;
    int service_pid;
    uint32_t service_generation;
    uint32_t suspended_by_generation;
    uint64_t request_id;
    int last_rc;
    char last_stage[24];
};

int audio_output_service_ensure_started(void);
uint64_t audio_output_next_request_id(void);
int audio_output_prepare_paths(uint64_t request_id,
    char* tmp_path, size_t tmp_size, char* pcm_path, size_t pcm_size);

/* Ownership of pcm_path transfers to this wrapper on every return path. */
int audio_output_submit(const char* pcm_path, uint64_t request_id,
    int start_timeout_ms);
int audio_output_suspend(uint32_t capture_generation, int timeout_ms);
int audio_output_resume(uint32_t capture_generation, int timeout_ms);
int audio_output_get_status(struct audio_output_status_s* status);
const char* audio_output_state_name(enum audio_output_state_e state);

#ifdef __cplusplus
}
#endif
