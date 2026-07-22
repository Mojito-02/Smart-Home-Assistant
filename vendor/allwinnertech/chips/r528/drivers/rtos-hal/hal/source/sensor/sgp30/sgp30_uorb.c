/****************************************************************************
 * vendor/allwinnertech/chips/r528/drivers/rtos-hal/hal/source/sensor/sgp30_uorb.c
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#if defined(CONFIG_I2C) && defined(CONFIG_SENSORS_SGP30_UORB)

#include <debug.h>
#include <errno.h>
#include <fcntl.h>
#include <nuttx/clock.h>
#include <nuttx/fs/fs.h>
#include <nuttx/i2c/i2c_master.h>
#include <nuttx/kmalloc.h>
#include <nuttx/kthread.h>
#include <nuttx/nuttx.h>
#include <nuttx/sensors/sensor.h>
#include <nuttx/sensors/sgp30.h>
#include <nuttx/signal.h>
#include <nuttx/wqueue.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <syslog.h>
#include <time.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#ifndef CONFIG_SENSORS_SGP30_THREAD_STACKSIZE
#define CONFIG_SENSORS_SGP30_THREAD_STACKSIZE 2048
#endif

#ifndef CONFIG_SENSORS_SGP30_POLL_INTERVAL
#define CONFIG_SENSORS_SGP30_POLL_INTERVAL 1000000
#endif

#define SGP30_DEV_PATH  "/dev/sgp30"
#define SGP30_SENSOR_CO2    0
#define SGP30_SENSOR_TVOC   1
#define SGP30_SENSOR_MAX    2

#define SGP30_STALE_AFTER_US             2500000ULL
#define SGP30_INITIAL_WARMUP_US           2500000ULL
#define SGP30_WARMUP_SAMPLES              15
/* Near-full-scale saturation cutoffs. SGP30 nominal ranges are
 * CO2eq 400..60000 ppm and TVOC 0..60000 ppb; readings at/above these
 * cutoffs (e.g. the observed 57330 artifact, or the 60000 ceiling) are
 * treated as saturated/bogus rather than valid air-quality data.
 */
#define SGP30_SATURATION_PPM              57000
#define SGP30_SATURATION_PPB              57000
#define SGP30_REINIT_FAILURE_THRESHOLD    3
#define SGP30_REINIT_MIN_INTERVAL_US      30000000ULL
#define SGP30_WAIT_POLL_US                 10000

/****************************************************************************
 * Private Type Definitions
 ****************************************************************************/

struct sgp30_sensor_s {
  struct sensor_lowerhalf_s lower;
  int type;
  bool enabled;
};

struct sgp30_dev_s {
  struct sgp30_sensor_s sensors[SGP30_SENSOR_MAX];
  struct file fd;
  bool enabled;
  mutex_t dev_lock;
  struct sgp30_snapshot_s snapshot;
  uint64_t service_started_us;
  uint64_t last_reinit_us;
  uint8_t warmup_samples;
  bool virtual_sensor;
};

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

static int sgp30_checkid(FAR struct sgp30_dev_s *priv);
static int sgp30_activate(FAR struct sensor_lowerhalf_s *lower,
                           FAR struct file *filep, bool enabled);

/****************************************************************************
 * Private Data
 ****************************************************************************/
static FAR struct sgp30_dev_s *g_sgp30_dev = NULL;
static const struct sensor_ops_s g_sgp30_co2_ops = {
    NULL,            /* open */
    NULL,            /* close */
    sgp30_activate,  /* activate */
    NULL,            /* set_interval */
    NULL,            /* batch */
    NULL,            /* fetch */
    NULL,            /* flush */
    NULL,            /* selftest */
    NULL,            /* set_calibvalue */
    NULL,            /* calibrate */
    NULL,            /* get_info */
    NULL             /* control */
};

static const struct sensor_ops_s g_sgp30_tvoc_ops = {
    NULL,            /* open */
    NULL,            /* close */
    sgp30_activate,  /* activate */
    NULL,            /* set_interval */
    NULL,            /* batch */
    NULL,            /* fetch */
    NULL,            /* flush */
    NULL,            /* selftest */
    NULL,            /* set_calibvalue */
    NULL,            /* calibrate */
    NULL,            /* get_info */
    NULL             /* control */
};

