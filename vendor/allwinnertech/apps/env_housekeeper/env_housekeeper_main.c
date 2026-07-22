/****************************************************************************
 * vendor/allwinnertech/apps/env_housekeeper/env_housekeeper_main.c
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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sched.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define ENV_DIAGNOSE_JSON_SIZE 1024

#ifndef CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS
#  define CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS 1000
#endif

/****************************************************************************
 * Private Data
 ****************************************************************************/

static volatile bool g_env_watch_running;
static volatile bool g_env_watch_stop;
static pid_t g_env_watch_pid = -1;
static struct env_diagnosis_s g_env_watch_diag;
static int g_env_watch_ret;
static bool g_env_watch_has_sample;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void env_usage(const char *progname)
{
  printf("Usage:\n");
  printf("  %s read_shtc3\n", progname);
  printf("  %s read_ltr553\n", progname);
  printf("  %s read_sgp30\n", progname);
  printf("  %s set_rgb_led <off|red|green|blue|yellow|white|0xRRGGBB>\n",
         progname);
  printf("  %s diagnose [--auto-led]\n", progname);
  printf("  %s watch <start|stop|status>\n", progname);
}

static int env_cmd_read_shtc3(void)
{
  struct env_shtc3_sample_s sample;
  char output[256];
  int ret;

  ret = env_housekeeper_read_shtc3(&sample);
  env_housekeeper_format_shtc3_json(&sample, ret, output, sizeof(output));
  printf("%s\n", output);
  return ret;
}

static int env_cmd_read_ltr553(void)
{
  struct env_ltr553_sample_s sample;
  char output[256];
  int ret;

  ret = env_housekeeper_read_ltr553(&sample);
  env_housekeeper_format_ltr553_json(&sample, ret, output, sizeof(output));
  printf("%s\n", output);
  return ret;
}

static int env_cmd_read_sgp30(void)
{
  struct env_sgp30_sample_s sample;
  char output[256];
  int ret;

  ret = env_housekeeper_read_sgp30(&sample);
  env_housekeeper_format_sgp30_json(&sample, ret, output, sizeof(output));
  printf("%s\n", output);
  return ret;
}

static int env_cmd_set_rgb_led(const char *arg)
{
  bool ok;
  uint32_t color;
  char output[128];
  int ret;

  color = env_housekeeper_parse_color(arg, &ok);
  if (!ok)
    {
      printf("{\"tool\":\"set_rgb_led\",\"ok\":false,\"ret\":%d,"
             "\"error\":\"invalid_color\"}\n", -EINVAL);
      return -EINVAL;
    }

  ret = env_housekeeper_set_rgb(color);
  env_housekeeper_format_set_rgb_json(color, ret, output, sizeof(output));
  printf("%s\n", output);
  return ret;
}

static int env_cmd_diagnose(bool auto_led)
{
  struct env_diagnosis_s *diag;
  char *output;
  int ret;

  diag = calloc(1, sizeof(*diag));
  output = malloc(ENV_DIAGNOSE_JSON_SIZE);
  if (diag == NULL || output == NULL)
    {
      free(output);
      free(diag);
      printf("{\"tool\":\"diagnose_environment\",\"ok\":false,"
             "\"ret\":%d,\"error\":\"oom\"}\n", -ENOMEM);
      return -ENOMEM;
    }

  ret = env_housekeeper_diagnose(auto_led, diag);
  env_housekeeper_format_diagnosis_json(diag, output,
                                        ENV_DIAGNOSE_JSON_SIZE);
  printf("%s\n", output);
  free(output);
  free(diag);
  return ret;
}

static int env_watch_main(int argc, char *argv[])
{
  uint32_t last_color = UINT32_MAX;

  (void)argc;
  (void)argv;

  g_env_watch_running = true;
  g_env_watch_stop = false;

  while (!g_env_watch_stop)
    {
      struct env_diagnosis_s diag;
      uint32_t color;
      int ret;

      ret = env_housekeeper_diagnose_timeout(false,
          CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS, &diag);
      color = diag.recommended_color;

      if (color != last_color)
        {
          diag.led_ret = env_housekeeper_set_rgb(color);
          if (diag.led_ret == OK)
            {
              last_color = color;
            }
          else if (ret == OK)
            {
              ret = diag.led_ret;
            }
        }
      else
        {
          diag.led_ret = OK;
        }

      diag.auto_led = true;
      g_env_watch_diag = diag;
      g_env_watch_ret = ret;
      g_env_watch_has_sample = true;

      usleep(CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS * 1000);
    }

  env_housekeeper_set_rgb(ENV_HOUSEKEEPER_COLOR_OFF);
  g_env_watch_running = false;
  g_env_watch_pid = -1;
  return OK;
}

