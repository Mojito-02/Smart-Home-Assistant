/****************************************************************************
 * apps/vendor/allwinnertech/apps/luncher_mini/luncher_mini.c
 * Mini launcher application for OpenVela with LED control functionality.
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   `http://www.apache.org/licenses/LICENSE-2.0` 
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/

#include <nuttx/config.h>

#ifdef CONFIG_LUNCHER_MINI_APP

#include <unistd.h>
#include <sys/boardctl.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <stdio.h>
#include <string.h>
#include <lvgl/lvgl.h>
#include <fcntl.h>
#include <time.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h> 
#include <stdlib.h>
#include <stdarg.h>
#include <nuttx/mutex.h>
#include <signal.h>
#include <sched.h>
#include <pthread.h>
#include <nuttx/input/touchscreen.h>
#include <nuttx/lcd/lcd_dev.h>
#include <nuttx/video/fb.h>

/* 包含LED控制库头文件 */
#include "lv_demo_panel_rgb_control.h"

#include "env_housekeeper_core.h"

#ifdef CONFIG_IR_SCENE_MANAGER
#include "ir_scene_manager.h"
#endif

/* 条件包含 libuv 头文件 */
#ifdef CONFIG_LV_USE_NUTTX_LIBUV
#include <uv.h>
#endif

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* Should we perform board-specific driver initialization? There are two
 * ways that board initialization can occur:  1) automatically via
 * board_late_initialize() during bootupif CONFIG_BOARD_LATE_INITIALIZE
 * or 2).
 * via a call to boardctl() if the interface is enabled
 * (CONFIG_BOARDCTL=y).
 * If this task is running as an NSH built-in application, then that
 * initialization has probably already been performed otherwise we do it
 * here.
 */

#undef NEED_BOARDINIT

#if defined(CONFIG_BOARDCTL) && !defined(CONFIG_NSH_ARCHINIT)
#  define NEED_BOARDINIT 1
#endif

#ifdef CONFIG_LV_USE_NUTTX_LIBUV
static void lv_nuttx_uv_loop(uv_loop_t *loop, lv_nuttx_result_t *result)
{
  lv_nuttx_uv_t uv_info;
  void *data;

  uv_loop_init(loop);

  lv_memset(&uv_info, 0, sizeof(uv_info));
  uv_info.loop = loop;
  uv_info.disp = result->disp;
  uv_info.indev = result->indev;
#ifdef CONFIG_UINPUT_TOUCH
  uv_info.uindev = result->utouch_indev;
#endif

  data = lv_nuttx_uv_init(&uv_info);
  uv_run(loop, UV_RUN_DEFAULT);
  lv_nuttx_uv_deinit(&data);
}
#endif

/****************************************************************************
 * 配置参数
 ****************************************************************************/
#define SCREEN_WIDTH   320
#define SCREEN_HEIGHT  240
#define LCD_DEVICE_PATH "/dev/lcd0"
#define TOUCH_DEVICE_PATH CONFIG_EXAMPLES_LVGLDEMO_INPUT_DEVPATH
#define UI_INIT_RETRY_COUNT 50
#define UI_INIT_RETRY_DELAY_US 100000
#define LUNCHER_LOG_PATH "/data/luncher_mini.log"
#define UI_FIRST_FRAME_COUNT 20
#define DASHBOARD_UPDATE_MS 200
#define SENSOR_WORKER_INTERVAL_US 500000
#define SENSOR_WORKER_STACK_SIZE 8192

/****************************************************************************
 * 全局变量声明
 ****************************************************************************/

/* UI相关变量 */
static lv_obj_t *time_label;
static lv_obj_t *date_label;
static lv_obj_t *window[4];
static lv_obj_t *bg_img;
static lv_obj_t *temp_label;      // 温度显示标签
static lv_obj_t *humidity_label;  // 湿度显示标签
static lv_obj_t *light_label;     // 光照显示标签
static lv_obj_t *co2_label;       // CO₂显示标签
static lv_obj_t *tvoc_label;      // TVOC显示标签
static lv_obj_t *comfort_label;   // 环境舒适度标签
static lv_obj_t *led_status_label;

/* 灯光控制UI变量 */
static lv_obj_t *light_window = NULL;
static lv_obj_t *light_switch = NULL;
static lv_obj_t *red_alert_switch = NULL;
static lv_obj_t *brightness_slider = NULL;
static lv_obj_t *brightness_label = NULL;
static bool light_initialized = false;
static uint32_t g_led_color = ENV_HOUSEKEEPER_COLOR_OFF;
static bool g_luncher_running = false;
static pid_t g_luncher_pid = -1;
static mutex_t g_luncher_lock = NXMUTEX_INITIALIZER;

/* 环境管家诊断UI变量 */
static lv_obj_t *env_window = NULL;
static lv_obj_t *env_summary_label = NULL;
static lv_obj_t *env_readings_label = NULL;
static lv_obj_t *env_action_label = NULL;
static lv_timer_t *env_update_timer = NULL;

/* Sensor I/O must never run on the LVGL timer thread. */
static pthread_t sensor_worker_thread;
static pthread_mutex_t sensor_snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static struct env_diagnosis_s sensor_snapshot;
static int sensor_snapshot_rc = -EAGAIN;
static bool sensor_snapshot_valid;
static bool sensor_worker_started;
static volatile bool sensor_worker_stop;

#ifdef CONFIG_IR_SCENE_MANAGER
/* The worker is the only UI-side caller of the blocking IR IPC API. */
static lv_obj_t *aircon_window = NULL;
static lv_obj_t *aircon_list = NULL;
static lv_obj_t *aircon_status_label = NULL;
static lv_obj_t *aircon_selected_label = NULL;
static lv_obj_t *aircon_dialog = NULL;
static lv_obj_t *aircon_learn_labels[6];
static lv_timer_t *aircon_ui_timer = NULL;
static uint32_t aircon_selected_id = 0;
static pthread_t aircon_worker_thread;
static pthread_mutex_t aircon_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t aircon_cond = PTHREAD_COND_INITIALIZER;
static struct ir_scene_snapshot_s aircon_snapshot;
static bool aircon_worker_started;
static bool aircon_worker_stop;
static bool aircon_snapshot_dirty;
static int aircon_pending_op;
static uint32_t aircon_pending_id;
static int aircon_last_rc;
static struct ir_scene_metadata_s aircon_learn_metadata;

enum aircon_send_feedback_e {
    AIRCON_SEND_FEEDBACK_NONE = 0,
    AIRCON_SEND_FEEDBACK_SELECT_SCENE,
    AIRCON_SEND_FEEDBACK_QUEUED,
    AIRCON_SEND_FEEDBACK_BUSY,
    AIRCON_SEND_FEEDBACK_SENDING,
    AIRCON_SEND_FEEDBACK_SENT,
    AIRCON_SEND_FEEDBACK_FAILED,
};

static enum aircon_send_feedback_e aircon_send_feedback;
static uint32_t aircon_send_feedback_id;
static int aircon_send_feedback_rc;

enum aircon_ui_op_e {
    AIRCON_UI_NONE = 0,
    AIRCON_UI_REFRESH,
    AIRCON_UI_SEND,
    AIRCON_UI_LEARN,
    AIRCON_UI_CANCEL,
    AIRCON_UI_SET_DEFAULT,
    AIRCON_UI_SET_AUTO_COOL,
    AIRCON_UI_DELETE,
};
#endif

/* 中文支持字体变量 */
static const lv_font_t *g_misans_normal_11;
static const lv_font_t *g_misans_normal_12;
static const lv_font_t *g_misans_normal_16;

/* LED状态 */
static bool g_led_is_on = false;
static int32_t g_led_brightness = 100;

/* 时间和日期主题 */
static lv_subject_t hour_subject;
static lv_subject_t minute_subject;
static lv_subject_t second_subject;
static lv_subject_t week_day_name_subject;
static lv_subject_t month_day_subject;
static lv_subject_t month_name_subject;

/* 传感器主题 */
static lv_subject_t temperature_subject;  // 温度
static lv_subject_t humidity_subject;     // 湿度
static lv_subject_t light_subject;        // 光照
static lv_subject_t prox_subject;        // 接近传感器

/****************************************************************************
 * 函数声明
 ****************************************************************************/

/* 主界面函数 */
static void create_main_screen(void);
static lv_obj_t* load_background_image(lv_obj_t *parent);
static void window_click_cb(lv_event_t *e);

/* 时间相关函数 */
static void update_time_cb(lv_timer_t *timer);
static void time_observer_cb(lv_observer_t *observer, lv_subject_t *subject);
static void date_observer_cb(lv_observer_t *observer, lv_subject_t *subject);

/* 灯光控制函数 */
static void create_light_control_window(void);
static void light_switch_event_cb(lv_event_t *e);
static void red_alert_switch_event_cb(lv_event_t *e);
static void brightness_slider_event_cb(lv_event_t *e);
static void close_light_window_cb(lv_event_t *e);

/* 环境诊断窗口函数 */
static void create_environment_window(void);
static void destroy_environment_window(void);
static void close_environment_window_cb(lv_event_t *e);
static void environment_auto_led_cb(lv_event_t *e);
static void update_environment_window(bool auto_led);
static void update_environment_diagnosis_cb(lv_timer_t *timer);
static int sensor_worker_start(void);
static void sensor_worker_shutdown(void);
static bool sensor_snapshot_copy(struct env_diagnosis_s *diag, int *ret);

#ifdef CONFIG_IR_SCENE_MANAGER
static void create_aircon_window(void);
static void close_aircon_window_cb(lv_event_t *e);
static void open_aircon_window_cb(lv_event_t *e);
static void aircon_ui_update_cb(lv_timer_t *timer);
#endif

/* LED控制适配函数 */
static led_error_t led_adapter_init(void);
static led_error_t led_adapter_deinit(void);
static led_error_t led_adapter_on(void);
static led_error_t led_adapter_off(void);
static led_error_t led_adapter_set_brightness(int32_t brightness);
static bool ensure_led_adapter_initialized(void);
static int32_t color_to_brightness(uint32_t color);
static void update_comfort_status(void);
static void update_led_status_label(void);
static void sync_led_state_from_env(uint32_t color, int led_ret);
static void apply_cached_led_policy(void);

/* 传感器相关函数 */
static void temperature_observer_cb(lv_observer_t *observer, lv_subject_t *subject);
static void humidity_observer_cb(lv_observer_t *observer, lv_subject_t *subject);
static void light_observer_cb(lv_observer_t *observer, lv_subject_t *subject);
static void update_dashboard(bool auto_led);
static void update_dashboard_cb(lv_timer_t *timer);
static int wait_for_device(const char *path, int retry_count,
                           useconds_t delay_us);
static void luncher_cleanup_lvgl(lv_nuttx_result_t *result);
static bool luncher_pid_is_alive(pid_t pid);
static void luncher_clear_stale_state_locked(void);
static void luncher_log(const char *fmt, ...);
static int luncher_init_lvgl_backend(lv_nuttx_dsc_t *info,
                                     lv_nuttx_result_t *result);
static int luncher_smoke_main(void);
static int luncher_smoke_lcd_main(void);
static int luncher_probe_main(void);
static void luncher_render_first_frames(void);
static int luncher_foreground_main(int argc, FAR char *argv[]);
static int luncher_background_main(int argc, FAR char *argv[]);
static int luncher_start_background(void);

/* 字体初始化函数 */
static void init_fonts(void);

/****************************************************************************
 * LED控制适配函数实现
 ****************************************************************************/

static led_error_t led_adapter_init(void)
{
    led_error_t err = led_controller_init();
    if (err != LED_SUCCESS) {
        LV_LOG_ERROR("LED controller init failed: %s",
                     led_get_error_string(err));
        return err;
    }
    /* 初始化为关闭状态，白色，100%亮度 */
    g_led_is_on = false;
    g_led_color = ENV_HOUSEKEEPER_COLOR_OFF;
    g_led_brightness = 100;
    /* 设置初始颜色但不开启 */
    led_set_color(LED_COLOR_WHITE);
    led_set_brightness(g_led_brightness);
    LV_LOG_INFO("LED adapter initialized (brightness=%d%%)", g_led_brightness);
    return LED_SUCCESS;
}

static led_error_t led_adapter_deinit(void)
{
    /* 先关闭LED */
    led_adapter_off();
    /* 然后清理资源 */
    led_error_t err = led_controller_deinit();
    if (err != LED_SUCCESS) {
        LV_LOG_ERROR("LED adapter deinit error: %s", led_get_error_string(err));
    }
    LV_LOG_INFO("LED adapter deinitialized");
    return err;
}