static enum sgp30_quality_e sgp30_snapshot_quality_locked(
    FAR struct sgp30_dev_s *priv, uint64_t now_us)
{
  FAR struct sgp30_snapshot_s *snapshot = &priv->snapshot;

  if (snapshot->last_error < 0)
    {
      return SGP30_QUALITY_IO_ERROR;
    }

  if (!snapshot->has_sample)
    {
      return now_us - priv->service_started_us <= SGP30_INITIAL_WARMUP_US ?
             SGP30_QUALITY_WARMING_UP : SGP30_QUALITY_STALE;
    }

  if (now_us - snapshot->sample_timestamp_us > SGP30_STALE_AFTER_US)
    {
      return SGP30_QUALITY_STALE;
    }

  if (priv->warmup_samples < SGP30_WARMUP_SAMPLES)
    {
      return SGP30_QUALITY_WARMING_UP;
    }

  /* Near-full-scale readings (e.g. 57330, 60000) are the sensor's
   * saturation/fault output, not real air quality. The exact 60000 ceiling
   * and any value at/above SGP30_SATURATION_PPM are treated as SATURATED so
   * the UI and Agent never present them as trusted measurements.
   */
  if (snapshot->co2eq_ppm >= SGP30_SATURATION_PPM ||
      snapshot->tvoc_ppb >= SGP30_SATURATION_PPB)
    {
      return SGP30_QUALITY_SATURATED;
    }

  return SGP30_QUALITY_VALID;
}