static int env_cmd_watch_start(void)
{
  if (g_env_watch_running)
    {
      printf("{\"tool\":\"watch\",\"ok\":true,\"running\":true,"
             "\"pid\":%d}\n", g_env_watch_pid);
      return OK;
    }

  g_env_watch_stop = false;
  g_env_watch_pid = task_create("env_watch",
                                CONFIG_ENV_HOUSEKEEPER_PRIORITY,
                                CONFIG_ENV_HOUSEKEEPER_STACKSIZE,
                                env_watch_main, NULL);
  if (g_env_watch_pid < 0)
    {
      printf("{\"tool\":\"watch\",\"ok\":false,\"ret\":%d,"
             "\"error\":\"start_failed\"}\n", errno);
      return -errno;
    }

  g_env_watch_running = true;
  printf("{\"tool\":\"watch\",\"ok\":true,\"running\":true,"
         "\"pid\":%d,\"interval_ms\":%d}\n", g_env_watch_pid,
         CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS);
  return OK;
}

static int env_cmd_watch_stop(void)
{
  if (!g_env_watch_running)
    {
      printf("{\"tool\":\"watch\",\"ok\":true,\"running\":false}\n");
      return OK;
    }

  g_env_watch_stop = true;
  printf("{\"tool\":\"watch\",\"ok\":true,\"running\":false}\n");
  return OK;
}

static int env_cmd_watch_status(void)
{
  if (g_env_watch_has_sample)
    {
      char output[ENV_DIAGNOSE_JSON_SIZE];

      env_housekeeper_format_diagnosis_json(&g_env_watch_diag, output,
                                            sizeof(output));
      printf("{\"tool\":\"watch\",\"ok\":true,\"running\":%s,"
             "\"pid\":%d,\"interval_ms\":%d,\"last_ret\":%d,"
             "\"last\":%s}\n",
             g_env_watch_running ? "true" : "false", g_env_watch_pid,
             CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS, g_env_watch_ret,
             output);
      return OK;
    }

  printf("{\"tool\":\"watch\",\"ok\":true,\"running\":%s,"
         "\"pid\":%d,\"interval_ms\":%d,\"last\":null}\n",
         g_env_watch_running ? "true" : "false", g_env_watch_pid,
         CONFIG_ENV_HOUSEKEEPER_WATCH_INTERVAL_MS);
  return OK;
}

static int env_cmd_watch(int argc, char *argv[])
{
  if (argc < 3)
    {
      env_usage(argv[0]);
      return -EINVAL;
    }

  if (strcmp(argv[2], "start") == 0)
    {
      return env_cmd_watch_start();
    }
  else if (strcmp(argv[2], "stop") == 0)
    {
      return env_cmd_watch_stop();
    }
  else if (strcmp(argv[2], "status") == 0)
    {
      return env_cmd_watch_status();
    }

  env_usage(argv[0]);
  return -EINVAL;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

int main(int argc, char *argv[])
{
  if (argc < 2)
    {
      env_usage(argv[0]);
      return -EINVAL;
    }

  if (strcmp(argv[1], "read_shtc3") == 0)
    {
      return env_cmd_read_shtc3();
    }
  else if (strcmp(argv[1], "read_ltr553") == 0)
    {
      return env_cmd_read_ltr553();
    }
  else if (strcmp(argv[1], "read_sgp30") == 0)
    {
      return env_cmd_read_sgp30();
    }
  else if (strcmp(argv[1], "set_rgb_led") == 0)
    {
      if (argc < 3)
        {
          env_usage(argv[0]);
          return -EINVAL;
        }

      return env_cmd_set_rgb_led(argv[2]);
    }
  else if (strcmp(argv[1], "diagnose") == 0)
    {
      bool auto_led = argc > 2 && strcmp(argv[2], "--auto-led") == 0;
      return env_cmd_diagnose(auto_led);
    }
  else if (strcmp(argv[1], "watch") == 0)
    {
      return env_cmd_watch(argc, argv);
    }

  env_usage(argv[0]);
  return -EINVAL;
}
