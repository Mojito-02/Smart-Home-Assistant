/* SPDX-License-Identifier: Apache-2.0 */
#ifndef AI_AGENT_TOOL_AIRCON_H
#define AI_AGENT_TOOL_AIRCON_H

#include <stddef.h>

int tool_aircon_list_scenes_execute(const char *input_json, char *output,
                                    size_t output_size);
int tool_aircon_control_execute(const char *input_json, char *output,
                                size_t output_size);

#endif
