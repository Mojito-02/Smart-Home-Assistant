/* SPDX-License-Identifier: Apache-2.0 */

#include "tool_aircon.h"
#include "ir_scene_manager.h"

#include "cJSON.h"
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void copy_output(char *out, size_t size, const char *text)
{
    if (size == 0) return;
    strncpy(out, text ? text : "{}", size - 1);
    out[size - 1] = '\0';
}

int tool_aircon_list_scenes_execute(const char *input_json, char *output,
                                    size_t output_size)
{
    struct ir_scene_snapshot_s snapshot;
    cJSON *root;
    cJSON *scenes;
    char *json;
    (void)input_json;

    if (ir_scene_manager_get_snapshot(&snapshot) < 0) {
        copy_output(output, output_size,
                    "{\"tool\":\"aircon_list_scenes\",\"ok\":false,"
                    "\"error\":\"service_unavailable\"}");
        return -EIO;
    }
    root = cJSON_CreateObject();
    scenes = cJSON_CreateArray();
    if (!root || !scenes) {
        cJSON_Delete(root);
        cJSON_Delete(scenes);
        return -ENOMEM;
    }
    cJSON_AddStringToObject(root, "tool", "aircon_list_scenes");
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "default_on_id", snapshot.default_on_id);
    cJSON_AddNumberToObject(root, "auto_cool_id", snapshot.auto_cool_id);
    for (uint16_t i = 0; i < snapshot.scene_count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", snapshot.scenes[i].id);
        cJSON_AddStringToObject(item, "name", snapshot.scenes[i].name);
        cJSON_AddNumberToObject(item, "mode", snapshot.scenes[i].mode);
        cJSON_AddNumberToObject(item, "temperature_c", snapshot.scenes[i].temperature_c);
        cJSON_AddNumberToObject(item, "fan", snapshot.scenes[i].fan);
        cJSON_AddNumberToObject(item, "swing", snapshot.scenes[i].swing);
        cJSON_AddBoolToObject(item, "is_off", snapshot.scenes[i].is_off != 0);
        cJSON_AddItemToArray(scenes, item);
    }
    cJSON_AddItemToObject(root, "scenes", scenes);
    json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return -ENOMEM;
    copy_output(output, output_size, json);
    free(json);
    return 0;
}

/* Find a learned scene with the given mode. When require_temp is true, also
 * require temperature_c == target_c (used for COOL where the temperature
 * matters). For DRY/FAN the temperature is not meaningful, so require_temp is
 * false and the first non-off scene of that mode is returned.
 * Returns the scene id (>0) on success, or 0 if no matching scene exists.
 */

static uint32_t aircon_find_scene_by_mode(int mode, bool require_temp,
                                          int target_c)
{
    struct ir_scene_snapshot_s snapshot;
    uint16_t i;

    if (ir_scene_manager_get_snapshot(&snapshot) < 0) {
        return 0;
    }

    for (i = 0; i < snapshot.scene_count; i++) {
        if (snapshot.scenes[i].mode == (uint8_t)mode &&
            snapshot.scenes[i].is_off == 0 &&
            (!require_temp ||
             snapshot.scenes[i].temperature_c == (int8_t)target_c)) {
            return snapshot.scenes[i].id;
        }
    }

    return 0;
}

/* Look up the metadata of the scene that was actually sent, so the agent can
 * describe it ("制冷 26度"). Returns true and fills mode/temp/is_off on hit.
 */

static bool aircon_lookup_scene(uint32_t scene_id, int *mode, int *temp_c,
                                bool *is_off)
{
    struct ir_scene_snapshot_s snapshot;
    uint16_t i;

    if (scene_id == 0 || ir_scene_manager_get_snapshot(&snapshot) < 0) {
        return false;
    }

    for (i = 0; i < snapshot.scene_count; i++) {
        if (snapshot.scenes[i].id == scene_id) {
            *mode = snapshot.scenes[i].mode;
            *temp_c = snapshot.scenes[i].temperature_c;
            *is_off = snapshot.scenes[i].is_off != 0;
            return true;
        }
    }

    return false;
}

