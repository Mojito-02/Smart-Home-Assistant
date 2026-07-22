/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VENDOR_ALLWINNERTECH_IR_SCENE_MANAGER_H
#define VENDOR_ALLWINNERTECH_IR_SCENE_MANAGER_H

#include <stdbool.h>
#include <stdint.h>

#define IR_SCENE_IPC_VERSION 1
#define IR_SCENE_MAX_SCENES 12
#define IR_SCENE_MAX_EVENTS 510
#define IR_SCENE_NAME_SIZE 32

enum ir_scene_mode_e {
  IR_SCENE_MODE_OFF = 0,
  IR_SCENE_MODE_AUTO = 1,
  IR_SCENE_MODE_COOL = 2,
  IR_SCENE_MODE_DRY = 3,
  IR_SCENE_MODE_FAN = 4,
  IR_SCENE_MODE_HEAT = 5,
};

enum ir_scene_fan_e {
  IR_SCENE_FAN_AUTO = 0,
  IR_SCENE_FAN_LOW = 1,
  IR_SCENE_FAN_MEDIUM = 2,
  IR_SCENE_FAN_HIGH = 3,
};

enum ir_scene_swing_e {
  IR_SCENE_SWING_OFF = 0,
  IR_SCENE_SWING_VERTICAL = 1,
  IR_SCENE_SWING_HORIZONTAL = 2,
  IR_SCENE_SWING_BOTH = 3,
};

enum ir_scene_selector_e {
  IR_SCENE_BY_ID = 1,
  IR_SCENE_DEFAULT_ON = 2,
  IR_SCENE_OFF = 3,
  IR_SCENE_AUTO_COOL = 4,
};

enum ir_scene_storage_state_e {
  IR_SCENE_STORAGE_OK = 0,
  IR_SCENE_STORAGE_FIRST_BOOT = 1,
  IR_SCENE_STORAGE_CORRUPT = 2,
  IR_SCENE_STORAGE_INCOMPATIBLE = 3,
  IR_SCENE_STORAGE_SPLIT_BRAIN = 4,
};

enum ir_scene_service_state_e {
  IR_SCENE_SERVICE_IDLE = 0,
  IR_SCENE_SERVICE_LEARNING = 1,
  IR_SCENE_SERVICE_SENDING = 2,
  IR_SCENE_SERVICE_ERROR = 3,
};

struct ir_scene_metadata_s {
  uint32_t id;
  int8_t temperature_c;
  uint8_t mode;
  uint8_t fan;
  uint8_t swing;
  uint8_t anti_direct_blow;
  uint8_t is_off;
  uint8_t reserved;
  uint16_t event_count;
  uint32_t total_us;
  uint32_t carrier_hz;
  uint8_t duty_percent;
  char name[IR_SCENE_NAME_SIZE];
};

struct ir_scene_snapshot_s {
  uint16_t version;
  uint16_t scene_count;
  uint32_t service_generation;
  uint64_t catalog_generation;
  uint32_t default_on_id;
  uint32_t auto_cool_id;
  uint32_t last_sent_id;
  int32_t device_rc;
  int32_t storage_rc;
  int32_t last_operation_rc;
  uint8_t state;
  uint8_t storage_state;
  uint8_t learning;
  uint8_t device_ready;
  struct ir_scene_metadata_s scenes[IR_SCENE_MAX_SCENES];
};

struct ir_scene_send_result_s {
  uint32_t scene_id;
  uint8_t sent;
  uint8_t reserved[3];
  int32_t device_rc;
};

int ir_scene_manager_ensure_started(void);
int ir_scene_manager_get_snapshot(struct ir_scene_snapshot_s *snapshot);
int ir_scene_manager_learn_begin(const struct ir_scene_metadata_s *metadata);
int ir_scene_manager_learn_cancel(void);
int ir_scene_manager_send(enum ir_scene_selector_e selector, uint32_t scene_id,
                          struct ir_scene_send_result_s *result);
int ir_scene_manager_set_default(uint32_t scene_id);
int ir_scene_manager_set_auto_cooling(uint32_t scene_id);
int ir_scene_manager_delete_scene(uint32_t scene_id);

#endif
