/****************************************************************************
 * vendor/allwinnertech/apps/env_housekeeper/env_housekeeper_core.c
 *
 * Licensed under the Apache License, Version 2.0.
 *
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include "env_housekeeper_core.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <uORB/uORB.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#ifndef CONFIG_ENV_HOUSEKEEPER_POLL_TIMEOUT
#  define CONFIG_ENV_HOUSEKEEPER_POLL_TIMEOUT 2000
#endif

#ifndef CONFIG_ENV_HOUSEKEEPER_DARK_LUX
#  define CONFIG_ENV_HOUSEKEEPER_DARK_LUX 80
#endif

#ifndef CONFIG_ENV_HOUSEKEEPER_NEAR_PROX_CM
#  define CONFIG_ENV_HOUSEKEEPER_NEAR_PROX_CM 10
#endif

#ifndef CONFIG_ENV_HOUSEKEEPER_HOT_TEMP
#  define CONFIG_ENV_HOUSEKEEPER_HOT_TEMP 30
#endif

#ifndef CONFIG_ENV_HOUSEKEEPER_DRY_HUMIDITY
#  define CONFIG_ENV_HOUSEKEEPER_DRY_HUMIDITY 35
#endif

#define ENV_RGB_LED_DEV "/dev/leds0"
#define ENV_SHTC3_TEMP_DEV "/dev/uorb/sensor_ambient_temp0"
#define ENV_SHTC3_HUMI_DEV "/dev/uorb/sensor_humi0"
#define ENV_LTR553_LIGHT_DEV "/dev/uorb/sensor_light0"
#define ENV_LTR553_PROX_DEV "/dev/uorb/sensor_prox0"

/* Runtime permission gate. It intentionally defaults to enabled after boot. */
static atomic_bool g_red_alert_enabled = ATOMIC_VAR_INIT(true);
static atomic_bool g_led_master_enabled = ATOMIC_VAR_INIT(true);
static atomic_int g_white_brightness_scale = ATOMIC_VAR_INIT(100);

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static int env_snappend(char *buf, size_t buflen, int *offset,
                        const char *fmt, ...)
{
  va_list ap;
  int ret;

  if (buflen == 0 || *offset < 0)
    {
      return -EINVAL;
    }

  if ((size_t)*offset >= buflen)
    {
      return -ENOSPC;
    }

  va_start(ap, fmt);
  ret = vsnprintf(buf + *offset, buflen - *offset, fmt, ap);
  va_end(ap);
  if (ret < 0)
    {
      *offset = ret;
      return ret;
    }

  if ((size_t)ret >= buflen - *offset)
    {
      *offset = buflen - 1;
      return -ENOSPC;
    }

  *offset += ret;
  return OK;
}

static int env_read_sensor_dev(const char *path, void *data, size_t len)
{
  ssize_t nread;
  int fd;
  int ret;

  fd = open(path, O_RDONLY | O_NONBLOCK);
  if (fd < 0)
    {
      return -errno;
    }

  nread = read(fd, data, len);
  if (nread < 0)
    {
      ret = -errno;
    }
  else if ((size_t)nread != len)
    {
      ret = -EIO;
    }
  else
    {
      ret = OK;
    }

  close(fd);
  return ret;
}