static led_error_t led_adapter_on(void)
{
    led_error_t err = led_on();
    if (err == LED_SUCCESS) {
        g_led_is_on = true;
        if (g_led_color == ENV_HOUSEKEEPER_COLOR_OFF) {
            g_led_color = ENV_HOUSEKEEPER_COLOR_WHITE;
        }
        LV_LOG_INFO("LED adapter: ON (brightness=%d%%)", g_led_brightness);
        update_led_status_label();
    } else {
        LV_LOG_ERROR("LED adapter: Failed to turn ON: %s", led_get_error_string(err));
    }
    return err;
}

static led_error_t led_adapter_off(void)
{
    led_error_t err = led_off();
    if (err == LED_SUCCESS) {
        g_led_is_on = false;
        g_led_color = ENV_HOUSEKEEPER_COLOR_OFF;
        LV_LOG_INFO("LED adapter: OFF");
        update_led_status_label();
    } else {
        LV_LOG_ERROR("LED adapter: Failed to turn OFF: %s", led_get_error_string(err));
    }
    return err;
}

static led_error_t led_adapter_set_brightness(int32_t brightness)
{
    if (brightness < 0 || brightness > 100) {
        LV_LOG_ERROR("LED adapter: Invalid brightness %ld", (long)brightness);
        return LED_ERROR_INVALID_PARAM;
    }
    g_led_brightness = brightness;
    /* 应用亮度设置 */
    led_error_t err = led_set_brightness(brightness);
    if (err == LED_SUCCESS) {
        LV_LOG_INFO("LED adapter: Brightness set to %d%%", brightness);
        
        /* 如果LED当前是开启的，需要重新应用设置 */
        if (g_led_is_on) {
            /* 临时关闭再开启以应用新亮度 */
            led_off();
            usleep(10000);  // 10ms延迟
            led_on();
        }
        update_led_status_label();
    } else {
        LV_LOG_ERROR("LED adapter: Failed to set brightness: %s", 
                     led_get_error_string(err));
    }
    return err;
}

static bool ensure_led_adapter_initialized(void)
{
    led_error_t err;

    if (light_initialized) {
        return true;
    }

    err = led_adapter_init();
    if (err != LED_SUCCESS) {
        LV_LOG_ERROR("Failed to initialize LED adapter: %s",
                     led_get_error_string(err));
        luncher_log("LED adapter init failed: %s",
                    led_get_error_string(err));
        return false;
    }

    light_initialized = true;
    luncher_log("LED adapter initialized on demand");
    return true;
}

static int32_t color_to_brightness(uint32_t color)
{
    uint8_t r = (color >> 16) & 0xff;
    uint8_t g = (color >> 8) & 0xff;
    uint8_t b = color & 0xff;
    uint8_t max = r;

    if (g > max) {
        max = g;
    }

    if (b > max) {
        max = b;
    }

    return (int32_t)((max * 100 + 127) / 255);
}

static void update_led_status_label(void)
{
    char buf[32];
    led_status_t status;
    bool is_on;
    uint32_t color;
    const char *color_name;

    if (led_status_label == NULL) {
        return;
    }

    is_on = g_led_is_on;
    color = g_led_color;
    if (light_initialized && led_get_status(&status) == LED_SUCCESS) {
        is_on = status.is_running;
        g_led_is_on = status.is_running;
        g_led_brightness = status.brightness;
        color = is_on ? status.color : ENV_HOUSEKEEPER_COLOR_OFF;
        g_led_color = color;
    }

    color_name = light_initialized ? led_get_color_name(color) :
                 env_housekeeper_color_name(color);
    lv_snprintf(buf, sizeof(buf), "LED %s %s",
                is_on ? "ON" : "OFF", color_name);

    lv_label_set_text(led_status_label, buf);
    lv_obj_set_style_text_color(led_status_label,
                                is_on ? lv_color_hex(0x9BE7C4)
                                      : lv_color_hex(0x8FA6B8),
                                0);
}

