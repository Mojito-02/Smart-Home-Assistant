/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

#include "tools/tool_env_housekeeper.h"

#include "agent_compat.h"
#include "env_housekeeper_core.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#define TOOL_ENV_HOUSEKEEPER_DIAG_JSON_SIZE 1024

static void tool_copy_json(char *output, size_t output_size, const char *json)
{
    if (output_size == 0) {
        return;
    }

    strncpy(output, json, output_size - 1);
    output[output_size - 1] = '\0';
}

int tool_read_shtc3_execute(const char *input_json, char *output,
                            size_t output_size)
{
#ifdef CONFIG_ENV_HOUSEKEEPER
    struct env_shtc3_sample_s sample;
    char json[256];
    int ret;

    (void)input_json;

    ret = env_housekeeper_read_shtc3(&sample);
    env_housekeeper_format_shtc3_json(&sample, ret, json, sizeof(json));
    tool_copy_json(output, output_size, json);
    return ret == OK ? OK : ERROR;
#else
    (void)input_json;
    tool_copy_json(output, output_size,
                   "{\"tool\":\"read_shtc3\",\"ok\":false,"
                   "\"ret\":-38,\"error\":\"env_housekeeper_disabled\"}");
    return ERROR;
#endif
}

int tool_read_ltr553_execute(const char *input_json, char *output,
                             size_t output_size)
{
#ifdef CONFIG_ENV_HOUSEKEEPER
    struct env_ltr553_sample_s sample;
    char json[256];
    int ret;

    (void)input_json;

    ret = env_housekeeper_read_ltr553(&sample);
    env_housekeeper_format_ltr553_json(&sample, ret, json, sizeof(json));
    tool_copy_json(output, output_size, json);
    return ret == OK ? OK : ERROR;
#else
    (void)input_json;
    tool_copy_json(output, output_size,
                   "{\"tool\":\"read_ltr553\",\"ok\":false,"
                   "\"ret\":-38,\"error\":\"env_housekeeper_disabled\"}");
    return ERROR;
#endif
}

int tool_read_sgp30_execute(const char *input_json, char *output,
                            size_t output_size)
{
#ifdef CONFIG_ENV_HOUSEKEEPER
    struct env_sgp30_sample_s sample;
    char json[256];
    int ret;

    (void)input_json;

    ret = env_housekeeper_read_sgp30(&sample);
    env_housekeeper_format_sgp30_json(&sample, ret, json, sizeof(json));
    tool_copy_json(output, output_size, json);
    return ret == OK ? OK : ERROR;
#else
    (void)input_json;
    tool_copy_json(output, output_size,
                   "{\"tool\":\"read_sgp30\",\"ok\":false,"
                   "\"ret\":-38,\"error\":\"env_housekeeper_disabled\"}");
    return ERROR;
#endif
}

int tool_set_rgb_led_execute(const char *input_json, char *output,
                             size_t output_size)
{
#ifdef CONFIG_ENV_HOUSEKEEPER
    const char *color_text = NULL;
    uint32_t color;
    bool ok;
    char json[160];
    int ret;

    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    if (root) {
        cJSON *item = cJSON_GetObjectItem(root, "color");
        if (cJSON_IsString(item) && item->valuestring) {
            color_text = item->valuestring;
        }
    }

    if (!color_text) {
        tool_copy_json(output, output_size,
                       "{\"tool\":\"set_rgb_led\",\"ok\":false,"
                       "\"ret\":-22,\"error\":\"missing_color\"}");
        cJSON_Delete(root);
        return ERROR;
    }

    color = env_housekeeper_parse_color(color_text, &ok);
    if (!ok) {
        tool_copy_json(output, output_size,
                       "{\"tool\":\"set_rgb_led\",\"ok\":false,"
                       "\"ret\":-22,\"error\":\"invalid_color\"}");
        cJSON_Delete(root);
        return ERROR;
    }

    ret = env_housekeeper_set_rgb(color);
    env_housekeeper_format_set_rgb_json(color, ret, json, sizeof(json));
    tool_copy_json(output, output_size, json);
    cJSON_Delete(root);
    return ret == OK ? OK : ERROR;
#else
    (void)input_json;
    tool_copy_json(output, output_size,
                   "{\"tool\":\"set_rgb_led\",\"ok\":false,"
                   "\"ret\":-38,\"error\":\"env_housekeeper_disabled\"}");
    return ERROR;
#endif
}

int tool_diagnose_environment_execute(const char *input_json, char *output,
                                      size_t output_size)
{
#ifdef CONFIG_ENV_HOUSEKEEPER
    struct env_diagnosis_s *diag;
    char *json;
    bool auto_led = false;
    int ret;

    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    if (root) {
        cJSON *item = cJSON_GetObjectItem(root, "auto_led");
        if (cJSON_IsBool(item)) {
            auto_led = cJSON_IsTrue(item);
        }
        cJSON_Delete(root);
    }

    diag = calloc(1, sizeof(*diag));
    json = malloc(TOOL_ENV_HOUSEKEEPER_DIAG_JSON_SIZE);
    if (!diag || !json) {
        free(json);
        free(diag);
        tool_copy_json(output, output_size,
                       "{\"tool\":\"diagnose_environment\",\"ok\":false,"
                       "\"ret\":-12,\"error\":\"oom\"}");
        return ERROR;
    }

    ret = env_housekeeper_diagnose(auto_led, diag);
    env_housekeeper_format_diagnosis_json(
        diag, json, TOOL_ENV_HOUSEKEEPER_DIAG_JSON_SIZE);
    tool_copy_json(output, output_size, json);
    free(json);
    free(diag);
    return ret == OK ? OK : ERROR;
#else
    (void)input_json;
    tool_copy_json(output, output_size,
                   "{\"tool\":\"diagnose_environment\",\"ok\":false,"
                   "\"ret\":-38,\"error\":\"env_housekeeper_disabled\"}");
    return ERROR;
#endif
}
