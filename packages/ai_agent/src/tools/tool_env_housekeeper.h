/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int tool_read_shtc3_execute(const char *input_json, char *output,
                            size_t output_size);
int tool_read_ltr553_execute(const char *input_json, char *output,
                             size_t output_size);
int tool_read_sgp30_execute(const char *input_json, char *output,
                            size_t output_size);
int tool_set_rgb_led_execute(const char *input_json, char *output,
                             size_t output_size);
int tool_diagnose_environment_execute(const char *input_json, char *output,
                                      size_t output_size);

#ifdef __cplusplus
}
#endif