static void sync_led_state_from_env(uint32_t color, int led_ret)
{
    led_error_t err;
    bool should_on;
    uint32_t base_color;
    int32_t brightness;

    if (led_ret != OK) {
        return;
    }

    should_on = color != ENV_HOUSEKEEPER_COLOR_OFF;
    g_led_is_on = should_on;
    g_led_color = should_on ? color : ENV_HOUSEKEEPER_COLOR_OFF;

    if (!should_on) {
        if (light_initialized) {
            err = led_off();
            if (err != LED_SUCCESS) {
                LV_LOG_WARN("Failed to sync LED OFF state: %s",
                            led_get_error_string(err));
            }
        }

        update_led_status_label();
        return;
    }

    if (!ensure_led_adapter_initialized()) {
        update_led_status_label();
        return;
    }

    brightness = color_to_brightness(color);
    if (brightness <= 0) {
        led_off();
        g_led_is_on = false;
        g_led_color = ENV_HOUSEKEEPER_COLOR_OFF;
    } else {
        base_color = color == ENV_HOUSEKEEPER_COLOR_RED ?
                     ENV_HOUSEKEEPER_COLOR_RED : ENV_HOUSEKEEPER_COLOR_WHITE;

        err = led_adapter_set_brightness(color_to_brightness(color));
        if (err == LED_SUCCESS) {
            err = led_set_color(base_color);
        }

        if (err == LED_SUCCESS) {
            err = led_on();
        }

        if (err != LED_SUCCESS) {
            LV_LOG_WARN("Failed to sync LED ON state: %s",
                        led_get_error_string(err));
            update_led_status_label();
            return;
        }

        g_led_is_on = true;
        g_led_color = color;
    }

    if (light_switch != NULL) {
        if (env_housekeeper_led_master_enabled()) {
            lv_obj_add_state(light_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(light_switch, LV_STATE_CHECKED);
        }
    }

    if (red_alert_switch != NULL) {
        if (env_housekeeper_red_alert_enabled()) {
            lv_obj_add_state(red_alert_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(red_alert_switch, LV_STATE_CHECKED);
        }
    }
}

static void apply_cached_led_policy(void)
{
    struct env_diagnosis_s diag;
    int ret;

    if (sensor_snapshot_copy(&diag, &ret)) {
        sync_led_state_from_env(
            env_housekeeper_recommended_color(&diag.sample), 0);
    } else {
        sync_led_state_from_env(ENV_HOUSEKEEPER_COLOR_OFF, 0);
    }

    update_comfort_status();
}

static void format_sgp30_readings(const struct env_sgp30_sample_s *sample,
                                  char *co2, size_t co2_size,
                                  char *tvoc, size_t tvoc_size)
{
    if (env_housekeeper_sgp30_usable(sample)) {
        snprintf(co2, co2_size, "%.0fppm", sample->co2.co2);
        snprintf(tvoc, tvoc_size, "%.0fppb", sample->tvoc.tvoc);
    } else {
        snprintf(co2, co2_size, "%s",
                 env_housekeeper_sgp30_quality_name(sample->quality));
        snprintf(tvoc, tvoc_size, "--");
    }
}

static void update_comfort_status(void)
{
    int temp_value;
    int humi_value;
    int prox_value;
    int temp_integer;
    int humi_integer;
    const char *status = "Comfort";
    lv_color_t color = lv_color_hex(0x9BE7C4);

    if (comfort_label == NULL) {
        return;
    }

    temp_value = lv_subject_get_int(&temperature_subject);
    humi_value = lv_subject_get_int(&humidity_subject);
    prox_value = lv_subject_get_int(&prox_subject);
    temp_integer = temp_value / 10;
    humi_integer = humi_value / 10;

    if (temp_integer >= 30) {
        status = "Hot";
        color = lv_color_hex(0xFF8A65);
    } else if (humi_integer <= 35) {
        status = "Dry";
        color = lv_color_hex(0xFFD166);
    } else if (humi_integer >= 75) {
        status = "Humid";
        color = lv_color_hex(0x64B5F6);
    } else if (env_housekeeper_led_master_enabled() &&
               env_housekeeper_red_alert_enabled() &&
               prox_value >= 0 &&
               env_housekeeper_proximity_near((float)prox_value / 10.0f)) {
        status = "Near";
        color = lv_color_hex(0xD6B4FF);
    }

    lv_label_set_text(comfort_label, status);
    lv_obj_set_style_text_color(comfort_label, color, 0);
}

static void *sensor_worker_main(void *arg)
{
    struct env_diagnosis_s *diag = calloc(1, sizeof(*diag));

    (void)arg;
    if (!diag) {
        return NULL;
    }

    while (!sensor_worker_stop) {
        int ret = env_housekeeper_diagnose_timeout(false, 250, diag);

        pthread_mutex_lock(&sensor_snapshot_lock);
        sensor_snapshot = *diag;
        sensor_snapshot_rc = ret;
        sensor_snapshot_valid = true;
        pthread_mutex_unlock(&sensor_snapshot_lock);
        usleep(SENSOR_WORKER_INTERVAL_US);
    }

    free(diag);
    return NULL;
}

static int sensor_worker_start(void)
{
    pthread_attr_t attr;
    int ret;

    if (sensor_worker_started) {
        return OK;
    }

    sensor_worker_stop = false;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, SENSOR_WORKER_STACK_SIZE);
    ret = pthread_create(&sensor_worker_thread, &attr,
                         sensor_worker_main, NULL);
    pthread_attr_destroy(&attr);
    if (ret != 0) {
        return -ret;
    }

    sensor_worker_started = true;
    return OK;
}

static void sensor_worker_shutdown(void)
{
    if (!sensor_worker_started) {
        return;
    }

    sensor_worker_stop = true;
    pthread_join(sensor_worker_thread, NULL);
    sensor_worker_started = false;
    sensor_snapshot_valid = false;
}

static bool sensor_snapshot_copy(struct env_diagnosis_s *diag, int *ret)
{
    bool valid;

    pthread_mutex_lock(&sensor_snapshot_lock);
    valid = sensor_snapshot_valid;
    if (valid) {
        *diag = sensor_snapshot;
        *ret = sensor_snapshot_rc;
    }
    pthread_mutex_unlock(&sensor_snapshot_lock);
    return valid;
}

static void update_dashboard(bool auto_led)
{
    struct env_diagnosis_s diag;
    const struct env_sample_s *sample;
    static int update_count;
    int ret;

    (void)auto_led;
    update_count++;
    if (update_count <= 5) {
        luncher_log("dashboard update %d begin auto_led=%d",
                    update_count, auto_led ? 1 : 0);
    }

    if (!sensor_snapshot_copy(&diag, &ret)) {
        return;
    }
    sample = &diag.sample;

    if (update_count <= 5) {
        luncher_log("dashboard update %d sensors ret=%d shtc3=%d ltr553=%d "
                    "led=%d",
                    update_count, ret, diag.shtc3_ret, diag.ltr553_ret,
                    diag.led_ret);
    }

    if (sample->shtc3.has_temp) {
        lv_subject_set_int(&temperature_subject,
                           (int)(sample->shtc3.temp.temperature * 10));
    }

    if (sample->shtc3.has_humi) {
        lv_subject_set_int(&humidity_subject,
                           (int)(sample->shtc3.humi.humidity * 10));
    }

    if (sample->ltr553.has_light) {
        lv_subject_set_int(&light_subject,
                           (int)(sample->ltr553.light.light * 10));
    }

    if (co2_label && tvoc_label) {
        char co2[20];
        char tvoc[16];
        format_sgp30_readings(&sample->sgp30, co2, sizeof(co2),
                              tvoc, sizeof(tvoc));
        lv_label_set_text(co2_label, co2);
        lv_label_set_text(tvoc_label, tvoc);
    }

    if (sample->ltr553.has_prox) {
        lv_subject_set_int(&prox_subject,
                           (int)(sample->ltr553.prox.proximity * 10));
    }

    /* Shared policy: master off -> off; enabled red alert + near -> red;
     * otherwise lux controls scaled white brightness. */
    sync_led_state_from_env(
        env_housekeeper_recommended_color(sample), 0);

    update_comfort_status();
    update_led_status_label();

    if (ret != OK) {
        LV_LOG_WARN("Dashboard sensor update ret=%d", ret);
    }

    if (update_count <= 5) {
        luncher_log("dashboard update %d complete", update_count);
    }
}

static void update_dashboard_cb(lv_timer_t *timer)
{
    LV_UNUSED(timer);
    update_dashboard(true);
}

static int wait_for_device(const char *path, int retry_count,
                           useconds_t delay_us)
{
    int i;

    for (i = 0; i < retry_count; i++) {
        if (access(path, F_OK) == 0) {
            return OK;
        }

        usleep(delay_us);
    }

    return -ENOENT;
}

static bool luncher_pid_is_alive(pid_t pid)
{
    if (pid < 0) {
        return false;
    }

    if (kill(pid, 0) == 0) {
        return true;
    }

    return errno != ESRCH;
}

static void luncher_clear_stale_state_locked(void)
{
    if (g_luncher_running && !luncher_pid_is_alive(g_luncher_pid)) {
        printf("luncher_mini: clearing stale state for pid %d\n",
               g_luncher_pid);
        luncher_log("clearing stale state for pid %d", g_luncher_pid);
        g_luncher_running = false;
        g_luncher_pid = -1;
    }
}

static void luncher_log(const char *fmt, ...)
{
    va_list ap;
    FILE *fp;

    fp = fopen(LUNCHER_LOG_PATH, "a");
    if (fp == NULL) {
        return;
    }

    fprintf(fp, "[%ld] ", (long)time(NULL));
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fputc('\n', fp);
    fclose(fp);
}

static int luncher_init_lvgl_backend(lv_nuttx_dsc_t *info,
                                     lv_nuttx_result_t *result)
{
    int retry;

    lv_nuttx_dsc_init(info);
#ifdef CONFIG_LV_USE_NUTTX_LCD
    info->fb_path = LCD_DEVICE_PATH;
#endif
#ifdef CONFIG_INPUT_TOUCHSCREEN
    if (wait_for_device(TOUCH_DEVICE_PATH, UI_INIT_RETRY_COUNT,
                        UI_INIT_RETRY_DELAY_US) < 0) {
        luncher_log("touch %s not ready", TOUCH_DEVICE_PATH);
        return -ENODEV;
    }

    info->input_path = TOUCH_DEVICE_PATH;
    luncher_log("touch input enabled: %s", TOUCH_DEVICE_PATH);
#endif

    lv_memzero(result, sizeof(*result));
    for (retry = 0; retry < UI_INIT_RETRY_COUNT; retry++) {
        luncher_log("calling lv_nuttx_init retry %d", retry);
        lv_nuttx_init(info, result);
        usleep(UI_INIT_RETRY_DELAY_US);
        if (result->disp != NULL) {
            luncher_log("LVGL backend initialized on retry %d", retry);
            return OK;
        }

        lv_nuttx_deinit(result);
        if ((retry % 10) == 9) {
            luncher_log("LVGL backend init retry %d/%d",
                        retry + 1, UI_INIT_RETRY_COUNT);
        }
    }

    luncher_log("LVGL backend initialization failed");
    return -ENODEV;
}

static void luncher_cleanup_lvgl(lv_nuttx_result_t *result)
{
    if (result != NULL) {
        lv_nuttx_deinit(result);
    }

    if (lv_is_initialized()) {
        lv_deinit();
    }

    nxmutex_lock(&g_luncher_lock);
    g_luncher_running = false;
    g_luncher_pid = -1;
    nxmutex_unlock(&g_luncher_lock);
    light_initialized = false;
    luncher_log("cleanup complete");
}

static int luncher_smoke_main(void)
{
    lv_nuttx_dsc_t info;
    lv_nuttx_result_t result;
    lv_obj_t *label;
    int i;
    int ret;

    luncher_log("smoke start pid=%d", getpid());

    if (wait_for_device(LCD_DEVICE_PATH, UI_INIT_RETRY_COUNT,
                        UI_INIT_RETRY_DELAY_US) < 0) {
        luncher_log("smoke failed: lcd %s not ready", LCD_DEVICE_PATH);
        return -ENODEV;
    }

    if (lv_is_initialized()) {
        luncher_log("smoke reset stale LVGL");
        lv_deinit();
    }

    lv_init();
    ret = luncher_init_lvgl_backend(&info, &result);
    if (ret < 0) {
        luncher_cleanup_lvgl(&result);
        return ret;
    }

    label = lv_label_create(lv_scr_act());
    lv_label_set_text(label, "LVGL SMOKE OK");
    lv_obj_set_style_text_font(label, &lv_font_montserrat_30, 0);
    lv_obj_center(label);
    luncher_log("smoke screen created");

    for (i = 0; i < 2000; i++) {
        uint32_t idle = lv_timer_handler();
        usleep(idle ? idle * 1000 : 5000);
    }

    luncher_cleanup_lvgl(&result);
    luncher_log("smoke finished");
    return OK;
}

static int luncher_smoke_lcd_main(void)
{
    lv_obj_t *label;
    lv_display_t *disp;
    int i;

    luncher_log("smoke_lcd start pid=%d", getpid());

    if (wait_for_device(LCD_DEVICE_PATH, UI_INIT_RETRY_COUNT,
                        UI_INIT_RETRY_DELAY_US) < 0) {
        luncher_log("smoke_lcd failed: lcd %s not ready", LCD_DEVICE_PATH);
        return -ENODEV;
    }

    if (lv_is_initialized()) {
        luncher_log("smoke_lcd reset stale LVGL");
        lv_deinit();
    }

    luncher_log("smoke_lcd: lv_init begin");
    lv_init();
    luncher_log("smoke_lcd: lv_init done");

    luncher_log("smoke_lcd: lv_nuttx_lcd_create begin");
    disp = lv_nuttx_lcd_create(LCD_DEVICE_PATH);
    luncher_log("smoke_lcd: lv_nuttx_lcd_create result=%p", disp);
    if (disp == NULL) {
        lv_deinit();
        luncher_log("smoke_lcd failed: lcd create returned NULL");
        return -ENODEV;
    }

    label = lv_label_create(lv_scr_act());
    lv_label_set_text(label, "LCD ONLY OK");
    lv_obj_set_style_text_font(label, &lv_font_montserrat_30, 0);
    lv_obj_center(label);
    luncher_log("smoke_lcd screen created");

    for (i = 0; i < 2000; i++) {
        uint32_t idle = lv_timer_handler();
        usleep(idle ? idle * 1000 : 5000);
    }

    lv_display_delete(disp);
    lv_deinit();
    luncher_log("smoke_lcd finished");
    return OK;
}

static int luncher_probe_main(void)
{
    struct fb_videoinfo_s vinfo;
    struct lcd_planeinfo_s pinfo;
    struct lcddev_area_align_s align;
    uint8_t maxpoint = 0;
    int fd;
    int ret;

    unlink(LUNCHER_LOG_PATH);
    luncher_log("probe start pid=%d", getpid());

    fd = open(LCD_DEVICE_PATH, O_CLOEXEC);
    if (fd < 0) {
        ret = -errno;
        printf("lcd open %s failed: %d\n", LCD_DEVICE_PATH, ret);
        luncher_log("probe lcd open failed ret=%d", ret);
    } else {
        printf("lcd open %s OK fd=%d\n", LCD_DEVICE_PATH, fd);
        luncher_log("probe lcd open OK fd=%d", fd);

        memset(&vinfo, 0, sizeof(vinfo));
        ret = ioctl(fd, LCDDEVIO_GETVIDEOINFO,
                    (unsigned long)((uintptr_t)&vinfo));
        printf("lcd GETVIDEOINFO ret=%d errno=%d fmt=%u x=%d y=%d planes=%u\n",
               ret, ret < 0 ? errno : 0, vinfo.fmt, vinfo.xres,
               vinfo.yres, vinfo.nplanes);
        luncher_log("probe lcd video ret=%d errno=%d fmt=%u x=%d y=%d "
                    "planes=%u", ret, ret < 0 ? errno : 0, vinfo.fmt,
                    vinfo.xres, vinfo.yres, vinfo.nplanes);

        memset(&pinfo, 0, sizeof(pinfo));
        ret = ioctl(fd, LCDDEVIO_GETPLANEINFO,
                    (unsigned long)((uintptr_t)&pinfo));
        printf("lcd GETPLANEINFO ret=%d errno=%d bpp=%u putrun=%p putarea=%p\n",
               ret, ret < 0 ? errno : 0, pinfo.bpp, pinfo.putrun,
               pinfo.putarea);
        luncher_log("probe lcd plane ret=%d errno=%d bpp=%u putrun=%p "
                    "putarea=%p", ret, ret < 0 ? errno : 0, pinfo.bpp,
                    pinfo.putrun, pinfo.putarea);

        memset(&align, 0, sizeof(align));
        ret = ioctl(fd, LCDDEVIO_GETAREAALIGN,
                    (unsigned long)((uintptr_t)&align));
        printf("lcd GETAREAALIGN ret=%d errno=%d row=%u h=%u col=%u w=%u "
               "buf=%u\n", ret, ret < 0 ? errno : 0,
               align.row_start_align, align.height_align,
               align.col_start_align, align.width_align, align.buf_align);
        luncher_log("probe lcd align ret=%d errno=%d row=%u h=%u col=%u "
                    "w=%u buf=%u", ret, ret < 0 ? errno : 0,
                    align.row_start_align, align.height_align,
                    align.col_start_align, align.width_align,
                    align.buf_align);
        close(fd);
    }

    fd = open(TOUCH_DEVICE_PATH, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        ret = -errno;
        printf("touch open %s failed: %d\n", TOUCH_DEVICE_PATH, ret);
        luncher_log("probe touch open failed ret=%d", ret);
    } else {
        printf("touch open %s OK fd=%d\n", TOUCH_DEVICE_PATH, fd);
        luncher_log("probe touch open OK fd=%d", fd);
        ret = ioctl(fd, TSIOC_GETMAXPOINTS, &maxpoint);
        printf("touch GETMAXPOINTS ret=%d errno=%d maxpoint=%u\n",
               ret, ret < 0 ? errno : 0, maxpoint);
        luncher_log("probe touch maxpoints ret=%d errno=%d maxpoint=%u",
                    ret, ret < 0 ? errno : 0, maxpoint);
        close(fd);
    }

    luncher_log("probe complete");
    return OK;
}

static void luncher_render_first_frames(void)
{
    int i;

    luncher_log("render first frames begin");
    for (i = 0; i < UI_FIRST_FRAME_COUNT; i++) {
        uint32_t idle = lv_timer_handler();
        usleep(idle ? idle * 1000 : 5000);
    }
    luncher_log("render first frames complete");
}

/****************************************************************************
 * 字体初始化函数
 ****************************************************************************/
static void init_fonts(void)
{
    g_misans_normal_11 = &lv_font_montserrat_12;
    g_misans_normal_12 = &lv_font_montserrat_12;
    g_misans_normal_16 = &lv_font_montserrat_16;
}

/****************************************************************************
 * 更新时间定时器回调
 ****************************************************************************/
static void update_time_cb(lv_timer_t *timer)
{
    /* 获取系统实时时间 */
    time_t now;
    struct tm *utc_time;
    struct tm local_time;
    time(&now);
    utc_time = gmtime(&now);
    if (utc_time == NULL) {
        LV_LOG_ERROR("Failed to get UTC time");
        return;
    }
    /* 复制UTC时间到本地时间结构 */
    local_time = *utc_time;
    /* 设置时区偏移量，这里为东八区 (+8小时) */
    local_time.tm_hour += 8;
    /* 调整可能的日期变化 */
    mktime(&local_time);
    /* 添加调试信息，查看获取的时间 */
    LV_LOG_INFO("Current time: %d:%d:%d", local_time.tm_hour, local_time.tm_min, local_time.tm_sec);
    /* 更新时间主题 */
    lv_subject_set_int(&hour_subject, local_time.tm_hour);
    lv_subject_set_int(&minute_subject, local_time.tm_min);
    lv_subject_set_int(&second_subject, local_time.tm_sec);
    lv_subject_set_int(&month_day_subject,
                       ((local_time.tm_mon + 1) * 100) + local_time.tm_mday);
    lv_subject_set_pointer(&week_day_name_subject, (void *)"Beijing");
}

/****************************************************************************
 * 时间观察者回调函数
 ****************************************************************************/
static void time_observer_cb(lv_observer_t *observer, lv_subject_t *subject)
{
    LV_UNUSED(subject);
    lv_obj_t *label = lv_observer_get_target_obj(observer);
    char buf[16];
    lv_snprintf(buf, sizeof(buf), "%02d:%02d:%02d", 
                lv_subject_get_int(&hour_subject), 
                lv_subject_get_int(&minute_subject),
                lv_subject_get_int(&second_subject));
    
    lv_label_set_text(label, buf);
}

/****************************************************************************
 * 日期观察者回调函数
 ****************************************************************************/
static void date_observer_cb(lv_observer_t *observer, lv_subject_t *subject)
{
    LV_UNUSED(subject);
    lv_obj_t *label = lv_observer_get_target_obj(observer);
    char buf[32];
    int month_day = lv_subject_get_int(&month_day_subject);
    lv_snprintf(buf, sizeof(buf), "%s  %02d-%02d",
                (const char *)lv_subject_get_pointer(&week_day_name_subject),
                month_day / 100, month_day % 100);
    
    lv_label_set_text(label, buf);
}

/****************************************************************************
 * 温度观察者回调函数
 ****************************************************************************/
static void temperature_observer_cb(lv_observer_t *observer, lv_subject_t *subject)
{
    LV_UNUSED(subject);
    lv_obj_t *label = lv_observer_get_target_obj(observer);
    /* 获取温度值（存储为10倍值） */
    int temp_value = lv_subject_get_int(&temperature_subject);
    int temp_integer = temp_value / 10;
    int temp_decimal = abs(temp_value % 10);
    char buf[32];
    /* Keep dashboard text ASCII-only for the small SPI LCD font path. */
    if (temp_value >= 0) {
        lv_snprintf(buf, sizeof(buf), "%d.%dC", temp_integer, temp_decimal);
    } else {
        lv_snprintf(buf, sizeof(buf), "-%d.%dC", -temp_integer, temp_decimal);
    }
    /* 根据温度值设置不同的颜色 */
    if (temp_integer < 18) {
        lv_obj_set_style_text_color(label, lv_color_hex(0xE74C3C), 0); // 红色，偏冷
    } else if (temp_integer > 28) {
        lv_obj_set_style_text_color(label, lv_color_hex(0xE74C3C), 0); // 红色，偏热
    } else {
        lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0); // 白色，舒适
    }
    lv_label_set_text(label, buf);
    update_comfort_status();
    LV_LOG_INFO("Temperature displayed: %s", buf);
}

