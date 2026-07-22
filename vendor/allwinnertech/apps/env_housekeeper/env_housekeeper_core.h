/****************************************************************************
 * vendor/allwinnertech/apps/env_housekeeper/env_housekeeper_core.h
 *
 * Licensed under the Apache License, Version 2.0.
 *
 ****************************************************************************/

#ifndef __VENDOR_ALLWINNERTECH_APPS_ENV_HOUSEKEEPER_CORE_H
#define __VENDOR_ALLWINNERTECH_APPS_ENV_HOUSEKEEPER_CORE_H

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <nuttx/sensors/sgp30.h>

#include <sensor/humi.h>
#include <sensor/light.h>
#include <sensor/prox.h>
#include <sensor/temp.h>
#include <sensor/co2.h>
#include <sensor/tvoc.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define ENV_HOUSEKEEPER_COLOR_OFF          0x000000
#define ENV_HOUSEKEEPER_COLOR_BLUE         0x0000ff
#define ENV_HOUSEKEEPER_COLOR_GREEN        0x00ff00
#define ENV_HOUSEKEEPER_COLOR_YELLOW       0xffff00
#define ENV_HOUSEKEEPER_COLOR_RED          0xff0000
#define ENV_HOUSEKEEPER_COLOR_WHITE_DIM    0x606060
#define ENV_HOUSEKEEPER_COLOR_WHITE_MEDIUM 0xb0b0b0
#define ENV_HOUSEKEEPER_COLOR_WHITE        0xffffff

/****************************************************************************
 * Public Types
 ****************************************************************************/

struct env_shtc3_sample_s
{
  struct sensor_temp temp;
  struct sensor_humi humi;
  bool has_temp;
  bool has_humi;
};

struct env_ltr553_sample_s
{
  struct sensor_light light;
  struct sensor_prox prox;
  bool has_light;
  bool has_prox;
};

struct env_sgp30_sample_s
{
  struct sensor_co2 co2;
  struct sensor_tvoc tvoc;
  enum sgp30_quality_e quality;
  uint64_t update_sequence;
  uint64_t sample_sequence;
  uint64_t age_ms;
  int last_error;
  bool has_co2;
  bool has_tvoc;
  bool has_sample;
};

struct env_sample_s
{
  struct env_shtc3_sample_s shtc3;
  struct env_ltr553_sample_s ltr553;
  struct env_sgp30_sample_s sgp30;
};

struct env_diagnosis_s
{
  struct env_sample_s sample;
  int shtc3_ret;
  int ltr553_ret;
  int sgp30_ret;
  int led_ret;
  uint32_t recommended_color;
  bool auto_led;
  bool led_master_enabled;
  bool red_alert_enabled;
  uint8_t white_brightness_scale;
};

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

uint32_t env_housekeeper_parse_color(const char *arg, bool *ok);
const char *env_housekeeper_color_name(uint32_t color);
const char *env_housekeeper_light_level(float lux);
const char *env_housekeeper_comfort_level(float temp, float humidity);
bool env_housekeeper_proximity_near(float proximity);
bool env_housekeeper_red_alert_enabled(void);
void env_housekeeper_set_red_alert_enabled(bool enabled);
bool env_housekeeper_led_master_enabled(void);
void env_housekeeper_set_led_master_enabled(bool enabled);
uint8_t env_housekeeper_white_brightness_scale(void);
void env_housekeeper_set_white_brightness_scale(uint8_t percent);
bool env_housekeeper_sgp30_usable(
    const struct env_sgp30_sample_s *sample);
const char *env_housekeeper_sgp30_quality_name(
    enum sgp30_quality_e quality);
uint32_t env_housekeeper_lux_to_white(float lux);
uint32_t env_housekeeper_recommended_color(const struct env_sample_s *sample);

int env_housekeeper_read_shtc3(struct env_shtc3_sample_s *sample);
int env_housekeeper_read_shtc3_timeout(struct env_shtc3_sample_s *sample,
                                       int timeout_ms);
int env_housekeeper_read_ltr553(struct env_ltr553_sample_s *sample);
int env_housekeeper_read_ltr553_timeout(struct env_ltr553_sample_s *sample,
                                        int timeout_ms);
int env_housekeeper_read_sgp30(struct env_sgp30_sample_s *sample);
int env_housekeeper_read_sgp30_timeout(struct env_sgp30_sample_s *sample,
                                       int timeout_ms);
int env_housekeeper_set_rgb(uint32_t color);

int env_housekeeper_diagnose(bool auto_led, struct env_diagnosis_s *diag);
int env_housekeeper_diagnose_timeout(bool auto_led, int timeout_ms,
                                     struct env_diagnosis_s *diag);

int env_housekeeper_format_shtc3_json(const struct env_shtc3_sample_s *sample,
                                      int ret, char *buf, size_t buflen);
int env_housekeeper_format_ltr553_json(
    const struct env_ltr553_sample_s *sample, int ret, char *buf,
    size_t buflen);
int env_housekeeper_format_sgp30_json(
    const struct env_sgp30_sample_s *sample, int ret, char *buf,
    size_t buflen);
int env_housekeeper_format_set_rgb_json(uint32_t color, int ret, char *buf,
                                        size_t buflen);
int env_housekeeper_format_diagnosis_json(
    const struct env_diagnosis_s *diag, char *buf, size_t buflen);

#endif /* __VENDOR_ALLWINNERTECH_APPS_ENV_HOUSEKEEPER_CORE_H */