static void sgp30_deadline_advance(FAR struct timespec *deadline,
                                   uint64_t now_us)
{
  uint64_t deadline_us;

  do
    {
      deadline->tv_sec += CONFIG_SENSORS_SGP30_POLL_INTERVAL / 1000000;
      deadline->tv_nsec +=
          (CONFIG_SENSORS_SGP30_POLL_INTERVAL % 1000000) * 1000;
      if (deadline->tv_nsec >= NSEC_PER_SEC)
        {
          deadline->tv_sec++;
          deadline->tv_nsec -= NSEC_PER_SEC;
        }

      deadline_us = (uint64_t)deadline->tv_sec * 1000000ULL +
                    (uint64_t)deadline->tv_nsec / 1000ULL;
    }
  while (deadline_us <= now_us);
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/


/****************************************************************************
 * Name: sgp30_checkid
 ****************************************************************************/

static int sgp30_checkid(FAR struct sgp30_dev_s *priv) {
  uint8_t devid = 0;
  sninfo("devid: 0x%02x\n", devid);
  return OK;
}

/****************************************************************************
 * Name: sgp30_activate
 ****************************************************************************/

static int sgp30_activate(FAR struct sensor_lowerhalf_s *lower,
                           FAR struct file *filep, bool enabled) {
  FAR struct sgp30_sensor_s *sensor;
  FAR struct sgp30_dev_s *priv = NULL;
  int ret;

  /* 基本检查保持不变 */
  if (lower == NULL) {
    return -EINVAL;
  }

  sensor = container_of(lower, FAR struct sgp30_sensor_s, lower);

  if (sensor == NULL) {
    return -EINVAL;
  }

  /* 获取设备指针 */
  if (sensor->type == SGP30_SENSOR_CO2) {
    priv = container_of(sensor, FAR struct sgp30_dev_s,
                        sensors[SGP30_SENSOR_CO2]);
  } else if (sensor->type == SGP30_SENSOR_TVOC) {
    priv = container_of(sensor, FAR struct sgp30_dev_s,
                        sensors[SGP30_SENSOR_TVOC]);
  } else {
    return -EINVAL;
  }

  if (priv == NULL || priv != g_sgp30_dev) {
    return -EINVAL;
  }

  ret = nxmutex_lock(&priv->dev_lock);
  if (ret < 0)
    {
      return ret;
    }

  sensor->enabled = enabled;
  priv->enabled = priv->sensors[SGP30_SENSOR_CO2].enabled ||
                  priv->sensors[SGP30_SENSOR_TVOC].enabled;
  nxmutex_unlock(&priv->dev_lock);
  return OK;
}

static int sgp30_thread(int argc, char **argv) {
  FAR struct sgp30_dev_s *priv;
  struct sensor_co2 co2_data;
  struct sensor_tvoc tvoc_data;
  struct sgp30_conv_data_s data;
  struct timespec deadline;
  uint64_t now_us;
  uint64_t timestamp;
  bool publish_co2;
  bool publish_tvoc;
  bool reinit;
  int ret;

  priv = g_sgp30_dev;

  if (priv == NULL) {
    return -EINVAL;
  }

  clock_gettime(CLOCK_MONOTONIC, &deadline);

  while (true) {
    timestamp = sensor_get_timestamp();
    if (priv->virtual_sensor) {
      data.co2eq_ppm = 400;
      data.tvoc_ppb = 0;
      ret = OK;
    } else {
      ret = sgp30_measure_for_service(&priv->fd, &data);
    }

    if (ret >= 0 &&
        (data.co2eq_ppm < 400 || data.co2eq_ppm > 60000 ||
         data.tvoc_ppb > 60000))
      {
        ret = -ERANGE;
      }

    reinit = false;
    nxmutex_lock(&priv->dev_lock);
    priv->snapshot.last_attempt_us = timestamp;
    priv->snapshot.update_sequence++;
    if (ret < 0)
      {
        priv->snapshot.last_error = ret;
        if (priv->snapshot.consecutive_failures < UINT8_MAX)
          {
            priv->snapshot.consecutive_failures++;
          }

        if (priv->snapshot.consecutive_failures >=
            SGP30_REINIT_FAILURE_THRESHOLD &&
            (priv->last_reinit_us == 0 ||
             timestamp - priv->last_reinit_us >=
             SGP30_REINIT_MIN_INTERVAL_US))
          {
            priv->last_reinit_us = timestamp;
            reinit = true;
          }
      }
    else
      {
        priv->snapshot.co2eq_ppm = data.co2eq_ppm;
        priv->snapshot.tvoc_ppb = data.tvoc_ppb;
        priv->snapshot.sample_timestamp_us = timestamp;
        priv->snapshot.sample_sequence++;
        priv->snapshot.has_sample = true;
        priv->snapshot.last_error = OK;
        priv->snapshot.consecutive_failures = 0;
        if (priv->warmup_samples < SGP30_WARMUP_SAMPLES)
          {
            priv->warmup_samples++;
          }
      }

    priv->snapshot.quality =
        sgp30_snapshot_quality_locked(priv, timestamp);
    publish_co2 = priv->sensors[SGP30_SENSOR_CO2].enabled;
    publish_tvoc = priv->sensors[SGP30_SENSOR_TVOC].enabled;
    nxmutex_unlock(&priv->dev_lock);

    if (ret >= 0)
      {
        co2_data.timestamp = timestamp;
        co2_data.co2 = data.co2eq_ppm;
        tvoc_data.timestamp = timestamp;
        tvoc_data.tvoc = data.tvoc_ppb / 1000.0f;

        if (publish_co2 &&
            priv->sensors[SGP30_SENSOR_CO2].lower.push_event != NULL)
          {
            priv->sensors[SGP30_SENSOR_CO2].lower.push_event(
                priv->sensors[SGP30_SENSOR_CO2].lower.priv, &co2_data,
                sizeof(co2_data));
          }

        if (publish_tvoc &&
            priv->sensors[SGP30_SENSOR_TVOC].lower.push_event != NULL)
          {
            priv->sensors[SGP30_SENSOR_TVOC].lower.push_event(
                priv->sensors[SGP30_SENSOR_TVOC].lower.priv, &tvoc_data,
                sizeof(tvoc_data));
          }
      }
    else
      {
        snerr("SGP30 measurement failed: %d\n", ret);
      }

    if (reinit)
      {
        ret = file_ioctl(&priv->fd, SNIOC_RESET, 0);
        now_us = sensor_get_timestamp();
        nxmutex_lock(&priv->dev_lock);
        priv->warmup_samples = 0;
        priv->service_started_us = now_us;
        priv->snapshot.baseline_restored = false;
        priv->snapshot.update_sequence++;
        if (ret < 0)
          {
            priv->snapshot.last_error = ret;
          }
        else
          {
            priv->snapshot.last_error = OK;
            priv->snapshot.consecutive_failures = 0;
          }
        priv->snapshot.quality =
            sgp30_snapshot_quality_locked(priv, now_us);
        nxmutex_unlock(&priv->dev_lock);
      }

    now_us = sensor_get_timestamp();
    sgp30_deadline_advance(&deadline, now_us);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
                           &deadline, NULL) == EINTR)
      {
      }
  }

  return OK;
}

int sgp30_service_get_snapshot(FAR struct sgp30_snapshot_s *snapshot)
{
  FAR struct sgp30_dev_s *priv = g_sgp30_dev;
  uint64_t now_us;
  int ret;

  if (snapshot == NULL)
    {
      return -EINVAL;
    }

  if (priv == NULL)
    {
      return -ENODEV;
    }

  now_us = sensor_get_timestamp();
  ret = nxmutex_lock(&priv->dev_lock);
  if (ret < 0)
    {
      return ret;
    }

  priv->snapshot.quality = sgp30_snapshot_quality_locked(priv, now_us);
  *snapshot = priv->snapshot;
  nxmutex_unlock(&priv->dev_lock);
  return OK;
}