/****************************************************************************
 * 湿度观察者回调函数
 ****************************************************************************/
static void humidity_observer_cb(lv_observer_t *observer, lv_subject_t *subject)
{
    LV_UNUSED(subject);
    lv_obj_t *label = lv_observer_get_target_obj(observer);
    /* 获取湿度值（存储为10倍值） */
    int humi_value = lv_subject_get_int(&humidity_subject);
    int humi_integer = humi_value / 10;
    int humi_decimal = abs(humi_value % 10);
    char buf[32];
    lv_snprintf(buf, sizeof(buf), "%d.%d%%", humi_integer, humi_decimal);
    /* 根据湿度值设置不同的颜色 */
    if (humi_integer < 30) {
        lv_obj_set_style_text_color(label, lv_color_hex(0xE74C3C), 0); // 红色，干燥
    } else if (humi_integer > 70) {
        lv_obj_set_style_text_color(label, lv_color_hex(0xE74C3C), 0); // 红色，潮湿
    } else {
        lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0); // 白色，舒适
    }
    lv_label_set_text(label, buf);
    update_comfort_status();
    LV_LOG_INFO("Humidity displayed: %s", buf);
}

/****************************************************************************
 * 光照观察者回调函数
 ****************************************************************************/
static void light_observer_cb(lv_observer_t *observer, lv_subject_t *subject)
{
    LV_UNUSED(subject);
    lv_obj_t *label = lv_observer_get_target_obj(observer);
    int light_value = lv_subject_get_int(&light_subject);
    int light_integer = light_value / 10;
    int light_decimal = abs(light_value % 10);
    char buf[32];

    if (light_value < 0) {
        lv_snprintf(buf, sizeof(buf), "-- lux");
    } else if (light_integer >= 1000) {
        lv_snprintf(buf, sizeof(buf), "%d lux", light_integer);
    } else {
        lv_snprintf(buf, sizeof(buf), "%d.%d lux",
                    light_integer, light_decimal);
    }

    if (light_integer < 80) {
        lv_obj_set_style_text_color(label, lv_color_hex(0x64B5F6), 0);
    } else if (light_integer < 300) {
        lv_obj_set_style_text_color(label, lv_color_hex(0xFFD166), 0);
    } else {
        lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    }

    lv_label_set_text(label, buf);
    update_comfort_status();
}

/****************************************************************************
 * 加载背景图片函数
 ****************************************************************************/