int tool_aircon_control_execute(const char *input_json, char *output,
                                size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json ? input_json : "{}");
    cJSON *action;
    cJSON *scene;
    cJSON *temp_item;
    enum ir_scene_selector_e selector = IR_SCENE_BY_ID;
    uint32_t scene_id = 0;
    struct ir_scene_send_result_s result = {0};
    int rc;
    char json[256];

    if (!root) {
        copy_output(output, output_size,
                    "{\"tool\":\"aircon_control\",\"ok\":false,"
                    "\"error\":\"invalid_json\"}");
        return -EINVAL;
    }
    action = cJSON_GetObjectItem(root, "action");
    scene = cJSON_GetObjectItem(root, "scene_id");
    if (cJSON_IsNumber(scene) && scene->valuedouble > 0)
        scene_id = (uint32_t)scene->valuedouble;
    if (!cJSON_IsString(action) || !action->valuestring) {
        cJSON_Delete(root);
        return -EINVAL;
    }
    if (strcmp(action->valuestring, "open") == 0) selector = IR_SCENE_DEFAULT_ON;
    else if (strcmp(action->valuestring, "close") == 0) selector = IR_SCENE_OFF;
    else if (strcmp(action->valuestring, "auto_cool") == 0) selector = IR_SCENE_AUTO_COOL;
    else if (strcmp(action->valuestring, "send") == 0 && scene_id) selector = IR_SCENE_BY_ID;
    else if (strcmp(action->valuestring, "set_temp") == 0) {
        /* Route A: pick the learned COOL scene tagged with this temperature. */
        temp_item = cJSON_GetObjectItem(root, "temperature");
        if (!cJSON_IsNumber(temp_item)) {
            cJSON_Delete(root);
            return -EINVAL;
        }
        scene_id = aircon_find_scene_by_mode(IR_SCENE_MODE_COOL, true,
                                             (int)temp_item->valuedouble);
        if (scene_id == 0) {
            snprintf(json, sizeof(json),
                     "{\"tool\":\"aircon_control\",\"ok\":false,"
                     "\"error\":\"no_scene_for_temp\",\"temperature\":%d}",
                     (int)temp_item->valuedouble);
            copy_output(output, output_size, json);
            cJSON_Delete(root);
            return -ENOENT;
        }
        selector = IR_SCENE_BY_ID;
    }
    else if (strcmp(action->valuestring, "dry") == 0 ||
             strcmp(action->valuestring, "fan") == 0) {
        /* Route A for modes: pick the learned DRY or FAN scene (temperature
         * is not meaningful for these modes).
         */
        int mode = strcmp(action->valuestring, "dry") == 0
                       ? IR_SCENE_MODE_DRY : IR_SCENE_MODE_FAN;
        scene_id = aircon_find_scene_by_mode(mode, false, 0);
        if (scene_id == 0) {
            snprintf(json, sizeof(json),
                     "{\"tool\":\"aircon_control\",\"ok\":false,"
                     "\"error\":\"no_scene_for_mode\",\"mode\":\"%s\"}",
                     action->valuestring);
            copy_output(output, output_size, json);
            cJSON_Delete(root);
            return -ENOENT;
        }
        selector = IR_SCENE_BY_ID;
    }
    else {
        cJSON_Delete(root);
        return -EINVAL;
    }
    cJSON_Delete(root);
    rc = ir_scene_manager_send(selector, selector == IR_SCENE_BY_ID ? scene_id : 0,
                               &result);
    if (rc == 0 && result.sent) {
        int mode = -1;
        int temp_c = 0;
        bool is_off = false;
        bool have = aircon_lookup_scene(result.scene_id, &mode, &temp_c,
                                        &is_off);
        snprintf(json, sizeof(json),
                 "{\"tool\":\"aircon_control\",\"ok\":true,\"sent\":true,"
                 "\"scene_id\":%lu,\"rc\":%d,\"mode\":%d,"
                 "\"temperature_c\":%d,\"is_off\":%s}",
                 (unsigned long)result.scene_id, rc,
                 have ? mode : -1, have ? temp_c : 0,
                 (have && is_off) ? "true" : "false");
    } else {
        snprintf(json, sizeof(json),
                 "{\"tool\":\"aircon_control\",\"ok\":false,\"sent\":false,"
                 "\"scene_id\":%lu,\"rc\":%d}",
                 (unsigned long)result.scene_id, rc);
    }
    copy_output(output, output_size, json);
    return rc == 0 && result.sent ? 0 : -EIO;
}
