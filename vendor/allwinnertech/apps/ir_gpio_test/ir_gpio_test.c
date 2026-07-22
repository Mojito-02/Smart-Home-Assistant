/****************************************************************************
 * SPDX-License-Identifier: Apache-2.0
 *
 * ir_gpio_test - PB0 IR_TX emitter diagnostic
 *
 * Purpose (systematic-debugging Phase 1 discriminator):
 *   The IR_TX software chain (UI -> IPC -> LIRC -> encode -> FIFO drain) is
 *   verified all the way to the PB0 pad, and boot log confirms PB0 is muxed
 *   to IR_TX function3. Yet two phone cameras see zero IR flash. This tool
 *   temporarily re-muxes PB0 to a plain GPIO output and blinks it so a phone
 *   camera can observe whether the emitter LED physically lights.
 *
 *     LED lights  -> electrical path OK; root cause is CIR_TX modulation not
 *                    reaching the pad (candidate software fix).
 *     LED dark    -> electrical/component/polarity fault (hardware).
 *
 * Safety: IR emitter LEDs are designed for short high-current pulses at low
 *   duty. This tool BLINKS PB0 (50% duty, ~200Hz) instead of holding DC high,
 *   so average current stays bounded while the camera still catches "on"
 *   frames. It restores PB0 back to IR_TX function3 on exit.
 ****************************************************************************/

#include <nuttx/config.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Minimal HAL externs (FLAT build; symbols come from rtos-hal, linked into
 * the image via r528_leds.c / gt911). Mirrors factory_test's extern pattern.
 * gpio_pin_t and the muxsel/direction/data enums are all int-sized.
 */

#define IR_GPIO_PB0            32  /* GPIO_PB0 (confirmed by boot pinmux pin=32) */
#define IR_GPIO_MUX_OUT        1   /* GPIO_MUXSEL_OUT */
#define IR_GPIO_MUX_FUNCTION3  3   /* GPIO_MUXSEL_FUNCTION3 = IR_TX */
#define IR_GPIO_DIR_OUTPUT     1   /* GPIO_DIRECTION_OUTPUT */
#define IR_GPIO_DATA_LOW       0   /* GPIO_DATA_LOW */
#define IR_GPIO_DATA_HIGH      1   /* GPIO_DATA_HIGH */

extern int hal_gpio_pinmux_set_function(unsigned int pin, int function_index);
extern int hal_gpio_pinmux_get_function(unsigned int pin, int *function_index);
extern int hal_gpio_set_direction(unsigned int pin, int direction);
extern int hal_gpio_get_direction(unsigned int pin, int *direction);
extern int hal_gpio_set_data(unsigned int pin, int data);
extern int hal_gpio_get_data(unsigned int pin, int *data);

/* Drive PB0 to a level, then read the pad data register back to PROVE the
 * output actually toggled. Returns the read-back level (or <0 on read error).
 */

static int ir_drive_and_verify(int level)
{
  int readback = -1;
  int rc;

  hal_gpio_set_data(IR_GPIO_PB0, level ? IR_GPIO_DATA_HIGH : IR_GPIO_DATA_LOW);
  rc = hal_gpio_get_data(IR_GPIO_PB0, &readback);
  if (rc != 0)
    {
      return rc;
    }

  /* The HAL data value is a 0/1 level; only the low byte is meaningful.
   * Higher bits can carry sign-extension noise across the extern ABI, so
   * mask to the low byte before comparing.
   */

  return readback & 0xff;
}

static void usage(const char *prog)
{
  printf("Usage: %s [blink|high|low] [seconds]\n", prog);
  printf("  blink  (default) 50%% duty ~200Hz, camera-safe, bounded current\n");
  printf("  high             drive PB0 DC high for <seconds> (use briefly)\n");
  printf("  low              drive PB0 DC low  for <seconds>\n");
  printf("  seconds          hold/blink window, default 5, max 20\n");
  printf("Watch the IR emitter LED through a phone camera during the window.\n");
}