static lv_obj_t* load_background_image(lv_obj_t *parent)
{
    lv_obj_t *img = lv_image_create(parent);
    const char *bg_path = "/resource/imgs/luncher_mini_bg_new.png";
    if (access(bg_path, F_OK) == 0)
    {
        lv_image_set_src(img, bg_path);
        LV_LOG_INFO("背景图片已从文件加载: %s", bg_path);
    }
    else
    {
        lv_color_t bg_color = lv_color_hex(0x1C2833);
        lv_obj_set_style_bg_color(img, bg_color, 0);
        lv_obj_set_style_bg_opa(img, LV_OPA_COVER, 0);
        LV_LOG_WARN("未找到背景图片文件，使用纯色背景");
    }
    lv_obj_set_size(img, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_pos(img, 0, 0);
    return img;
}

/****************************************************************************
 * 恢复窗口颜色的回调函数
 ****************************************************************************/
static void restore_color_cb(lv_timer_t *timer)
{
    lv_obj_t *win = (lv_obj_t *)lv_timer_get_user_data(timer);
    int i;

    for (i = 0; i < 4; i++) {
        if (win == window[i]) {
            break;
        }
    }

    if (i == 1) {
        lv_obj_set_style_bg_color(win, lv_color_hex(0x174A5B), 0);
    } else if (i == 3) {
        lv_obj_set_style_bg_color(win, lv_color_hex(0x30415A), 0);
    } else {
        lv_obj_set_style_bg_color(win, lv_color_hex(0x142736), 0);
    }

    lv_obj_set_style_bg_opa(win, LV_OPA_90, 0);
    lv_timer_del(timer);
}

/****************************************************************************
 * 创建主界面
 ****************************************************************************/
static void create_main_screen(void)
{
    lv_obj_t *scr = lv_scr_act();
    /* 1. 加载背景图片 */
    bg_img = load_background_image(scr);

    /* 2. 创建主显示区域 */
    lv_obj_t *main_area = lv_obj_create(scr);
    lv_obj_set_size(main_area, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_pos(main_area, 0, 0);
    lv_obj_set_style_bg_color(main_area, lv_color_hex(0x071017), 0);
    lv_obj_set_style_bg_opa(main_area, LV_OPA_80, 0);
    lv_obj_set_style_border_width(main_area, 0, 0);
    lv_obj_set_style_radius(main_area, 0, 0);
    lv_obj_clear_flag(main_area, LV_OBJ_FLAG_SCROLLABLE);

    /* 3. 顶部时间和状态区 */
    lv_obj_t *datetime_area = lv_obj_create(main_area);
    lv_obj_set_size(datetime_area, 196, 72);
    lv_obj_set_pos(datetime_area, 8, 8);
    lv_obj_set_style_bg_color(datetime_area, lv_color_hex(0x10212D), 0);
    lv_obj_set_style_bg_opa(datetime_area, LV_OPA_80, 0);
    lv_obj_set_style_border_width(datetime_area, 0, 0);
    lv_obj_set_style_radius(datetime_area, 8, 0);
    lv_obj_set_style_pad_all(datetime_area, 8, 0);

    time_label = lv_label_create(datetime_area);
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_30, 0);
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(time_label, "--:--:--");
    lv_obj_align(time_label, LV_ALIGN_TOP_LEFT, 0, 0);

    date_label = lv_label_create(datetime_area);
    lv_obj_set_style_text_font(date_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(date_label, lv_color_hex(0xA7BAC8), 0);
    lv_label_set_text(date_label, "Beijing time");
    lv_obj_align(date_label, LV_ALIGN_BOTTOM_LEFT, 2, -2);

    comfort_label = lv_label_create(main_area);
    lv_obj_set_size(comfort_label, 96, 30);
    lv_obj_set_pos(comfort_label, 216, 12);
    lv_label_set_text(comfort_label, "Comfort");
    lv_obj_set_style_text_font(comfort_label, g_misans_normal_16, 0);
    lv_obj_set_style_text_align(comfort_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(comfort_label, lv_color_hex(0x9BE7C4), 0);

    led_status_label = lv_label_create(main_area);
    lv_obj_set_size(led_status_label, 96, 20);
    lv_obj_set_pos(led_status_label, 216, 50);
    lv_label_set_text(led_status_label, "LED OFF");
    lv_obj_set_style_text_font(led_status_label, g_misans_normal_11, 0);
    lv_obj_set_style_text_align(led_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(led_status_label, lv_color_hex(0x8FA6B8), 0);

    /* 4. 中部传感器卡片 */
    const char *card_titles[3] = { "TEMP", "HUMID", "LIGHT" };
    lv_obj_t *cards[3];

    for (int i = 0; i < 3; i++) {
        cards[i] = lv_obj_create(main_area);
        lv_obj_set_size(cards[i], 96, 62);
        lv_obj_set_pos(cards[i], 8 + i * 104, 88);
        lv_obj_set_style_bg_color(cards[i], lv_color_hex(0x142736), 0);
        lv_obj_set_style_bg_opa(cards[i], LV_OPA_90, 0);
        lv_obj_set_style_radius(cards[i], 8, 0);
        lv_obj_set_style_border_width(cards[i], 1, 0);
        lv_obj_set_style_border_color(cards[i], lv_color_hex(0x254559), 0);
        lv_obj_set_style_pad_all(cards[i], 6, 0);

        lv_obj_t *title = lv_label_create(cards[i]);
        lv_label_set_text(title, card_titles[i]);
        lv_obj_set_style_text_font(title, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x7893A5), 0);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);
    }

    window[0] = cards[0];
    temp_label = lv_label_create(cards[0]);
    lv_label_set_text(temp_label, "25.0C");
    lv_obj_set_style_text_font(temp_label, g_misans_normal_16, 0);
    lv_obj_set_style_text_color(temp_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(temp_label, LV_ALIGN_BOTTOM_LEFT, 0, -1);

    humidity_label = lv_label_create(cards[1]);
    lv_label_set_text(humidity_label, "60.0%");
    lv_obj_set_style_text_font(humidity_label, g_misans_normal_16, 0);
    lv_obj_set_style_text_color(humidity_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(humidity_label, LV_ALIGN_BOTTOM_LEFT, 0, -1);

    window[2] = cards[2];
    light_label = lv_label_create(cards[2]);
    lv_label_set_text(light_label, "-- lux");
    lv_obj_set_style_text_font(light_label, g_misans_normal_16, 0);
    lv_obj_set_style_text_color(light_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(light_label, LV_ALIGN_BOTTOM_LEFT, 0, -1);

    /* 4b. 空气质量条 (CO₂ + TVOC)，位于传感器卡片与操作按钮之间 */
    {
        lv_obj_t *air_bar = lv_obj_create(main_area);
        lv_obj_set_size(air_bar, 304, 18);
        lv_obj_set_pos(air_bar, 8, 153);
        lv_obj_set_style_bg_color(air_bar, lv_color_hex(0x142736), 0);
        lv_obj_set_style_bg_opa(air_bar, LV_OPA_90, 0);
        lv_obj_set_style_radius(air_bar, 6, 0);
        lv_obj_set_style_border_width(air_bar, 1, 0);
        lv_obj_set_style_border_color(air_bar, lv_color_hex(0x254559), 0);
        lv_obj_set_style_pad_all(air_bar, 0, 0);

        lv_obj_t *air_title = lv_label_create(air_bar);
        lv_label_set_text(air_title, "AIR");
        lv_obj_set_style_text_font(air_title, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(air_title, lv_color_hex(0x7893A5), 0);
        lv_obj_set_pos(air_title, 6, 2);

        lv_obj_t *co2_title = lv_label_create(air_bar);
        lv_label_set_text(co2_title, "CO2:");
        lv_obj_set_style_text_font(co2_title, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(co2_title, lv_color_hex(0x7893A5), 0);
        lv_obj_set_pos(co2_title, 46, 2);

        co2_label = lv_label_create(air_bar);
        lv_label_set_text(co2_label, "--ppm");
        lv_obj_set_style_text_font(co2_label, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(co2_label, lv_color_hex(0x9BE7C4), 0);
        lv_obj_set_pos(co2_label, 82, 2);

        lv_obj_t *tvoc_title = lv_label_create(air_bar);
        lv_label_set_text(tvoc_title, "TVOC:");
        lv_obj_set_style_text_font(tvoc_title, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(tvoc_title, lv_color_hex(0x7893A5), 0);
        lv_obj_set_pos(tvoc_title, 168, 2);

        tvoc_label = lv_label_create(air_bar);
        lv_label_set_text(tvoc_label, "--ppb");
        lv_obj_set_style_text_font(tvoc_label, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(tvoc_label, lv_color_hex(0x9BE7C4), 0);
        lv_obj_set_pos(tvoc_label, 216, 2);
    }

    /* 5. 底部操作按钮 */
    const char *action_titles[3] = { "Light", "Agent", "Aircon" };
    const char *action_subtitles[3] = { "RGB", "Diagnose", "IR scenes" };

    for (int i = 0; i < 3; i++) {
        lv_obj_t *btn = lv_btn_create(main_area);
        if (i < 2) {
            window[i == 0 ? 1 : 3] = btn;
        }
        lv_obj_set_size(btn, 96, 54);
        lv_obj_set_pos(btn, 8 + i * 104, 174);
        lv_obj_set_style_bg_color(btn,
                                  i == 0 ? lv_color_hex(0x174A5B) :
                                  i == 1 ? lv_color_hex(0x30415A) :
                                           lv_color_hex(0x3E4035),
                                  0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_90, 0);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn,
                                      i == 0 ? lv_color_hex(0x23A7C8) :
                                      i == 1 ? lv_color_hex(0x6C88B8) :
                                               lv_color_hex(0xA6A86C),
                                      0);
        lv_obj_set_style_pad_all(btn, 6, 0);
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(btn);
        lv_label_set_text(title, action_titles[i]);
        lv_obj_set_style_text_font(title, g_misans_normal_16, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

        lv_obj_t *sub = lv_label_create(btn);
        lv_label_set_text(sub, action_subtitles[i]);
        lv_obj_set_style_text_font(sub, g_misans_normal_11, 0);
        lv_obj_set_style_text_color(sub, lv_color_hex(0xB6C7D3), 0);
        lv_obj_align(sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);

#ifdef CONFIG_IR_SCENE_MANAGER
        if (i == 2) {
            lv_obj_add_event_cb(btn, open_aircon_window_cb,
                                LV_EVENT_PRESSED, NULL);
        }
#else
        if (i == 2) {
            lv_obj_add_state(btn, LV_STATE_DISABLED);
        }
#endif
    }

    for (int i = 0; i < 4; i++) {
        if (window[i] != NULL) {
            lv_obj_add_event_cb(window[i], window_click_cb, LV_EVENT_PRESSED,
                                NULL);
        }
    }

    update_led_status_label();
}

/****************************************************************************
 * 按钮点击事件处理
 ****************************************************************************/
static void window_click_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *obj = lv_event_get_target(e);
    if (code == LV_EVENT_PRESSED) {
        for (int i = 0; i < 4; i++) {
            if (obj == window[i]) {
                lv_color_t orig_color = lv_obj_get_style_bg_color(obj, 0);
                lv_color_t bright_color = lv_color_make(
                    LV_MIN(orig_color.red + 30, 255),
                    LV_MIN(orig_color.green + 30, 255),
                    LV_MIN(orig_color.blue + 30, 255)
                );
                lv_obj_set_style_bg_color(obj, bright_color, 0);
                lv_timer_t *timer = lv_timer_create(restore_color_cb, 300, NULL);
                lv_timer_set_user_data(timer, obj);
                lv_timer_set_repeat_count(timer, 1);
                LV_LOG_USER("Window %d clicked", i + 1);
                /* 如果是App 2，显示灯光控制界面 */
                if (i == 1) {
                    destroy_environment_window();
                    create_light_control_window();
                }
                /* 如果是App 4，显示环境管家诊断界面 */
                else if (i == 3) {
                    /* 确保灯光控制窗口已经被关闭 */
                    if (light_window != NULL) {
                        lv_obj_del(light_window);
                        light_window = NULL;
                        light_switch = NULL;
                        red_alert_switch = NULL;
                        brightness_slider = NULL;
                        brightness_label = NULL;
                    }
                    create_environment_window();
                }
                /* 如果是窗口1或窗口3，仅记录点击事件，不显示新窗口 */
                else if (i == 0 || i == 2) {
                    /* 传感器窗口点击事件 */
                    LV_LOG_INFO("Sensor window %d clicked", i + 1);
                }
                break;
            }
        }
    }
}

/****************************************************************************
 * 创建灯光控制窗口
 ****************************************************************************/
static void create_light_control_window(void)
{
    if (light_window != NULL) {
        return; // 窗口已存在
    }

    ensure_led_adapter_initialized();

    /* 计算窗口居中位置 */
    lv_coord_t left = (SCREEN_WIDTH - 292) / 2;
    lv_coord_t top = (SCREEN_HEIGHT - 190) / 2;
    /* 创建窗口 */
    light_window = lv_obj_create(lv_scr_act());
    lv_obj_set_size(light_window, 292, 190);
    lv_obj_set_pos(light_window, left, top);
    /* 设置窗口样式 */
    lv_obj_set_style_bg_color(light_window, lv_color_hex(0x10212D), 0);
    lv_obj_set_style_bg_opa(light_window, LV_OPA_90, 0);
    lv_obj_set_style_radius(light_window, 8, 0);
    lv_obj_set_style_border_width(light_window, 1, 0);
    lv_obj_set_style_border_color(light_window, lv_color_hex(0x23A7C8), 0);
    lv_obj_set_style_pad_all(light_window, 8, 0);
    lv_obj_clear_flag(light_window, LV_OBJ_FLAG_SCROLLABLE);
    /* 创建关闭按钮 - 放在窗口左上角 */
    lv_obj_t *light_close_btn = lv_btn_create(light_window);
    lv_obj_set_size(light_close_btn, 48, 40);
    lv_obj_align(light_close_btn, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(light_close_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_bg_opa(light_close_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(light_close_btn, 4, 0);
    lv_obj_set_style_border_width(light_close_btn, 0, 0);
    lv_obj_t *light_close_btn_label = lv_label_create(light_close_btn);
    lv_label_set_text(light_close_btn_label, "X");
    lv_obj_set_style_text_font(light_close_btn_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(light_close_btn_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(light_close_btn_label);
    lv_obj_add_event_cb(light_close_btn, close_light_window_cb, LV_EVENT_PRESSED, NULL);
    /* 创建标题 */
    lv_obj_t *title = lv_label_create(light_window);
    lv_label_set_text(title, "RGB Light");
    lv_obj_set_style_text_font(title, g_misans_normal_16, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xECF0F1), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 2);
    /* 创建开关 */
    light_switch = lv_switch_create(light_window);
    lv_obj_align(light_switch, LV_ALIGN_TOP_LEFT, 12, 58);
    if (env_housekeeper_led_master_enabled()) {
        lv_obj_add_state(light_switch, LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(light_switch, LV_STATE_CHECKED);
    }
    /* 添加开关事件 */
    lv_obj_add_event_cb(light_switch, light_switch_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    /* 创建开关标签 */
    lv_obj_t *switch_label = lv_label_create(light_window);
    lv_label_set_text(switch_label, "Power");
    lv_obj_set_style_text_font(switch_label, g_misans_normal_16, 0);
    lv_obj_set_style_text_color(switch_label, lv_color_hex(0xD6EAF8), 0);
    lv_obj_align_to(switch_label, light_switch, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    red_alert_switch = lv_switch_create(light_window);
    lv_obj_align(red_alert_switch, LV_ALIGN_TOP_LEFT, 142, 58);
    if (env_housekeeper_red_alert_enabled()) {
        lv_obj_add_state(red_alert_switch, LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(red_alert_switch, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(red_alert_switch, red_alert_switch_event_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *red_alert_label = lv_label_create(light_window);
    lv_label_set_text(red_alert_label, "Red Alert");
    lv_obj_set_style_text_font(red_alert_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(red_alert_label, lv_color_hex(0xFFD6D0), 0);
    lv_obj_align_to(red_alert_label, red_alert_switch,
                    LV_ALIGN_OUT_RIGHT_MID, 6, 0);
    /* 创建亮度滑块 */
    brightness_slider = lv_slider_create(light_window);
    lv_obj_set_width(brightness_slider, 250);
    lv_obj_align(brightness_slider, LV_ALIGN_TOP_MID, 0, 126);
    lv_slider_set_range(brightness_slider, 0, 100);
    lv_slider_set_value(brightness_slider,
                        env_housekeeper_white_brightness_scale(), LV_ANIM_OFF);
    lv_obj_add_event_cb(brightness_slider, brightness_slider_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    /* 创建亮度标签 */
    brightness_label = lv_label_create(light_window);
    char buf[32];
    lv_snprintf(buf, sizeof(buf), "White level: %u%%",
                env_housekeeper_white_brightness_scale());
    lv_label_set_text(brightness_label, buf);
    lv_obj_set_style_text_font(brightness_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(brightness_label, lv_color_hex(0xA7BAC8), 0);
    lv_obj_align_to(brightness_label, brightness_slider, LV_ALIGN_OUT_BOTTOM_MID, 0, 7);
    LV_LOG_USER("Light control window created");
}

/****************************************************************************
 * 灯光开关事件处理
 ****************************************************************************/
static void light_switch_event_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    bool state = lv_obj_has_state(obj, LV_STATE_CHECKED);

    env_housekeeper_set_led_master_enabled(state);
    apply_cached_led_policy();
    LV_LOG_USER("LED master %s", state ? "enabled" : "disabled");
}

static void red_alert_switch_event_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    bool state = lv_obj_has_state(obj, LV_STATE_CHECKED);

    env_housekeeper_set_red_alert_enabled(state);
    apply_cached_led_policy();
    LV_LOG_USER("Red alert %s", state ? "enabled" : "disabled");
}

/****************************************************************************
 * 亮度滑块事件处理
 ****************************************************************************/
static void brightness_slider_event_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    int32_t value = lv_slider_get_value(obj);

    env_housekeeper_set_white_brightness_scale((uint8_t)value);
    apply_cached_led_policy();
    char buf[32];
    lv_snprintf(buf, sizeof(buf), "White level: %ld%%", (long)value);
    lv_label_set_text(brightness_label, buf);
    LV_LOG_USER("White brightness scale set to %ld%%", (long)value);
}

/****************************************************************************
 * 关闭灯光控制窗口
 ****************************************************************************/
static void close_light_window_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    if (light_window != NULL) {
        /* 删除灯光控制窗口 */
        lv_obj_del(light_window);
        light_window = NULL;
        light_switch = NULL;
        red_alert_switch = NULL;
        brightness_slider = NULL;
        brightness_label = NULL;
        destroy_environment_window();
        LV_LOG_USER("Light control window closed, returned to main screen");
    }
}

/****************************************************************************
 * 环境诊断窗口
 ****************************************************************************/
static void destroy_environment_window(void)
{
    if (env_update_timer != NULL) {
        lv_timer_del(env_update_timer);
        env_update_timer = NULL;
    }

    if (env_window != NULL) {
        lv_obj_del(env_window);
        env_window = NULL;
    }

    env_summary_label = NULL;
    env_readings_label = NULL;
    env_action_label = NULL;
}

static void set_label_text_or_dash(lv_obj_t *label, const char *text)
{
    if (label != NULL) {
        lv_label_set_text(label, text != NULL ? text : "--");
    }
}

static void update_environment_window(bool auto_led)
{
    struct env_diagnosis_s diag;
    const struct env_sample_s *sample;
    const char *light = "unknown";
    const char *comfort = "unknown";
    char summary[96];
    char temp[24];
    char humi[24];
    char lux[24];
    char ir[24];
    char prox[24];
    char co2[24];
    char tvoc[24];
    char readings[192];
    char action[96];
    int ret;

    if (env_window == NULL) {
        return;
    }

    if (!sensor_snapshot_copy(&diag, &ret)) {
        set_label_text_or_dash(env_summary_label, "Waiting for sensor data...");
        return;
    }
    sample = &diag.sample;

    if (auto_led) {
        env_housekeeper_set_led_master_enabled(true);
        env_housekeeper_set_red_alert_enabled(true);
        diag.recommended_color = env_housekeeper_recommended_color(sample);
        diag.led_ret = env_housekeeper_set_rgb(diag.recommended_color);
        sync_led_state_from_env(diag.recommended_color, diag.led_ret);
    }

    if (sample->ltr553.has_light) {
        light = env_housekeeper_light_level(sample->ltr553.light.light);
    }

    if (sample->shtc3.has_temp && sample->shtc3.has_humi) {
        comfort = env_housekeeper_comfort_level(
            sample->shtc3.temp.temperature, sample->shtc3.humi.humidity);
    }

    if (sample->ltr553.has_light && strcmp(light, "dark") == 0) {
        lv_snprintf(summary, sizeof(summary),
                    "Dark room. %s light suggested.",
                    env_housekeeper_color_name(diag.recommended_color));
    } else if (strcmp(comfort, "hot") == 0) {
        lv_snprintf(summary, sizeof(summary),
                    "Hot environment. Cooling alert.");
    } else if (strcmp(comfort, "dry") == 0) {
        lv_snprintf(summary, sizeof(summary),
                    "Dry environment. Humidity alert.");
    } else if (ret == OK) {
        lv_snprintf(summary, sizeof(summary),
                    "Environment looks comfortable.");
    } else {
        lv_snprintf(summary, sizeof(summary),
                    "Waiting for sensor data. ret=%d", ret);
    }

    if (sample->shtc3.has_temp) {
        lv_snprintf(temp, sizeof(temp), "%.1fC",
                    sample->shtc3.temp.temperature);
    } else {
        lv_snprintf(temp, sizeof(temp), "--");
    }

    if (sample->shtc3.has_humi) {
        lv_snprintf(humi, sizeof(humi), "%.1f%%",
                    sample->shtc3.humi.humidity);
    } else {
        lv_snprintf(humi, sizeof(humi), "--");
    }

    if (sample->ltr553.has_light) {
        lv_snprintf(lux, sizeof(lux), "%.1f",
                    sample->ltr553.light.light);
        lv_snprintf(ir, sizeof(ir), "%.1f",
                    sample->ltr553.light.ir);
    } else {
        lv_snprintf(lux, sizeof(lux), "--");
        lv_snprintf(ir, sizeof(ir), "--");
    }

    if (sample->ltr553.has_prox) {
        lv_snprintf(prox, sizeof(prox), "%.1fcm",
                    sample->ltr553.prox.proximity);
    } else {
        lv_snprintf(prox, sizeof(prox), "--");
    }

    format_sgp30_readings(&sample->sgp30, co2, sizeof(co2),
                          tvoc, sizeof(tvoc));

    lv_snprintf(readings, sizeof(readings),
                "T:%s  H:%s\nLux:%s  IR:%s\nProx:%s\nCO2:%s  TVOC:%s",
                temp, humi, lux, ir, prox, co2, tvoc);

    lv_snprintf(action, sizeof(action),
                "Light:%s  Comfort:%s\nLED:%s #%06" PRIx32 " %s",
                light, comfort,
                env_housekeeper_color_name(diag.recommended_color),
                diag.recommended_color,
                auto_led ? "applied" : "suggested");

    set_label_text_or_dash(env_summary_label, summary);
    set_label_text_or_dash(env_readings_label, readings);
    set_label_text_or_dash(env_action_label, action);
}

static void update_environment_diagnosis_cb(lv_timer_t *timer)
{
    LV_UNUSED(timer);
    update_environment_window(false);
}

static void environment_auto_led_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    update_environment_window(true);
}

static void close_environment_window_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    destroy_environment_window();
    LV_LOG_USER("Environment window closed");
}

#ifdef CONFIG_IR_SCENE_MANAGER
static void aircon_set_send_feedback_locked(
    enum aircon_send_feedback_e feedback, uint32_t id, int rc)
{
    aircon_send_feedback = feedback;
    aircon_send_feedback_id = id;
    aircon_send_feedback_rc = rc;
    aircon_snapshot_dirty = true;
}

static void aircon_request_locked(int op, uint32_t id)
{
    aircon_pending_op = op;
    aircon_pending_id = id;
    pthread_cond_signal(&aircon_cond);
}

static void *aircon_worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        int op;
        uint32_t id;
        struct ir_scene_metadata_s metadata;
        struct ir_scene_snapshot_s new_snapshot;
        struct ir_scene_send_result_s result = {0};
        bool have_snapshot = false;
        int rc = 0;

        pthread_mutex_lock(&aircon_lock);
        while (aircon_pending_op == AIRCON_UI_NONE && !aircon_worker_stop) {
            pthread_cond_wait(&aircon_cond, &aircon_lock);
        }
        if (aircon_worker_stop) {
            pthread_mutex_unlock(&aircon_lock);
            return NULL;
        }
        op = aircon_pending_op;
        id = aircon_pending_id;
        metadata = aircon_learn_metadata;
        aircon_pending_op = AIRCON_UI_NONE;
        if (op == AIRCON_UI_SEND) {
            aircon_set_send_feedback_locked(
                AIRCON_SEND_FEEDBACK_SENDING, id, -EINPROGRESS);
        }
        pthread_mutex_unlock(&aircon_lock);

        if (op == AIRCON_UI_REFRESH) {
            rc = ir_scene_manager_get_snapshot(&new_snapshot);
            have_snapshot = rc == 0;
        } else if (op == AIRCON_UI_SEND) {
            enum ir_scene_selector_e selector = IR_SCENE_BY_ID;
            if (id == UINT32_MAX) selector = IR_SCENE_DEFAULT_ON;
            else if (id == UINT32_MAX - 1) selector = IR_SCENE_OFF;
            else if (id == UINT32_MAX - 2) selector = IR_SCENE_AUTO_COOL;
            rc = ir_scene_manager_send(selector,
                                       selector == IR_SCENE_BY_ID ? id : 0,
                                       &result);
            if (rc == 0 && !result.sent) rc = -EIO;
            syslog(rc == 0 ? LOG_INFO : LOG_WARNING,
                   "[aircon_ui] send complete requested=%lu sent=%lu ack=%d rc=%d\n",
                   (unsigned long)id, (unsigned long)result.scene_id,
                   result.sent ? 1 : 0, rc);
        } else if (op == AIRCON_UI_LEARN) {
            rc = ir_scene_manager_learn_begin(&metadata);
        } else if (op == AIRCON_UI_CANCEL) {
            rc = ir_scene_manager_learn_cancel();
        } else if (op == AIRCON_UI_SET_DEFAULT) {
            rc = ir_scene_manager_set_default(id);
        } else if (op == AIRCON_UI_SET_AUTO_COOL) {
            rc = ir_scene_manager_set_auto_cooling(id);
        } else if (op == AIRCON_UI_DELETE) {
            rc = ir_scene_manager_delete_scene(id);
        }

        if (!have_snapshot && op != AIRCON_UI_REFRESH &&
            ir_scene_manager_get_snapshot(&new_snapshot) == 0) {
            have_snapshot = true;
        }

        pthread_mutex_lock(&aircon_lock);
        aircon_last_rc = rc;
        if (op == AIRCON_UI_SEND) {
            if (rc == 0 && result.sent) {
                aircon_send_feedback = AIRCON_SEND_FEEDBACK_SENT;
                aircon_send_feedback_id = result.scene_id;
            } else {
                aircon_send_feedback = AIRCON_SEND_FEEDBACK_FAILED;
                aircon_send_feedback_id = id;
            }
            aircon_send_feedback_rc = rc;
        }
        if (have_snapshot) {
            aircon_snapshot = new_snapshot;
        }
        aircon_snapshot_dirty = true;
        pthread_mutex_unlock(&aircon_lock);
    }
}

static void aircon_start_worker(void)
{
    pthread_mutex_lock(&aircon_lock);
    if (!aircon_worker_started) {
        aircon_worker_stop = false;
        aircon_worker_started = pthread_create(&aircon_worker_thread, NULL,
                                               aircon_worker_main, NULL) == 0;
        if (aircon_worker_started) {
            aircon_request_locked(AIRCON_UI_REFRESH, 0);
        }
    }
    pthread_mutex_unlock(&aircon_lock);
}

static bool aircon_queue(int op, uint32_t id)
{
    bool accepted = false;

    aircon_start_worker();
    pthread_mutex_lock(&aircon_lock);
    if (aircon_pending_op == AIRCON_UI_NONE ||
        (aircon_pending_op == AIRCON_UI_REFRESH &&
         op != AIRCON_UI_REFRESH)) {
        if (op == AIRCON_UI_SEND) {
            aircon_set_send_feedback_locked(
                AIRCON_SEND_FEEDBACK_QUEUED, id, -EINPROGRESS);
        } else if (op != AIRCON_UI_REFRESH) {
            aircon_set_send_feedback_locked(AIRCON_SEND_FEEDBACK_NONE, 0, 0);
        }
        aircon_request_locked(op, id);
        accepted = true;
    } else if (op == AIRCON_UI_SEND) {
        aircon_set_send_feedback_locked(
            AIRCON_SEND_FEEDBACK_BUSY, id, -EBUSY);
    }
    pthread_mutex_unlock(&aircon_lock);
    return accepted;
}

static void aircon_row_cb(lv_event_t *e)
{
    aircon_selected_id = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (aircon_selected_label) {
        char text[48];
        lv_snprintf(text, sizeof(text), "Selected: %lu",
                    (unsigned long)aircon_selected_id);
        lv_label_set_text(aircon_selected_label, text);
    }
}

static void aircon_send_cb(lv_event_t *e)
{
    (void)e;
    if (!aircon_selected_id) {
        pthread_mutex_lock(&aircon_lock);
        aircon_set_send_feedback_locked(
            AIRCON_SEND_FEEDBACK_SELECT_SCENE, 0, -EINVAL);
        pthread_mutex_unlock(&aircon_lock);
        syslog(LOG_WARNING, "[aircon_ui] send rejected: no scene selected\n");
        return;
    }

    bool queued = aircon_queue(AIRCON_UI_SEND, aircon_selected_id);
    if (queued) {
        syslog(LOG_INFO, "[aircon_ui] send queued scene=%lu\n",
               (unsigned long)aircon_selected_id);
    } else {
        syslog(LOG_WARNING, "[aircon_ui] send busy scene=%lu\n",
               (unsigned long)aircon_selected_id);
    }
}

static void aircon_close_dialog(void)
{
    if (aircon_dialog) {
        lv_obj_del(aircon_dialog);
        aircon_dialog = NULL;
        memset(aircon_learn_labels, 0, sizeof(aircon_learn_labels));
    }
}

static void aircon_default_cb(lv_event_t *e)
{
    (void)e;
    if (aircon_selected_id) aircon_queue(AIRCON_UI_SET_DEFAULT, aircon_selected_id);
}

static void aircon_auto_cool_cb(lv_event_t *e)
{
    (void)e;
    if (aircon_selected_id) aircon_queue(AIRCON_UI_SET_AUTO_COOL, aircon_selected_id);
}

static void aircon_delete_cb(lv_event_t *e)
{
    (void)e;
    if (aircon_selected_id) aircon_queue(AIRCON_UI_DELETE, aircon_selected_id);
    aircon_close_dialog();
}

static void aircon_default_manage_cb(lv_event_t *e)
{
    (void)e;
    aircon_default_cb(e);
    aircon_close_dialog();
}

static void aircon_auto_manage_cb(lv_event_t *e)
{
    (void)e;
    aircon_auto_cool_cb(e);
    aircon_close_dialog();
}

static void aircon_manage_cancel_cb(lv_event_t *e)
{
    (void)e;
    aircon_close_dialog();
}

static void aircon_manage_cb(lv_event_t *e)
{
    (void)e;
    if (aircon_dialog || !aircon_window) return;
    aircon_dialog = lv_obj_create(aircon_window);
    lv_obj_set_size(aircon_dialog, 304, 104);
    lv_obj_center(aircon_dialog);
    lv_obj_set_style_bg_color(aircon_dialog, lv_color_hex(0x10212D), 0);
    const char *names[4] = { "Default", "Auto Cool", "Delete", "Cancel" };
    lv_event_cb_t cbs[4] = { aircon_default_manage_cb, aircon_auto_manage_cb,
                             aircon_delete_cb, NULL };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *btn = lv_btn_create(aircon_dialog);
        lv_obj_set_size(btn, 68, 40);
        lv_obj_set_pos(btn, 3 + i * 73, 36);
        lv_obj_add_event_cb(btn, cbs[i] ? cbs[i] : aircon_manage_cancel_cb,
                            LV_EVENT_PRESSED, NULL);
        lv_obj_t *label = lv_label_create(btn);
        lv_label_set_text(label, names[i]);
        lv_obj_center(label);
    }
    lv_obj_t *title = lv_label_create(aircon_dialog);
    lv_label_set_text(title, "Manage selected scene");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);
}

static void aircon_learn_label_update(void)
{
    static const char *modes[] = { "Off", "Auto", "Cool", "Dry", "Fan", "Heat" };
    static const char *fans[] = { "Auto", "Low", "Med", "High" };
    static const char *swings[] = { "Fixed", "Vert", "Horiz", "Both" };
    char text[32];
    if (!aircon_learn_labels[0]) return;
    lv_snprintf(text, sizeof(text), "Mode %s", modes[aircon_learn_metadata.mode]);
    lv_label_set_text(aircon_learn_labels[0], text);
    lv_snprintf(text, sizeof(text), "Temp %dC", aircon_learn_metadata.temperature_c);
    lv_label_set_text(aircon_learn_labels[1], text);
    lv_snprintf(text, sizeof(text), "Fan %s", fans[aircon_learn_metadata.fan]);
    lv_label_set_text(aircon_learn_labels[2], text);
    lv_snprintf(text, sizeof(text), "Swing %s", swings[aircon_learn_metadata.swing]);
    lv_label_set_text(aircon_learn_labels[3], text);
    lv_label_set_text(aircon_learn_labels[4],
                      aircon_learn_metadata.anti_direct_blow ? "Anti On" : "Anti Off");
    lv_label_set_text(aircon_learn_labels[5],
                      aircon_learn_metadata.is_off ? "Power Off" : "Power On");
}

static void aircon_learn_option_cb(lv_event_t *e)
{
    int option = (int)(uintptr_t)lv_event_get_user_data(e);
    if (option == 0) {
        aircon_learn_metadata.mode++;
        if (aircon_learn_metadata.mode > IR_SCENE_MODE_HEAT)
            aircon_learn_metadata.mode = IR_SCENE_MODE_AUTO;
    } else if (option == 1) {
        aircon_learn_metadata.temperature_c++;
        if (aircon_learn_metadata.temperature_c > 30)
            aircon_learn_metadata.temperature_c = 16;
    } else if (option == 2) {
        aircon_learn_metadata.fan =
            (aircon_learn_metadata.fan + 1) % (IR_SCENE_FAN_HIGH + 1);
    } else if (option == 3) {
        aircon_learn_metadata.swing =
            (aircon_learn_metadata.swing + 1) % (IR_SCENE_SWING_BOTH + 1);
    } else if (option == 4) {
        aircon_learn_metadata.anti_direct_blow ^= 1;
    } else {
        aircon_learn_metadata.is_off ^= 1;
        aircon_learn_metadata.mode = aircon_learn_metadata.is_off ?
                                     IR_SCENE_MODE_OFF : IR_SCENE_MODE_COOL;
    }
    aircon_learn_label_update();
}

static void aircon_learn_start_cb(lv_event_t *e)
{
    (void)e;
    aircon_queue(AIRCON_UI_LEARN, 0);
    aircon_close_dialog();
}

static void aircon_dialog_cancel_cb(lv_event_t *e)
{
    (void)e;
    aircon_close_dialog();
}

static void aircon_learn_cb(lv_event_t *e)
{
    (void)e;
    pthread_mutex_lock(&aircon_lock);
    bool learning = aircon_snapshot.learning != 0;
    pthread_mutex_unlock(&aircon_lock);
    if (learning) {
        aircon_queue(AIRCON_UI_CANCEL, 0);
        return;
    }
    if (aircon_dialog || !aircon_window) return;
    memset(&aircon_learn_metadata, 0, sizeof(aircon_learn_metadata));
    aircon_learn_metadata.mode = IR_SCENE_MODE_COOL;
    aircon_learn_metadata.temperature_c = 26;
    aircon_learn_metadata.fan = IR_SCENE_FAN_AUTO;
    aircon_learn_metadata.swing = IR_SCENE_SWING_OFF;

    aircon_dialog = lv_obj_create(aircon_window);
    lv_obj_set_size(aircon_dialog, 308, 190);
    lv_obj_center(aircon_dialog);
    lv_obj_set_style_bg_color(aircon_dialog, lv_color_hex(0x10212D), 0);
    for (int i = 0; i < 6; i++) {
        lv_obj_t *btn = lv_btn_create(aircon_dialog);
        lv_obj_set_size(btn, 92, 40);
        lv_obj_set_pos(btn, 2 + (i % 3) * 98, 24 + (i / 3) * 46);
        lv_obj_add_event_cb(btn, aircon_learn_option_cb, LV_EVENT_PRESSED,
                            (void *)(uintptr_t)i);
        aircon_learn_labels[i] = lv_label_create(btn);
        lv_obj_center(aircon_learn_labels[i]);
    }
    lv_obj_t *start = lv_btn_create(aircon_dialog);
    lv_obj_set_size(start, 138, 42);
    lv_obj_set_pos(start, 4, 118);
    lv_obj_add_event_cb(start, aircon_learn_start_cb, LV_EVENT_PRESSED, NULL);
    lv_label_set_text(lv_label_create(start), "Start learning");
    lv_obj_center(lv_obj_get_child(start, 0));
    lv_obj_t *cancel = lv_btn_create(aircon_dialog);
    lv_obj_set_size(cancel, 138, 42);
    lv_obj_set_pos(cancel, 150, 118);
    lv_obj_add_event_cb(cancel, aircon_dialog_cancel_cb, LV_EVENT_PRESSED, NULL);
    lv_label_set_text(lv_label_create(cancel), "Cancel");
    lv_obj_center(lv_obj_get_child(cancel, 0));
    aircon_learn_label_update();
}

static void aircon_ui_update_cb(lv_timer_t *timer)
{
    static unsigned int refresh_divider;
    (void)timer;
    bool dirty;
    int last_rc;
    enum aircon_send_feedback_e send_feedback;
    uint32_t send_feedback_id;
    int send_feedback_rc;
    struct ir_scene_snapshot_s snapshot;
    pthread_mutex_lock(&aircon_lock);
    dirty = aircon_snapshot_dirty;
    snapshot = aircon_snapshot;
    last_rc = aircon_last_rc;
    send_feedback = aircon_send_feedback;
    send_feedback_id = aircon_send_feedback_id;
    send_feedback_rc = aircon_send_feedback_rc;
    aircon_snapshot_dirty = false;
    pthread_mutex_unlock(&aircon_lock);
    if (++refresh_divider >= 4) {
        refresh_divider = 0;
        aircon_queue(AIRCON_UI_REFRESH, 0);
    }
    if (!dirty || !aircon_window) return;

    if (aircon_status_label) {
        const char *state = snapshot.state == IR_SCENE_SERVICE_LEARNING ?
                            "Learning: press remote" :
                            snapshot.state == IR_SCENE_SERVICE_SENDING ?
                            "Sending" :
                            snapshot.state == IR_SCENE_SERVICE_ERROR ?
                            "Error" : "Ready";
        int display_rc = last_rc < 0 ? last_rc : snapshot.last_operation_rc;
        char status[96];

        if (send_feedback == AIRCON_SEND_FEEDBACK_SELECT_SCENE) {
            lv_snprintf(status, sizeof(status), "Select a scene  rc=%d",
                        send_feedback_rc);
        } else if (send_feedback == AIRCON_SEND_FEEDBACK_QUEUED) {
            lv_snprintf(status, sizeof(status), "Queued scene=%lu",
                        (unsigned long)send_feedback_id);
        } else if (send_feedback == AIRCON_SEND_FEEDBACK_BUSY) {
            lv_snprintf(status, sizeof(status), "Busy scene=%lu rc=%d",
                        (unsigned long)send_feedback_id, send_feedback_rc);
        } else if (send_feedback == AIRCON_SEND_FEEDBACK_SENDING) {
            lv_snprintf(status, sizeof(status), "Sending scene=%lu",
                        (unsigned long)send_feedback_id);
        } else if (send_feedback == AIRCON_SEND_FEEDBACK_SENT) {
            lv_snprintf(status, sizeof(status), "Sent scene=%lu rc=%d",
                        (unsigned long)send_feedback_id, send_feedback_rc);
        } else if (send_feedback == AIRCON_SEND_FEEDBACK_FAILED) {
            lv_snprintf(status, sizeof(status), "Send failed scene=%lu rc=%d",
                        (unsigned long)send_feedback_id, send_feedback_rc);
        } else {
            lv_snprintf(status, sizeof(status), "%s  rc=%ld  scenes=%u",
                        state, (long)display_rc, snapshot.scene_count);
        }
        lv_label_set_text(aircon_status_label, status);
    }
    if (!aircon_list) return;
    lv_obj_clean(aircon_list);
    for (uint16_t i = 0; i < snapshot.scene_count; i++) {
        lv_obj_t *row = lv_btn_create(aircon_list);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, 40);
        lv_obj_add_event_cb(row, aircon_row_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)snapshot.scenes[i].id);
        lv_obj_t *label = lv_label_create(row);
        lv_label_set_text(label, snapshot.scenes[i].name);
        lv_obj_center(label);
    }
}

static void close_aircon_window_cb(lv_event_t *e)
{
    (void)e;
    if (aircon_ui_timer) {
        lv_timer_del(aircon_ui_timer);
        aircon_ui_timer = NULL;
    }
    if (aircon_window) {
        aircon_close_dialog();
        lv_obj_del(aircon_window);
        aircon_window = NULL;
        aircon_list = NULL;
        aircon_status_label = NULL;
        aircon_selected_label = NULL;
        aircon_selected_id = 0;
    }
}

static void aircon_worker_shutdown(void)
{
    if (!aircon_worker_started) {
        return;
    }

    pthread_mutex_lock(&aircon_lock);
    aircon_worker_stop = true;
    pthread_cond_signal(&aircon_cond);
    pthread_mutex_unlock(&aircon_lock);
    pthread_join(aircon_worker_thread, NULL);
    aircon_worker_started = false;
}

static void create_aircon_window(void)
{
    lv_obj_t *back;
    lv_obj_t *btn;
    aircon_start_worker();
    if (aircon_window) return;

    aircon_window = lv_obj_create(lv_scr_act());
    lv_obj_set_size(aircon_window, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_pos(aircon_window, 0, 0);
    lv_obj_set_style_bg_color(aircon_window, lv_color_hex(0x071017), 0);
    lv_obj_set_style_radius(aircon_window, 0, 0);
    lv_obj_set_style_pad_all(aircon_window, 6, 0);
    lv_obj_clear_flag(aircon_window, LV_OBJ_FLAG_SCROLLABLE);

    back = lv_btn_create(aircon_window);
    lv_obj_set_size(back, 56, 40);
    lv_obj_set_pos(back, 2, 2);
    lv_obj_add_event_cb(back, close_aircon_window_cb, LV_EVENT_PRESSED, NULL);
    lv_label_set_text(lv_label_create(back), "Back");
    lv_obj_center(lv_obj_get_child(back, 0));

    lv_obj_t *title = lv_label_create(aircon_window);
    lv_label_set_text(title, "Aircon scenes");
    lv_obj_set_pos(title, 68, 10);
    lv_obj_set_style_text_font(title, g_misans_normal_16, 0);

    aircon_status_label = lv_label_create(aircon_window);
    lv_label_set_text(aircon_status_label, "Loading");
    lv_obj_set_pos(aircon_status_label, 6, 44);
    lv_obj_set_width(aircon_status_label, 306);

    aircon_list = lv_list_create(aircon_window);
    lv_obj_set_size(aircon_list, 308, 104);
    lv_obj_set_pos(aircon_list, 6, 64);

    aircon_selected_label = lv_label_create(aircon_window);
    lv_label_set_text(aircon_selected_label, "Selected: none");
    lv_obj_set_pos(aircon_selected_label, 6, 172);

    const char *labels[3] = { "Send", "Learn", "Manage" };
    lv_event_cb_t callbacks[3] = { aircon_send_cb, aircon_learn_cb,
                                   aircon_manage_cb };
    for (int i = 0; i < 3; i++) {
        btn = lv_btn_create(aircon_window);
        lv_obj_set_size(btn, 96, 42);
        lv_obj_set_pos(btn, 6 + i * 104, 190);
        lv_obj_add_event_cb(btn, callbacks[i], LV_EVENT_PRESSED, NULL);
        lv_label_set_text(lv_label_create(btn), labels[i]);
        lv_obj_center(lv_obj_get_child(btn, 0));
    }
    aircon_ui_timer = lv_timer_create(aircon_ui_update_cb, 250, NULL);
    aircon_ui_update_cb(aircon_ui_timer);
}

static void open_aircon_window_cb(lv_event_t *e)
{
    (void)e;
    destroy_environment_window();
    if (light_window) {
        lv_obj_del(light_window);
        light_window = NULL;
        light_switch = NULL;
        red_alert_switch = NULL;
        brightness_slider = NULL;
        brightness_label = NULL;
    }
    create_aircon_window();
}
#endif

static void create_environment_window(void)
{
    if (env_window != NULL) {
        return;
    }

    lv_coord_t left = (SCREEN_WIDTH - 292) / 2;
    lv_coord_t top = (SCREEN_HEIGHT - 210) / 2;

    env_window = lv_obj_create(lv_scr_act());
    lv_obj_set_size(env_window, 292, 210);
    lv_obj_set_pos(env_window, left, top);
    lv_obj_set_style_bg_color(env_window, lv_color_hex(0x10212D), 0);
    lv_obj_set_style_bg_opa(env_window, LV_OPA_90, 0);
    lv_obj_set_style_radius(env_window, 8, 0);
    lv_obj_set_style_border_width(env_window, 1, 0);
    lv_obj_set_style_border_color(env_window, lv_color_hex(0x6C88B8), 0);
    lv_obj_set_style_pad_all(env_window, 8, 0);
    lv_obj_clear_flag(env_window, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *close_btn = lv_btn_create(env_window);
    lv_obj_set_size(close_btn, 48, 40);
    lv_obj_align(close_btn, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(close_btn, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_radius(close_btn, 4, 0);
    lv_obj_t *close_label = lv_label_create(close_btn);
    lv_label_set_text(close_label, "X");
    lv_obj_set_style_text_font(close_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(close_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(close_label);
    lv_obj_add_event_cb(close_btn, close_environment_window_cb,
                        LV_EVENT_PRESSED, NULL);

    lv_obj_t *auto_btn = lv_btn_create(env_window);
    lv_obj_set_size(auto_btn, 72, 40);
    lv_obj_align(auto_btn, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(auto_btn, lv_color_hex(0x2E7D6B), 0);
    lv_obj_set_style_radius(auto_btn, 4, 0);
    lv_obj_t *auto_label = lv_label_create(auto_btn);
    lv_label_set_text(auto_label, "Auto");
    lv_obj_set_style_text_font(auto_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(auto_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(auto_label);
    lv_obj_add_event_cb(auto_btn, environment_auto_led_cb,
                        LV_EVENT_PRESSED, NULL);

    lv_obj_t *title_label = lv_label_create(env_window);
    lv_label_set_text(title_label, "Environment");
    lv_obj_set_style_text_font(title_label, g_misans_normal_16, 0);
    lv_obj_set_style_text_color(title_label, lv_color_hex(0xECF0F1), 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 10);

    env_summary_label = lv_label_create(env_window);
    lv_label_set_long_mode(env_summary_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(env_summary_label, 266);
    lv_obj_set_style_text_font(env_summary_label, g_misans_normal_12, 0);
    lv_obj_set_style_text_color(env_summary_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(env_summary_label, LV_ALIGN_TOP_LEFT, 5, 48);

    env_readings_label = lv_label_create(env_window);
    lv_label_set_long_mode(env_readings_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(env_readings_label, 266);
    lv_obj_set_style_text_font(env_readings_label, g_misans_normal_11, 0);
    lv_obj_set_style_text_color(env_readings_label, lv_color_hex(0xD6EAF8), 0);
    lv_obj_align(env_readings_label, LV_ALIGN_TOP_LEFT, 5, 88);

    env_action_label = lv_label_create(env_window);
    lv_label_set_long_mode(env_action_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(env_action_label, 266);
    lv_obj_set_style_text_font(env_action_label, g_misans_normal_11, 0);
    lv_obj_set_style_text_color(env_action_label, lv_color_hex(0xABEBC6), 0);
    lv_obj_align(env_action_label, LV_ALIGN_TOP_LEFT, 5, 152);

    set_label_text_or_dash(env_summary_label, "Reading sensors...");
    set_label_text_or_dash(env_readings_label, "--");
    set_label_text_or_dash(env_action_label, "--");

    update_environment_window(false);
    env_update_timer = lv_timer_create(update_environment_diagnosis_cb, 500,
                                       NULL);
    if (env_update_timer != NULL) {
        lv_timer_set_repeat_count(env_update_timer, -1);
    }

    LV_LOG_USER("Environment window created");
}

/****************************************************************************
 * 前台UI主循环。会占用当前任务；CLI默认使用后台启动。
 ****************************************************************************/
static int luncher_foreground_main(int argc, FAR char *argv[])
{
    lv_nuttx_dsc_t info;
    lv_nuttx_result_t result;

    (void)argc;
    (void)argv;

    nxmutex_lock(&g_luncher_lock);
    luncher_clear_stale_state_locked();
    if (g_luncher_running && g_luncher_pid != getpid()) {
        nxmutex_unlock(&g_luncher_lock);
        printf("luncher_mini: already running pid=%d\n",
               g_luncher_pid);
        return -EBUSY;
    }
    g_luncher_running = true;
    g_luncher_pid = getpid();
    nxmutex_unlock(&g_luncher_lock);
    luncher_log("full UI start pid=%d", getpid());

    if (lv_is_initialized()) {
        printf("luncher_mini: LVGL was initialized without active UI; "
               "resetting\n");
        luncher_log("reset stale LVGL before full UI");
        lv_deinit();
    }

    if (wait_for_device(LCD_DEVICE_PATH, UI_INIT_RETRY_COUNT,
                        UI_INIT_RETRY_DELAY_US) < 0) {
        LV_LOG_ERROR("LCD device %s is not ready", LCD_DEVICE_PATH);
        printf("luncher_mini: LCD device %s is not ready\n",
               LCD_DEVICE_PATH);
        luncher_log("full UI failed: lcd %s not ready", LCD_DEVICE_PATH);
        luncher_cleanup_lvgl(NULL);
        return -ENODEV;
    }

    #ifdef NEED_BOARDINIT
        boardctl(BOARDIOC_INIT, 0);
    #endif
    /* LVGL初始化 */
    lv_init();
    #ifdef CONFIG_LV_USE_NUTTX_LIBUV
        uv_loop_t ui_loop;
        lv_memzero(&ui_loop, sizeof(ui_loop));
    #endif
    /* NuttX后端初始化 */
    if (luncher_init_lvgl_backend(&info, &result) < 0) {
        LV_LOG_ERROR("LVGL initialization failed");
        printf("luncher_mini: LVGL initialization failed\n");
        luncher_cleanup_lvgl(&result);
        return -ENODEV;
    }

    /* 初始化中文支持字体 */
    init_fonts();
    luncher_log("fonts initialized");
    /* 创建界面 */
    create_main_screen();
    luncher_log("main screen created");
    /* 初始化时间和日期主题 */
    lv_subject_init_int(&hour_subject, 0);
    lv_subject_init_int(&minute_subject, 0);
    lv_subject_init_int(&second_subject, 0);
    static const char *default_day = "Sunday";
    static const char *default_month = "January";
    lv_subject_init_pointer(&week_day_name_subject, (void *)default_day);
    lv_subject_init_int(&month_day_subject, 1);
    lv_subject_init_pointer(&month_name_subject, (void *)default_month);
    /* 为时间和日期标签添加观察者 */
    lv_subject_add_observer_obj(&hour_subject, time_observer_cb, time_label, NULL);
    lv_subject_add_observer_obj(&minute_subject, time_observer_cb, time_label, NULL);
    lv_subject_add_observer_obj(&second_subject, time_observer_cb, time_label, NULL);
    lv_subject_add_observer_obj(&week_day_name_subject, date_observer_cb, date_label, NULL);
    lv_subject_add_observer_obj(&month_day_subject, date_observer_cb, date_label, NULL);
    lv_subject_add_observer_obj(&month_name_subject, date_observer_cb, date_label, NULL);
    /* 立即更新一次时间和日期 */
    update_time_cb(NULL);
    luncher_log("time initialized");
    /* 传感器相关初始化 */
    /* 初始化传感器主题 */
    lv_subject_init_int(&temperature_subject, 250);  // 默认25.0C
    lv_subject_init_int(&humidity_subject, 600);     // 默认60.0%
    lv_subject_init_int(&light_subject, -1);         // 等待光照数据
    lv_subject_init_int(&prox_subject, -1);          // 等待接近数据
    /* 为传感器标签添加观察者 */
    lv_subject_add_observer_obj(&temperature_subject, temperature_observer_cb, temp_label, NULL);
    lv_subject_add_observer_obj(&humidity_subject, humidity_observer_cb, humidity_label, NULL);
    lv_subject_add_observer_obj(&light_subject, light_observer_cb, light_label, NULL);
    /* 接近数据仍由环境管家使用，主界面不单独显示。 */
    if (sensor_worker_start() < 0) {
        LV_LOG_ERROR("Failed to start sensor snapshot worker");
        luncher_log("sensor worker start failed");
    } else {
        luncher_log("sensor snapshot worker started");
    }
    luncher_render_first_frames();
    lv_timer_t *dashboard_timer = lv_timer_create(update_dashboard_cb,
                                                  DASHBOARD_UPDATE_MS, NULL);
    if (dashboard_timer == NULL) {
        LV_LOG_ERROR("Failed to create dashboard update timer");
        luncher_log("dashboard timer create failed");
    } else {
        lv_timer_set_repeat_count(dashboard_timer, -1);
        LV_LOG_INFO("Dashboard update timer created successfully");
        luncher_log("dashboard timer created");
    }
    luncher_log("LED adapter will initialize on first hardware LED action");
    /* 创建更新时间定时器 */
    lv_timer_t *time_timer = lv_timer_create(update_time_cb, 1000, NULL);
    if (time_timer == NULL) {
        LV_LOG_ERROR("Failed to create time update timer");
        luncher_log("time timer create failed");
    } else {
        lv_timer_set_repeat_count(time_timer, -1);
        LV_LOG_INFO("Time update timer created successfully");
        luncher_log("time timer created");
    }
    /* 显示分辨率信息 */
    lv_disp_t *disp = lv_disp_get_default();
    lv_coord_t disp_width = lv_disp_get_hor_res(disp);
    lv_coord_t disp_height = lv_disp_get_ver_res(disp);
    LV_LOG_INFO("Display: %dx%d, App area: %dx%d",
                disp_width, disp_height, SCREEN_WIDTH, SCREEN_HEIGHT);
    luncher_log("enter main loop display=%dx%d", disp_width, disp_height);
    (void)disp_width;
    (void)disp_height;
    /* 主循环 */
    #ifdef CONFIG_LV_USE_NUTTX_LIBUV
        lv_nuttx_uv_loop(&ui_loop, &result);
    #else
        while (1) {
            uint32_t idle = lv_timer_handler();
            usleep(idle ? idle * 1000 : 5000);
        }
    #endif
    /* 清理资源 */
#ifdef CONFIG_IR_SCENE_MANAGER
    aircon_worker_shutdown();
#endif
    sensor_worker_shutdown();
    if (light_initialized) {
        led_adapter_deinit();
    }
    luncher_cleanup_lvgl(&result);
    return 0;
}

static int luncher_background_main(int argc, FAR char *argv[])
{
    return luncher_foreground_main(argc, argv);
}

static int luncher_start_background(void)
{
    static char * const luncher_argv[] = {
        "luncher_ui",
        "foreground",
        NULL
    };
    pid_t pid;

    nxmutex_lock(&g_luncher_lock);
    luncher_clear_stale_state_locked();
    if (g_luncher_running) {
        printf("luncher_mini: already running pid=%d\n", g_luncher_pid);
        nxmutex_unlock(&g_luncher_lock);
        return -EBUSY;
    }
    nxmutex_unlock(&g_luncher_lock);

    pid = task_create("luncher_ui",
                      CONFIG_LUNCHER_MINI_APP_PRIORITY,
                      CONFIG_LUNCHER_MINI_APP_STACKSIZE,
                      luncher_background_main,
                      luncher_argv);
    if (pid < 0) {
        int errcode = errno;
        printf("luncher_mini: failed to start UI task: %d\n", errcode);
        luncher_log("background start failed: %d", errcode);
        return -errcode;
    }

    nxmutex_lock(&g_luncher_lock);
    g_luncher_running = true;
    g_luncher_pid = pid;
    nxmutex_unlock(&g_luncher_lock);

    printf("luncher_mini: started pid=%d\n", pid);
    luncher_log("background UI start requested pid=%d", pid);
    return OK;
}

/****************************************************************************
 * 主函数
 ****************************************************************************/
int luncher_mini_main(int argc, FAR char *argv[])
{
    if (argc > 1 && strcmp(argv[1], "status") == 0) {
        nxmutex_lock(&g_luncher_lock);
        luncher_clear_stale_state_locked();
        printf("luncher_mini: running=%s pid=%d lvgl=%s lcd=%s touch=%s\n",
               g_luncher_running ? "true" : "false",
               g_luncher_pid,
               lv_is_initialized() ? "initialized" : "off",
               access(LCD_DEVICE_PATH, F_OK) == 0 ? "ready" : "missing",
               access(TOUCH_DEVICE_PATH, F_OK) == 0 ? "ready" : "missing");
        nxmutex_unlock(&g_luncher_lock);
        return OK;
    }

    if (argc > 1 && strcmp(argv[1], "reset") == 0) {
        unlink(LUNCHER_LOG_PATH);
        nxmutex_lock(&g_luncher_lock);
        g_luncher_running = false;
        g_luncher_pid = -1;
        nxmutex_unlock(&g_luncher_lock);
        if (lv_is_initialized()) {
            lv_deinit();
        }
        printf("luncher_mini: state reset\n");
        return OK;
    }

    if (argc > 1 && strcmp(argv[1], "smoke") == 0) {
        return luncher_smoke_main();
    }

    if (argc > 1 && strcmp(argv[1], "smoke_lcd") == 0) {
        return luncher_smoke_lcd_main();
    }

    if (argc > 1 && strcmp(argv[1], "probe") == 0) {
        return luncher_probe_main();
    }

    if (argc > 1 && strcmp(argv[1], "foreground") == 0) {
        return luncher_foreground_main(argc, argv);
    }

    if (argc > 1 && strcmp(argv[1], "start") != 0) {
        printf("Usage: luncher_mini [start|foreground|status|reset|smoke|"
               "smoke_lcd|probe]\n");
        return -EINVAL;
    }

    return luncher_start_background();
}

#endif /* CONFIG_LUNCHER_MINI_APP */