int sgp30_service_wait_next(uint64_t after_update_sequence,
                            FAR struct sgp30_snapshot_s *snapshot,
                            int timeout_ms)
{
  uint64_t deadline_us;
  int ret;

  if (timeout_ms < 0)
    {
      return -EINVAL;
    }

  deadline_us = sensor_get_timestamp() + (uint64_t)timeout_ms * 1000ULL;
  do
    {
      ret = sgp30_service_get_snapshot(snapshot);
      if (ret < 0 || snapshot->update_sequence > after_update_sequence)
        {
          return ret;
        }

      nxsig_usleep(SGP30_WAIT_POLL_US);
    }
  while (sensor_get_timestamp() < deadline_us);

  return -ETIMEDOUT;
}

/****************************************************************************
 * Name: sgp30_register
 ****************************************************************************/

int sgp30_uorb_register(int devno, FAR struct i2c_master_s *i2c) {
  FAR struct sgp30_dev_s *priv;
  int ret = OK;

  DEBUGASSERT(i2c != NULL);

  /* Initialize the SGP30 device structure */
  priv = kmm_zalloc(sizeof(struct sgp30_dev_s));
  if (priv == NULL) {
    return -ENOMEM;
  }

  /* 设置全局指针 */
  g_sgp30_dev = priv;

  priv->enabled = false;
  priv->virtual_sensor = false;

  nxmutex_init(&priv->dev_lock);
  priv->service_started_us = sensor_get_timestamp();
  priv->snapshot.quality = SGP30_QUALITY_WARMING_UP;

  /* Check Device ID */
  ret = sgp30_checkid(priv);
  if (ret < 0) {
    goto err_init;
  }

  if (!priv->virtual_sensor) {
    ret = sgp30_register(SGP30_DEV_PATH, i2c, CONFIG_SGP30_ADDR);
    if (ret < 0) {
      snerr("sgp30 register failed: %d\n", ret);
      goto err_init;
    }
  }

  if (!priv->virtual_sensor) {
    ret = file_open(&priv->fd, SGP30_DEV_PATH, O_RDWR | O_CLOEXEC);
    if (ret < 0) {
      snerr("sgp30 fopen failed!\n");
      goto err_init;
    }
  }

  /* 初始化CO2传感器 */
  priv->sensors[SGP30_SENSOR_CO2].type = SGP30_SENSOR_CO2;
  priv->sensors[SGP30_SENSOR_CO2].enabled = false;
  priv->sensors[SGP30_SENSOR_CO2].lower.ops = &g_sgp30_co2_ops;
  priv->sensors[SGP30_SENSOR_CO2].lower.type = SENSOR_TYPE_CO2;
  priv->sensors[SGP30_SENSOR_CO2].lower.nbuffer = 1;

  ret = sensor_register(&priv->sensors[SGP30_SENSOR_CO2].lower, devno);
  if (ret < 0) {
    goto err_init;
  }


  /* 初始化TVOC传感器 */
  priv->sensors[SGP30_SENSOR_TVOC].type = SGP30_SENSOR_TVOC;
  priv->sensors[SGP30_SENSOR_TVOC].enabled = false;
  priv->sensors[SGP30_SENSOR_TVOC].lower.ops = &g_sgp30_tvoc_ops;
  priv->sensors[SGP30_SENSOR_TVOC].lower.type = SENSOR_TYPE_TVOC;
  priv->sensors[SGP30_SENSOR_TVOC].lower.nbuffer = 1;

  ret = sensor_register(&priv->sensors[SGP30_SENSOR_TVOC].lower, devno);
  if (ret < 0) {
    goto err_register;
  }
  sninfo("sgp30 register success!\n");

    /* 创建轮询线程 */
  ret = kthread_create("sgp30_thread", SCHED_PRIORITY_DEFAULT,
                       CONFIG_SENSORS_SGP30_THREAD_STACKSIZE, sgp30_thread,
                       NULL);
  if (ret < 0) {
    goto err_register_tvoc;
  }

  return OK;

err_register_tvoc:
  sensor_unregister(&priv->sensors[SGP30_SENSOR_TVOC].lower, devno);
err_register:
  sensor_unregister(&priv->sensors[SGP30_SENSOR_CO2].lower, devno);
err_init:
  nxmutex_destroy(&priv->dev_lock);
  g_sgp30_dev = NULL;
  kmm_free(priv);
  return ret;
}

#endif /* CONFIG_SENSORS_SGP30 */