int main(int argc, char *argv[])
{
  const char *mode = "blink";
  int seconds = 5;
  int saved_mux = -1;
  int ret;

  if (argc >= 2)
    {
      if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)
        {
          usage(argv[0]);
          return 0;
        }
      mode = argv[1];
    }

  if (argc >= 3)
    {
      seconds = atoi(argv[2]);
    }

  if (seconds < 1)
    {
      seconds = 1;
    }

  if (seconds > 20)
    {
      seconds = 20;  /* bound the window */
    }

  if (strcmp(mode, "blink") != 0 && strcmp(mode, "high") != 0 &&
      strcmp(mode, "low") != 0)
    {
      usage(argv[0]);
      return 1;
    }

  /* Record the current PB0 mux so we can restore IR_TX afterwards. */

  ret = hal_gpio_pinmux_get_function(IR_GPIO_PB0, &saved_mux);
  printf("[ir_gpio_test] PB0 current mux=%d (low8=%d) get_rc=%d (3=IR_TX)\n",
         saved_mux, saved_mux & 0xff, ret);

  /* Switch PB0 to a plain GPIO output. */

  ret = hal_gpio_pinmux_set_function(IR_GPIO_PB0, IR_GPIO_MUX_OUT);
  if (ret != 0)
    {
      printf("[ir_gpio_test] set mux OUT failed rc=%d\n", ret);
      return 1;
    }

  ret = hal_gpio_set_direction(IR_GPIO_PB0, IR_GPIO_DIR_OUTPUT);
  if (ret != 0)
    {
      printf("[ir_gpio_test] set direction OUTPUT failed rc=%d\n", ret);
    }

  /* Self-check: prove the pad actually follows the data register BEFORE we
   * trust any camera observation. If high reads high and low reads low, the
   * GPIO output path works and a dark LED is a real hardware result. If the
   * read-back does not follow, the tool/GPIO path is broken, not the emitter.
   */

    {
      int rb_high = ir_drive_and_verify(1);
      int rb_low = ir_drive_and_verify(0);

      printf("[ir_gpio_test] readback self-check: set HIGH->read %d, "
             "set LOW->read %d (expect 1 then 0)\n", rb_high, rb_low);
      if (rb_high == IR_GPIO_DATA_HIGH && rb_low == IR_GPIO_DATA_LOW)
        {
          printf("[ir_gpio_test] PB0 output path VERIFIED -- camera result "
                 "is trustworthy\n");
        }
      else
        {
          printf("[ir_gpio_test] WARNING: PB0 read-back did NOT follow. GPIO "
                 "path suspect; do NOT conclude hardware from a dark LED.\n");
        }
    }

  printf("[ir_gpio_test] mode=%s window=%ds -- watch the emitter via camera\n",
         mode, seconds);

  if (strcmp(mode, "high") == 0)
    {
      int rb = ir_drive_and_verify(1);
      printf("[ir_gpio_test] holding HIGH, readback=%d\n", rb);
      sleep(seconds);
    }
  else if (strcmp(mode, "low") == 0)
    {
      int rb = ir_drive_and_verify(0);
      printf("[ir_gpio_test] holding LOW, readback=%d\n", rb);
      sleep(seconds);
    }
  else /* blink: 50%% duty, ~200Hz (2500us on / 2500us off) */
    {
      long cycles = (long)seconds * 200;
      long i;

      for (i = 0; i < cycles; i++)
        {
          hal_gpio_set_data(IR_GPIO_PB0, IR_GPIO_DATA_HIGH);
          usleep(2500);
          hal_gpio_set_data(IR_GPIO_PB0, IR_GPIO_DATA_LOW);
          usleep(2500);
        }
    }

  /* Leave PB0 low, then restore IR_TX function3 so normal send still works. */

  hal_gpio_set_data(IR_GPIO_PB0, IR_GPIO_DATA_LOW);
  ret = hal_gpio_pinmux_set_function(IR_GPIO_PB0, IR_GPIO_MUX_FUNCTION3);
  printf("[ir_gpio_test] done; restored PB0 mux to IR_TX(3) rc=%d\n", ret);
  printf("[ir_gpio_test] RESULT: if the emitter lit during the window, the\n");
  printf("               electrical path is OK -> investigate CIR_TX modulation.\n");
  printf("               If it stayed dark in BOTH high and blink, the fault is\n");
  printf("               electrical/hardware (LED/driver/polarity/trace).\n");

  return 0;
}