static int env_poll_ltr553(struct env_ltr553_sample_s *sample,
                           int timeout_ms)
{
  const struct orb_metadata *light_meta = ORB_ID(sensor_light);
  const struct orb_metadata *prox_meta = ORB_ID(sensor_prox);
  struct pollfd fds[2];
  int elapsed_ms = 0;
  int light_fd;
  int prox_fd;
  int ret = -ETIMEDOUT;

  light_fd = orb_subscribe_multi(light_meta, 0);
  if (light_fd < 0)
    {
      return light_fd;
    }

  prox_fd = orb_subscribe_multi(prox_meta, 0);
  if (prox_fd < 0)
    {
      orb_unsubscribe(light_fd);
      return prox_fd;
    }

  while (elapsed_ms < timeout_ms && (!sample->has_light ||
         !sample->has_prox))
    {
      int wait_ms = timeout_ms - elapsed_ms;

      if (wait_ms > 500)
        {
          wait_ms = 500;
        }

      memset(fds, 0, sizeof(fds));
      fds[0].fd = light_fd;
      fds[0].events = POLLIN;
      fds[1].fd = prox_fd;
      fds[1].events = POLLIN;

      ret = poll(fds, 2, wait_ms);
      if (ret < 0)
        {
          ret = -errno;
          break;
        }
      else if (ret == 0)
        {
          elapsed_ms += wait_ms;
          continue;
        }

      if (fds[0].revents & POLLIN)
        {
          ret = orb_copy(light_meta, light_fd, &sample->light);
          if (ret < 0)
            {
              break;
            }

          sample->has_light = true;
        }

      if (fds[1].revents & POLLIN)
        {
          ret = orb_copy(prox_meta, prox_fd, &sample->prox);
          if (ret < 0)
            {
              break;
            }

          sample->has_prox = true;
        }
    }

  orb_unsubscribe(light_fd);
  orb_unsubscribe(prox_fd);

  if (sample->has_light && sample->has_prox)
    {
      return OK;
    }

  return ret < 0 ? ret : -ETIMEDOUT;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

uint32_t env_housekeeper_parse_color(const char *arg, bool *ok)
{
  char *endptr = NULL;
  unsigned long color;

  *ok = true;

  if (strcmp(arg, "off") == 0)
    {
      return ENV_HOUSEKEEPER_COLOR_OFF;
    }
  else if (strcmp(arg, "red") == 0)
    {
      return ENV_HOUSEKEEPER_COLOR_RED;
    }
  else if (strcmp(arg, "green") == 0)
    {
      return ENV_HOUSEKEEPER_COLOR_GREEN;
    }
  else if (strcmp(arg, "blue") == 0)
    {
      return ENV_HOUSEKEEPER_COLOR_BLUE;
    }
  else if (strcmp(arg, "yellow") == 0)
    {
      return ENV_HOUSEKEEPER_COLOR_YELLOW;
    }
  else if (strcmp(arg, "white") == 0)
    {
      return ENV_HOUSEKEEPER_COLOR_WHITE;
    }

  color = strtoul(arg, &endptr, 0);
  if (endptr == arg || *endptr != '\0' || color > 0xffffff)
    {
      *ok = false;
      return ENV_HOUSEKEEPER_COLOR_OFF;
    }

  return (uint32_t)color;
}

const char *env_housekeeper_color_name(uint32_t color)
{
  switch (color)
    {
      case ENV_HOUSEKEEPER_COLOR_OFF:
        return "off";
      case ENV_HOUSEKEEPER_COLOR_BLUE:
        return "blue";
      case ENV_HOUSEKEEPER_COLOR_GREEN:
        return "green";
      case ENV_HOUSEKEEPER_COLOR_YELLOW:
        return "yellow";
      case ENV_HOUSEKEEPER_COLOR_RED:
        return "red";
      case ENV_HOUSEKEEPER_COLOR_WHITE_DIM:
        return "white_dim";
      case ENV_HOUSEKEEPER_COLOR_WHITE_MEDIUM:
        return "white_medium";
      case ENV_HOUSEKEEPER_COLOR_WHITE:
        return "white";
      default:
        return "custom";
    }
}

const char *env_housekeeper_light_level(float lux)
{
  if (lux < CONFIG_ENV_HOUSEKEEPER_DARK_LUX)
    {
      return "dark";
    }
  else if (lux < 300.0f)
    {
      return "dim";
    }

  return "bright";
}

const char *env_housekeeper_comfort_level(float temp, float humidity)
{
  if (temp >= CONFIG_ENV_HOUSEKEEPER_HOT_TEMP)
    {
      return "hot";
    }
  else if (humidity <= CONFIG_ENV_HOUSEKEEPER_DRY_HUMIDITY)
    {
      return "dry";
    }

  return "comfortable";
}

bool env_housekeeper_proximity_near(float proximity)
{
  return proximity >= 0.0f &&
         proximity <= (float)CONFIG_ENV_HOUSEKEEPER_NEAR_PROX_CM;
}

bool env_housekeeper_red_alert_enabled(void)
{
  return atomic_load(&g_red_alert_enabled);
}

void env_housekeeper_set_red_alert_enabled(bool enabled)
{
  atomic_store(&g_red_alert_enabled, enabled);
}

bool env_housekeeper_led_master_enabled(void)
{
  return atomic_load(&g_led_master_enabled);
}

void env_housekeeper_set_led_master_enabled(bool enabled)
{
  atomic_store(&g_led_master_enabled, enabled);
}

uint8_t env_housekeeper_white_brightness_scale(void)
{
  return (uint8_t)atomic_load(&g_white_brightness_scale);
}

void env_housekeeper_set_white_brightness_scale(uint8_t percent)
{
  atomic_store(&g_white_brightness_scale, percent > 100 ? 100 : percent);
}

static uint32_t env_housekeeper_scale_white(uint32_t color)
{
  uint32_t channel = color & 0xff;
  uint32_t scaled =
      (channel * env_housekeeper_white_brightness_scale() + 50) / 100;

  return (scaled << 16) | (scaled << 8) | scaled;
}

bool env_housekeeper_sgp30_usable(
    const struct env_sgp30_sample_s *sample)
{
  return sample != NULL && sample->has_sample &&
         sample->quality == SGP30_QUALITY_VALID;
}

const char *env_housekeeper_sgp30_quality_name(
    enum sgp30_quality_e quality)
{
  switch (quality)
    {
      case SGP30_QUALITY_WARMING_UP:
        return "WARMING_UP";
      case SGP30_QUALITY_VALID:
        return "VALID";
      case SGP30_QUALITY_SATURATED:
        return "SATURATED";
      case SGP30_QUALITY_STALE:
        return "STALE";
      case SGP30_QUALITY_IO_ERROR:
        return "IO_ERROR";
      default:
        return "IO_ERROR";
    }
}

uint32_t env_housekeeper_lux_to_white(float lux)
{
  if (lux > 200.0f)
    {
      return ENV_HOUSEKEEPER_COLOR_OFF;
    }
  else if (lux > 80.0f)
    {
      return ENV_HOUSEKEEPER_COLOR_WHITE_DIM;
    }
  else if (lux > 30.0f)
    {
      return ENV_HOUSEKEEPER_COLOR_WHITE_MEDIUM;
    }

  return ENV_HOUSEKEEPER_COLOR_WHITE;
}

uint32_t env_housekeeper_recommended_color(const struct env_sample_s *sample)
{
  bool near;

  if (!env_housekeeper_led_master_enabled())
    {
      return ENV_HOUSEKEEPER_COLOR_OFF;
    }

  near = env_housekeeper_red_alert_enabled() &&
              sample->ltr553.has_prox &&
              env_housekeeper_proximity_near(sample->ltr553.prox.proximity);

  if (near)
    {
      return ENV_HOUSEKEEPER_COLOR_RED;
    }

  if (sample->ltr553.has_light)
    {
      return env_housekeeper_scale_white(
          env_housekeeper_lux_to_white(sample->ltr553.light.light));
    }

  return ENV_HOUSEKEEPER_COLOR_OFF;
}

int env_housekeeper_read_shtc3_timeout(struct env_shtc3_sample_s *sample,
                                       int timeout_ms)
{
  int temp_ret;
  int humi_ret;

  (void)timeout_ms;
  memset(sample, 0, sizeof(*sample));

  temp_ret = env_read_sensor_dev(ENV_SHTC3_TEMP_DEV, &sample->temp,
                                 sizeof(sample->temp));
  if (temp_ret == OK)
    {
      sample->has_temp = true;
    }

  humi_ret = env_read_sensor_dev(ENV_SHTC3_HUMI_DEV, &sample->humi,
                                 sizeof(sample->humi));
  if (humi_ret == OK)
    {
      sample->has_humi = true;
    }

  if (sample->has_temp && sample->has_humi)
    {
      return OK;
    }

  if (sample->has_temp)
    {
      return humi_ret < 0 ? humi_ret : -EIO;
    }

  if (sample->has_humi)
    {
      return temp_ret < 0 ? temp_ret : -EIO;
    }

  return temp_ret < 0 ? temp_ret : humi_ret;
}

int env_housekeeper_read_shtc3(struct env_shtc3_sample_s *sample)
{
  return env_housekeeper_read_shtc3_timeout(
      sample, CONFIG_ENV_HOUSEKEEPER_POLL_TIMEOUT);
}

int env_housekeeper_read_ltr553_timeout(struct env_ltr553_sample_s *sample,
                                        int timeout_ms)
{
  int light_ret;
  int prox_ret;
  int poll_ret;

  memset(sample, 0, sizeof(*sample));

  poll_ret = env_poll_ltr553(sample, timeout_ms);
  if (poll_ret == OK)
    {
      return OK;
    }

  light_ret = sample->has_light ? OK :
      env_read_sensor_dev(ENV_LTR553_LIGHT_DEV, &sample->light,
                          sizeof(sample->light));
  if (light_ret == OK && !sample->has_light)
    {
      sample->has_light = true;
    }

  prox_ret = sample->has_prox ? OK :
      env_read_sensor_dev(ENV_LTR553_PROX_DEV, &sample->prox,
                          sizeof(sample->prox));
  if (prox_ret == OK && !sample->has_prox)
    {
      sample->has_prox = true;
    }

  if (sample->has_light && sample->has_prox)
    {
      return OK;
    }

  if (sample->has_light)
    {
      return prox_ret < 0 ? prox_ret : -EIO;
    }

  if (sample->has_prox)
    {
      return light_ret < 0 ? light_ret : -EIO;
    }

  return light_ret < 0 ? light_ret : prox_ret;
}

int env_housekeeper_read_ltr553(struct env_ltr553_sample_s *sample)
{
  return env_housekeeper_read_ltr553_timeout(
      sample, CONFIG_ENV_HOUSEKEEPER_POLL_TIMEOUT);
}

int env_housekeeper_read_sgp30_timeout(struct env_sgp30_sample_s *sample,
                                       int timeout_ms)
{
#ifdef CONFIG_SENSORS_SGP30_UORB
  struct sgp30_snapshot_s snapshot;
  uint64_t now_us;
  int ret;

  (void)timeout_ms;
  memset(sample, 0, sizeof(*sample));
  ret = sgp30_service_get_snapshot(&snapshot);
  if (ret < 0)
    {
      sample->quality = SGP30_QUALITY_IO_ERROR;
      sample->last_error = ret;
      return ret;
    }

  sample->quality = snapshot.quality;
  sample->update_sequence = snapshot.update_sequence;
  sample->sample_sequence = snapshot.sample_sequence;
  sample->last_error = snapshot.last_error;
  sample->has_sample = snapshot.has_sample;

  now_us = orb_absolute_time();
  if (snapshot.has_sample && now_us >= snapshot.sample_timestamp_us)
    {
      sample->age_ms = (now_us - snapshot.sample_timestamp_us) / 1000ULL;
    }

  if (snapshot.has_sample)
    {
      sample->co2.timestamp = snapshot.sample_timestamp_us;
      sample->co2.co2 = snapshot.co2eq_ppm;
      sample->tvoc.timestamp = snapshot.sample_timestamp_us;
      sample->tvoc.tvoc = snapshot.tvoc_ppb;
      sample->has_co2 = true;
      sample->has_tvoc = true;
    }

  return OK;
#else
  (void)timeout_ms;
  memset(sample, 0, sizeof(*sample));
  sample->quality = SGP30_QUALITY_IO_ERROR;
  sample->last_error = -ENOSYS;
  return -ENOSYS;
#endif
}

int env_housekeeper_read_sgp30(struct env_sgp30_sample_s *sample)
{
  return env_housekeeper_read_sgp30_timeout(
      sample, CONFIG_ENV_HOUSEKEEPER_POLL_TIMEOUT);
}

int env_housekeeper_set_rgb(uint32_t color)
{
#ifdef CONFIG_ENV_HOUSEKEEPER_LED
  bool blocked_by_master;
  bool master_enabled;
  int value;
  ssize_t written;
  int ret;
  int fd;

  master_enabled = env_housekeeper_led_master_enabled();
  blocked_by_master = !master_enabled && color != ENV_HOUSEKEEPER_COLOR_OFF;
  if (!master_enabled)
    {
      color = ENV_HOUSEKEEPER_COLOR_OFF;
    }

  value = (int)color;

  fd = open(ENV_RGB_LED_DEV, O_WRONLY);
  if (fd < 0)
    {
      return -errno;
    }

  written = write(fd, &value, sizeof(value));
  if (written < 0)
    {
      ret = -errno;
    }
  else if (written != sizeof(value))
    {
      ret = -EIO;
    }
  else
    {
      ret = OK;
    }

  close(fd);
  if (ret == OK && blocked_by_master)
    {
      return -EACCES;
    }

  return ret;
#else
  return -ENOSYS;
#endif
}

int env_housekeeper_diagnose_timeout(bool auto_led, int timeout_ms,
                                     struct env_diagnosis_s *diag)
{
  if (auto_led)
    {
      env_housekeeper_set_led_master_enabled(true);
      env_housekeeper_set_red_alert_enabled(true);
    }

  memset(diag, 0, sizeof(*diag));
  diag->auto_led = auto_led;
  diag->led_master_enabled = env_housekeeper_led_master_enabled();
  diag->red_alert_enabled = env_housekeeper_red_alert_enabled();
  diag->white_brightness_scale = env_housekeeper_white_brightness_scale();
  diag->led_ret = OK;

  diag->shtc3_ret = env_housekeeper_read_shtc3_timeout(&diag->sample.shtc3,
                                                       timeout_ms);
  diag->ltr553_ret = env_housekeeper_read_ltr553_timeout(&diag->sample.ltr553,
                                                         timeout_ms);
  diag->sgp30_ret = env_housekeeper_read_sgp30_timeout(&diag->sample.sgp30,
                                                       timeout_ms);
  diag->recommended_color =
      env_housekeeper_recommended_color(&diag->sample);

  if (auto_led)
    {
      diag->led_ret = env_housekeeper_set_rgb(diag->recommended_color);
    }

  if (diag->shtc3_ret < 0)
    {
      return diag->shtc3_ret;
    }

  if (diag->ltr553_ret < 0)
    {
      return diag->ltr553_ret;
    }

  return diag->led_ret;
}

int env_housekeeper_diagnose(bool auto_led, struct env_diagnosis_s *diag)
{
  return env_housekeeper_diagnose_timeout(
      auto_led, CONFIG_ENV_HOUSEKEEPER_POLL_TIMEOUT, diag);
}

int env_housekeeper_format_shtc3_json(
    const struct env_shtc3_sample_s *sample, int ret, char *buf,
    size_t buflen)
{
  int off = 0;

  env_snappend(buf, buflen, &off,
               "{\"tool\":\"read_shtc3\",\"ok\":%s,\"ret\":%d",
               ret == OK ? "true" : "false", ret);

  if (sample->has_temp)
    {
      env_snappend(buf, buflen, &off,
                   ",\"temperature_c\":%.2f,\"temperature_ts\":%" PRIu64,
                   sample->temp.temperature, sample->temp.timestamp);
    }

  if (sample->has_humi)
    {
      env_snappend(buf, buflen, &off,
                   ",\"humidity_percent\":%.2f,\"humidity_ts\":%" PRIu64,
                   sample->humi.humidity, sample->humi.timestamp);
    }

  env_snappend(buf, buflen, &off, "}");
  return off < 0 ? off : OK;
}

int env_housekeeper_format_ltr553_json(
    const struct env_ltr553_sample_s *sample, int ret, char *buf,
    size_t buflen)
{
  int off = 0;

  env_snappend(buf, buflen, &off,
               "{\"tool\":\"read_ltr553\",\"ok\":%s,\"ret\":%d",
               ret == OK ? "true" : "false", ret);

  if (sample->has_light)
    {
      env_snappend(buf, buflen, &off,
                   ",\"light_lux\":%.2f,\"ir_lux\":%.2f,"
                   "\"light_ts\":%" PRIu64,
                   sample->light.light, sample->light.ir,
                   sample->light.timestamp);
    }

  if (sample->has_prox)
    {
      env_snappend(buf, buflen, &off,
                   ",\"proximity_cm\":%.2f,\"proximity_near\":%s,"
                   "\"proximity_ts\":%" PRIu64,
                   sample->prox.proximity,
                   env_housekeeper_proximity_near(sample->prox.proximity) ?
                   "true" : "false",
                   sample->prox.timestamp);
    }

  env_snappend(buf, buflen, &off, "}");
  return off < 0 ? off : OK;
}

int env_housekeeper_format_sgp30_json(
    const struct env_sgp30_sample_s *sample, int ret, char *buf,
    size_t buflen)
{
  bool usable = env_housekeeper_sgp30_usable(sample);
  int off = 0;

  env_snappend(buf, buflen, &off,
               "{\"tool\":\"read_sgp30\",\"ok\":%s,\"ret\":%d,"
               "\"sgp30_quality\":\"%s\",\"sgp30_usable\":%s,"
               "\"sgp30_update_sequence\":%" PRIu64 ","
               "\"sgp30_age_ms\":%" PRIu64 ",\"sgp30_last_error\":%d",
               ret == OK ? "true" : "false", ret,
               env_housekeeper_sgp30_quality_name(sample->quality),
               usable ? "true" : "false", sample->update_sequence,
               sample->age_ms, sample->last_error);

  if (usable)
    {
      env_snappend(buf, buflen, &off,
                   ",\"co2eq_ppm\":%.2f,\"tvoc_ppb\":%.2f,"
                   "\"co2eq_ts\":%" PRIu64 ",\"tvoc_ts\":%" PRIu64,
                   sample->co2.co2, sample->tvoc.tvoc,
                   sample->co2.timestamp, sample->tvoc.timestamp);
    }
  else if (sample->has_sample)
    {
      env_snappend(buf, buflen, &off,
                   ",\"sgp30_raw_co2eq_ppm\":%.2f,"
                   "\"sgp30_raw_tvoc_ppb\":%.2f",
                   sample->co2.co2, sample->tvoc.tvoc);
    }

  env_snappend(buf, buflen, &off, "}");
  return off < 0 ? off : OK;
}

int env_housekeeper_format_set_rgb_json(uint32_t color, int ret, char *buf,
                                        size_t buflen)
{
  int off = 0;

  env_snappend(buf, buflen, &off,
               "{\"tool\":\"set_rgb_led\",\"ok\":%s,\"ret\":%d,"
               "\"color\":\"#%06" PRIx32 "\"}",
               ret == OK ? "true" : "false", ret, color);
  return off < 0 ? off : OK;
}

int env_housekeeper_format_diagnosis_json(
    const struct env_diagnosis_s *diag, char *buf, size_t buflen)
{
  const struct env_sample_s *sample = &diag->sample;
  bool sgp30_usable = env_housekeeper_sgp30_usable(&sample->sgp30);
  int off = 0;

  env_snappend(buf, buflen, &off,
               "{\"tool\":\"diagnose_environment\",\"ok\":%s",
               diag->shtc3_ret == OK && diag->ltr553_ret == OK &&
               diag->led_ret == OK ? "true" : "false");
  env_snappend(buf, buflen, &off,
               ",\"shtc3_ret\":%d,\"ltr553_ret\":%d,\"led_ret\":%d",
               diag->shtc3_ret, diag->ltr553_ret, diag->led_ret);
  env_snappend(buf, buflen, &off, ",\"sgp30_ret\":%d", diag->sgp30_ret);
  env_snappend(buf, buflen, &off,
               ",\"sgp30_quality\":\"%s\",\"sgp30_usable\":%s,"
               "\"sgp30_update_sequence\":%" PRIu64 ","
               "\"sgp30_age_ms\":%" PRIu64 ",\"sgp30_last_error\":%d",
               env_housekeeper_sgp30_quality_name(sample->sgp30.quality),
               sgp30_usable ? "true" : "false",
               sample->sgp30.update_sequence, sample->sgp30.age_ms,
               sample->sgp30.last_error);

  if (sample->shtc3.has_temp)
    {
      env_snappend(buf, buflen, &off, ",\"temperature_c\":%.2f",
                   sample->shtc3.temp.temperature);
    }

  if (sample->shtc3.has_humi)
    {
      env_snappend(buf, buflen, &off, ",\"humidity_percent\":%.2f",
                   sample->shtc3.humi.humidity);
    }

  if (sample->ltr553.has_light)
    {
      env_snappend(buf, buflen, &off,
                   ",\"light_lux\":%.2f,\"ir_lux\":%.2f",
                   sample->ltr553.light.light, sample->ltr553.light.ir);
      env_snappend(buf, buflen, &off, ",\"light_level\":\"%s\"",
                   env_housekeeper_light_level(sample->ltr553.light.light));
    }

  if (sample->ltr553.has_prox)
    {
      env_snappend(buf, buflen, &off,
                   ",\"proximity_cm\":%.2f,\"proximity_near\":%s",
                   sample->ltr553.prox.proximity,
                   env_housekeeper_proximity_near(
                       sample->ltr553.prox.proximity) ? "true" : "false");
    }

  if (sgp30_usable)
    {
      env_snappend(buf, buflen, &off,
                   ",\"co2eq_ppm\":%.2f,\"tvoc_ppb\":%.2f",
                   sample->sgp30.co2.co2, sample->sgp30.tvoc.tvoc);
    }
  else if (sample->sgp30.has_sample)
    {
      env_snappend(buf, buflen, &off,
                   ",\"sgp30_raw_co2eq_ppm\":%.2f,"
                   "\"sgp30_raw_tvoc_ppb\":%.2f",
                   sample->sgp30.co2.co2, sample->sgp30.tvoc.tvoc);
    }

  if (sample->shtc3.has_temp && sample->shtc3.has_humi)
    {
      env_snappend(buf, buflen, &off, ",\"comfort\":\"%s\"",
                   env_housekeeper_comfort_level(
                       sample->shtc3.temp.temperature,
                       sample->shtc3.humi.humidity));
    }

  env_snappend(buf, buflen, &off, ",\"recommended_led\":\"#%06" PRIx32 "\"",
               diag->recommended_color);
  env_snappend(buf, buflen, &off, ",\"recommended_led_name\":\"%s\"",
               env_housekeeper_color_name(diag->recommended_color));
  env_snappend(buf, buflen, &off,
               ",\"auto_led\":%s,\"led_master_enabled\":%s,"
               "\"red_alert_enabled\":%s,\"white_brightness_scale\":%u}",
               diag->auto_led ? "true" : "false",
               diag->led_master_enabled ? "true" : "false",
               diag->red_alert_enabled ? "true" : "false",
               diag->white_brightness_scale);
  return off < 0 ? off : OK;
}
