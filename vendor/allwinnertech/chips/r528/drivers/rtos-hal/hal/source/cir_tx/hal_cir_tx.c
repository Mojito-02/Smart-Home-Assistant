/* CIR_TX
 *
 */
#include "platform_cir_tx.h"
#include "sunxi_hal_cir_tx.h"
#include <errno.h>
#include <hal_clk.h>
#include <hal_gpio.h>
#include <hal_mem.h>
#include <hal_reset.h>
#include <hal_time.h>
#include <inttypes.h>
#include <interrupt.h>
#include <nuttx/clock.h>
#include <stdint.h>
#include <syslog.h>
#include <stdlib.h>
#include <string.h>

#define CIR_MASTER_NUM 2

#define CIR_TX_DBG(fmt, args...) rcinfo(fmt, ##args)
#define CIR_TX_ERR(fmt, arg...) rcerr(fmt, ##arg)
#define CIR_TX_POLL_DELAY_US 1
#define CIR_TX_TIMEOUT_MARGIN_US 100000

static uint32_t reg_base[CIR_MASTER_NUM] = {
    SUNXI_IRTX_PBASE,
};

static uint32_t irq[CIR_MASTER_NUM] = {
    SUNXI_IRQ_IRTX,
};

static cir_gpio_t pin[CIR_MASTER_NUM] = {
    {IRADC_PIN, IR_MUXSEL, 0},
};

static unsigned int three_pulse_cycle = 32;
static struct sunxi_cir_tx_t *g_cir_tx;

static int cir_tx_get_intsta(void) {
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  return readl(reg_addr + IR_TX_STAR);
}

static int cir_tx_fifo_empty(void) {
  unsigned long reg_addr = SUNXI_IRTX_PBASE + IR_TX_TACR;
  unsigned int reg_val;

  reg_val = readl(reg_addr);

  return (reg_val == IR_TX_FIFO_SIZE);
}

// fix unused-function
__attribute__((__unused__)) static int
cir_tx_fifo_full(struct sunxi_cir_tx_t *cir_tx) {
  unsigned int reg_val;
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  reg_val = readl(reg_addr + IR_TX_TACR);

  return (reg_val == 0);
}

static int cir_tx_clr_intsta(unsigned int bitmap) {
  unsigned int reg_val;
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  reg_val = readl(reg_addr + IR_TX_STAR);
  reg_val &= ~0xff;
  reg_val |= bitmap & 0xff;
  writel(reg_val, reg_addr + IR_TX_STAR);
  return 0;
}

// fix unused-function
__attribute__((__unused__)) static int hal_cir_reg_clear(void) {
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  writel(0, reg_addr + IR_TX_GLR);
  return 0;
}

void hal_cir_reg_cfg(void) {
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  writel(IR_TX_MC_VALUE, reg_addr + IR_TX_MCR);
  writel(IR_TX_CLK_VALUE, reg_addr + IR_TX_CR);
  writel(IR_TX_IDC_H_VALUE, reg_addr + IR_TX_IDC_H);
  writel(IR_TX_IDC_L_VALUE, reg_addr + IR_TX_IDC_L);
  writel(IR_TX_STA_VALUE, reg_addr + IR_TX_STAR);
  writel(IR_TX_INT_C_VALUE, reg_addr + IR_TX_INTC);
  writel(IR_TX_GL_VALUE, reg_addr + IR_TX_GLR);

  return;
}

hal_irqreturn_t hal_cir_tx_handler(void *dev_id) {
  unsigned int intsta;

  // syslog(LOG_INFO, "hal_cir_tx_handler: dev_id=%p\n", dev_id);

  intsta = cir_tx_get_intsta();

  cir_tx_clr_intsta(intsta);

  return 0;
}

static int cir_tx_encoded_size(const unsigned int *raw_data,
                               unsigned int count, size_t *encoded_size,
                               uint64_t *duration_us) {
  uint64_t total_duration = 0;
  size_t total_size = 0;
  unsigned int i;

  if (raw_data == NULL || encoded_size == NULL || duration_us == NULL ||
      count == 0 || (count & 1) == 0) {
    return -EINVAL;
  }

  for (i = 0; i < count; i++) {
    uint64_t duration = raw_data[i] & 0x00ffffff;
    uint64_t ticks;
    size_t chunks;

    if (duration == 0) {
      return -EINVAL;
    }

    ticks = (duration * 3) / three_pulse_cycle;
    if (ticks == 0) {
      ticks = 1;
    }

    chunks = (ticks + 0x7e) / 0x7f;
    if (chunks > IR_TX_MAX_ENCODED_SIZE - total_size) {
      return -E2BIG;
    }

    total_size += chunks;
    total_duration += duration;
  }

  if (total_size == IR_TX_MAX_ENCODED_SIZE) {
    return -E2BIG;
  }

  /* LIRC pulse mode ends with a pulse.  Add the shortest possible space so
   * the transmitter always returns to its inactive level.
   */

  total_size++;
  *encoded_size = total_size;
  *duration_us = total_duration;
  return 0;
}

static void cir_tx_encode(const unsigned int *raw_data, unsigned int count,
                          unsigned char *encoded) {
  size_t index = 0;
  unsigned int i;

  for (i = 0; i < count; i++) {
    unsigned int level = (i & 1) == 0 ? 0x80 : 0;
    uint64_t ticks = ((uint64_t)(raw_data[i] & 0x00ffffff) * 3) /
                     three_pulse_cycle;

    if (ticks == 0) {
      ticks = 1;
    }

    while (ticks > 0x7f) {
      encoded[index++] = level | 0x7f;
      ticks -= 0x7f;
    }

    encoded[index++] = level | (unsigned int)ticks;
  }

  encoded[index] = 0x01;
}

static void cir_tx_stop(unsigned long reg_addr) {
  unsigned int reg_val;

  reg_val = readl(reg_addr + IR_TX_CR);
  reg_val &= ~(0x01 << 7);
  writel(reg_val, reg_addr + IR_TX_CR);

  reg_val = readl(reg_addr + IR_TX_GLR);
  reg_val &= ~0x02;
  writel(reg_val, reg_addr + IR_TX_GLR);
}

static int send_ir_code(const unsigned char *encoded, size_t encoded_size,
                        uint64_t duration_us) {
  unsigned int reg_val;
  unsigned int idle_threshold;
  unsigned int saved_intc;
  uint64_t timeout_us;
  clock_t deadline;
  size_t index = 0;
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  if (encoded == NULL || encoded_size == 0 ||
      encoded_size > IR_TX_MAX_ENCODED_SIZE) {
    return -EINVAL;
  }

  timeout_us = duration_us + CIR_TX_TIMEOUT_MARGIN_US;
  if (timeout_us < duration_us) {
    return -EOVERFLOW;
  }
  deadline = clock_systime_ticks() + USEC2TICK(timeout_us);

  saved_intc = readl(reg_addr + IR_TX_INTC);
  writel(0, reg_addr + IR_TX_INTC);
  cir_tx_clr_intsta(0xff);

  reg_val = readl(reg_addr + IR_TX_GLR);
  reg_val |= 0x02;
  writel(reg_val, reg_addr + IR_TX_GLR);

  /* get idle threshold */
  idle_threshold =
      (readl(reg_addr + IR_TX_IDC_H) << 8) | readl(reg_addr + IR_TX_IDC_L);

  writel(encoded_size - 1, reg_addr + IR_TX_TR);

  while (index < encoded_size && index < IR_TX_FIFO_SIZE) {
    writel(encoded[index++], reg_addr + IR_TX_FIFO_DR);
  }

  syslog(LOG_INFO,
         "[cir_tx] start encoded=%lu duration_us=%" PRIu64
         " fifo_size=%u glr=0x%x cr=0x%x\n",
         (unsigned long)encoded_size, duration_us, IR_TX_FIFO_SIZE,
         readl(reg_addr + IR_TX_GLR), readl(reg_addr + IR_TX_CR));

  reg_val = readl(reg_addr + IR_TX_TACR);
  if (reg_val > IR_TX_FIFO_SIZE) {
    syslog(LOG_ERR, "[cir_tx] invalid fifo available=%u\n", reg_val);
    CIR_TX_ERR("invalid fifo available count: %u\n", reg_val);
    cir_tx_stop(reg_addr);
    writel(saved_intc, reg_addr + IR_TX_INTC);
    return -EIO;
  }

  if (IR_TX_CYCLE_TYPE) {
    reg_val = readl(reg_addr + IR_TX_CR);
    reg_val |= (0x01 << 7);
    writel(reg_val, reg_addr + IR_TX_CR);
  }

  while (index < encoded_size) {
    unsigned int available = readl(reg_addr + IR_TX_TACR);
    size_t refill;

    if (available > IR_TX_FIFO_SIZE) {
      syslog(LOG_ERR, "[cir_tx] invalid refill fifo available=%u index=%lu/%lu\n",
             available, (unsigned long)index, (unsigned long)encoded_size);
      CIR_TX_ERR("invalid fifo available count: %u\n", available);
      cir_tx_stop(reg_addr);
      writel(saved_intc, reg_addr + IR_TX_INTC);
      return -EIO;
    }

    if (available == IR_TX_FIFO_SIZE) {
      syslog(LOG_ERR, "[cir_tx] tx fifo underrun index=%lu/%lu\n",
             (unsigned long)index, (unsigned long)encoded_size);
      CIR_TX_ERR("tx fifo underrun at byte %u/%u\n", (unsigned int)index,
                 (unsigned int)encoded_size);
      cir_tx_stop(reg_addr);
      writel(saved_intc, reg_addr + IR_TX_INTC);
      return -EIO;
    }

    refill = encoded_size - index;
    if (refill > available) {
      refill = available;
    }

    while (refill-- > 0) {
      writel(encoded[index++], reg_addr + IR_TX_FIFO_DR);
    }

    if (available == 0) {
      hal_udelay(CIR_TX_POLL_DELAY_US);
    }

    if (clock_compare(deadline, clock_systime_ticks())) {
      syslog(LOG_ERR, "[cir_tx] tx fifo refill timed out index=%lu/%lu\n",
             (unsigned long)index, (unsigned long)encoded_size);
      CIR_TX_ERR("tx fifo refill timed out\n");
      cir_tx_stop(reg_addr);
      writel(saved_intc, reg_addr + IR_TX_INTC);
      return -ETIMEDOUT;
    }
  }

  while (!cir_tx_fifo_empty()) {
    hal_udelay(CIR_TX_POLL_DELAY_US);
    if (clock_compare(deadline, clock_systime_ticks())) {
      syslog(LOG_ERR, "[cir_tx] tx completion timed out encoded=%lu\n",
             (unsigned long)encoded_size);
      CIR_TX_ERR("tx completion timed out\n");
      cir_tx_stop(reg_addr);
      writel(saved_intc, reg_addr + IR_TX_INTC);
      return -ETIMEDOUT;
    }
  }

  /* wait idle finish */
  while ((readl(reg_addr + IR_TX_ICR_H) << 8 | readl(reg_addr + IR_TX_ICR_L)) <
         idle_threshold) {
    hal_udelay(CIR_TX_POLL_DELAY_US);
    if (clock_compare(deadline, clock_systime_ticks())) {
      syslog(LOG_ERR, "[cir_tx] tx idle wait timed out encoded=%lu idle=%u\n",
             (unsigned long)encoded_size, idle_threshold);
      CIR_TX_ERR("tx idle wait timed out\n");
      cir_tx_stop(reg_addr);
      writel(saved_intc, reg_addr + IR_TX_INTC);
      return -ETIMEDOUT;
    }
  }

  cir_tx_stop(reg_addr);
  writel(saved_intc, reg_addr + IR_TX_INTC);

  syslog(LOG_INFO,
         "[cir_tx] complete encoded=%lu duration_us=%" PRIu64
         " fifo_empty=1 idle=%u\n",
         (unsigned long)encoded_size, duration_us, idle_threshold);
  CIR_TX_DBG("finish\n");
  return 0;
}

int hal_cir_tx_xmit(const unsigned int *txbuf, unsigned int count) {
  unsigned char *encoded;
  size_t encoded_size;
  uint64_t duration_us;
  int ret;

  if (g_cir_tx == NULL || !g_cir_tx->status) {
    return -ENODEV;
  }

  ret = cir_tx_encoded_size(txbuf, count, &encoded_size, &duration_us);
  if (ret < 0) {
    return ret;
  }

  encoded = hal_malloc(encoded_size);
  if (encoded == NULL) {
    return -ENOMEM;
  }

  cir_tx_encode(txbuf, count, encoded);
  ret = send_ir_code(encoded, encoded_size, duration_us);
  hal_free(encoded);
  return ret;
}

int hal_cir_tx_set_carrier(int carrier_freq) {
  unsigned int reg_val;
  unsigned int drmc = 1;
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  if (g_cir_tx == NULL || !g_cir_tx->status) {
    return -ENODEV;
  }

  reg_val = readl(reg_addr + IR_TX_GLR);
  drmc = (reg_val >> 5) & 0x3;

  if (carrier_freq < 15000 ||
      carrier_freq > IR_TX_CLK / (2 + drmc)) {
    CIR_TX_ERR("invalid frequency of carrier: %d\n", carrier_freq);
    return -EINVAL;
  }

  reg_val = IR_TX_CLK / ((2 + drmc) * carrier_freq) - 1;
  reg_val &= 0xff;
  writel(reg_val, reg_addr + IR_TX_MCR);

  return 0;
}

int hal_cir_tx_set_duty_cycle(int duty_cycle) {
  unsigned int reg_val;
  unsigned long reg_addr = SUNXI_IRTX_PBASE;

  if (g_cir_tx == NULL || !g_cir_tx->status) {
    return -ENODEV;
  }

  if (duty_cycle <= 0 || duty_cycle >= 100) {
    CIR_TX_ERR("invalid duty_cycle: %d\n", duty_cycle);
    return -EINVAL;
  }

  reg_val = readl(reg_addr + IR_TX_GLR);

  reg_val &= 0x9f;
  if (duty_cycle < 30) {
    reg_val |= 0x40;
    CIR_TX_DBG("set duty cycle to 25%%\n");
  } else if (duty_cycle < 40) {
    reg_val |= 0x20;
    CIR_TX_DBG("set duty cycle to 33%%\n");
  } else {
    CIR_TX_DBG("set duty cycle to 50%%\n");
  }

  writel(reg_val, reg_addr + IR_TX_GLR);
  return 0;
}

static int hal_cir_gpio_init(struct sunxi_cir_tx_t *cir_tx) {
  cir_gpio_t *cir_tx_pin = cir_tx->pin;
  gpio_muxsel_t actual_mux = GPIO_MUXSEL_DISABLED;
  int ret;
  int read_ret;

  ret = hal_gpio_pinmux_set_function(cir_tx_pin->gpio,
                                     cir_tx_pin->enable_mux);
  read_ret = hal_gpio_pinmux_get_function(cir_tx_pin->gpio, &actual_mux);
  syslog((ret == 0 && read_ret == 0 &&
          actual_mux == cir_tx_pin->enable_mux) ? LOG_INFO : LOG_ERR,
         "[cir_tx] pinmux pin=%u requested=%u actual=%u rc=%d read_rc=%d\n",
         (unsigned int)cir_tx_pin->gpio,
         (unsigned int)cir_tx_pin->enable_mux,
         (unsigned int)actual_mux, ret, read_ret);
  return ret;
}

static void hal_cir_gpio_exit(struct sunxi_cir_tx_t *cir_tx) {
  cir_gpio_t *cir_tx_pin = cir_tx->pin;

  hal_gpio_pinmux_set_function(cir_tx_pin->gpio, cir_tx_pin->disable_mux);
}
static int hal_cir_clk_init(struct sunxi_cir_tx_t *cir_tx) {
  int ret = 0;

  hal_reset_type_t cir_tx_reset_type = SUNXI_IRTX_RESET_TYPE;
  hal_reset_id_t cir_tx_reset_id = SUNXI_RST_IRTX;

  cir_tx->cir_reset = hal_reset_control_get(cir_tx_reset_type, cir_tx_reset_id);
  if (hal_reset_control_reset(cir_tx->cir_reset)) {
    CIR_TX_ERR("cir reset  failed\n");
    hal_reset_control_put(cir_tx->cir_reset);
    ret = CIR_TX_CLK_ERR;
    goto err0;
  }

  cir_tx->cir_tx_clk_type = SUNXI_IRTX_CLK_TYPE;

  cir_tx->b_clk_id = SUNXI_CLK_BUS_IRTX;
  cir_tx->g_clk_id = SUNXI_CLK_MODULE_IRTX;

  if (cir_tx->b_clk_id) {
    cir_tx->bclk = hal_clock_get(cir_tx->cir_tx_clk_type, cir_tx->b_clk_id);
    if (hal_clock_enable(cir_tx->bclk)) {
      CIR_TX_ERR("cir_tx bclk enabled failed\n");
      hal_clock_put(cir_tx->bclk);
      ret = CIR_TX_CLK_ERR;
      goto err1;
    }
  }

  if (cir_tx->g_clk_id) {
    cir_tx->gclk = hal_clock_get(cir_tx->cir_tx_clk_type, cir_tx->g_clk_id);
    if (hal_clock_enable(cir_tx->gclk)) {
      CIR_TX_ERR("cir_tx gclk enabled failed\n");
      hal_clock_put(cir_tx->gclk);
      ret = CIR_TX_CLK_ERR;
      goto err2;
    }
  }

  return 0;

err2:
  if (cir_tx->bclk &&
      hal_clock_is_enabled(cir_tx->bclk) == HAL_CLK_STATUS_ENABLED) {
    hal_clock_disable(cir_tx->bclk);
  }
  if (cir_tx->bclk) {
    hal_clock_put(cir_tx->bclk);
  }
err1:
  hal_reset_control_assert(cir_tx->cir_reset);
  hal_reset_control_put(cir_tx->cir_reset);
err0:
  return ret;
}

static void hal_cir_clk_exit(struct sunxi_cir_tx_t *cir_tx) {
  if (cir_tx->gclk &&
      hal_clock_is_enabled(cir_tx->gclk) == HAL_CLK_STATUS_ENABLED) {
    hal_clock_disable(cir_tx->gclk);
  }
  if (cir_tx->gclk) {
    hal_clock_put(cir_tx->gclk);
    cir_tx->gclk = NULL;
  }

  if (cir_tx->bclk &&
      hal_clock_is_enabled(cir_tx->bclk) == HAL_CLK_STATUS_ENABLED) {
    hal_clock_disable(cir_tx->bclk);
  }
  if (cir_tx->bclk) {
    hal_clock_put(cir_tx->bclk);
    cir_tx->bclk = NULL;
  }

  if (cir_tx->cir_reset) {
    hal_reset_control_assert(cir_tx->cir_reset);
    hal_reset_control_put(cir_tx->cir_reset);
    cir_tx->cir_reset = NULL;
  }
}

cir_tx_status_t hal_cir_hw_init(struct sunxi_cir_tx_t *cir_tx) {
  int err;

  if (hal_cir_clk_init(cir_tx)) {
    CIR_TX_DBG("cir_tx_clk_init err!\n");
    return CIR_TX_CLK_ERR;
  } else {
    CIR_TX_DBG("cir_tx_clk_init success\n");
  }

  if (hal_cir_gpio_init(cir_tx)) {
    CIR_TX_DBG("cir_tx_gpio_init err!\n");
    err = CIR_TX_PIN_ERR;
    goto err0;
  } else {
    CIR_TX_DBG("cir_tx_gpio_init success\n");
  }

  hal_cir_reg_cfg();

  if (hal_request_irq(cir_tx->irq, hal_cir_tx_handler, "cir_tx", cir_tx) < 0) {
    CIR_TX_DBG("cir_tx request irq err\n");
    err = CIR_TX_IRQ_ERR;
    goto err1;
  } else {
    CIR_TX_DBG("cir_tx request irq success\n");
  }

  hal_enable_irq(cir_tx->irq);

  return CIR_TX_OK;

err1:
  hal_cir_gpio_exit(cir_tx);
  CIR_TX_DBG("cir_tx_gpio_exit err!\n");
err0:
  hal_cir_clk_exit(cir_tx);
  CIR_TX_DBG("cir_tx_clk_exit err!\n");
  return err;
}

static void hal_cir_hw_exit(struct sunxi_cir_tx_t *cir_tx) {
  hal_disable_irq(cir_tx->irq);
  hal_free_irq(cir_tx->irq);
  hal_cir_gpio_exit(cir_tx);
  hal_cir_clk_exit(cir_tx);
}

#ifdef CONFIG_COMPONENTS_PM
static inline void sunxi_irtx_save_regs(struct sunxi_cir_tx_t *chip) {
  int i;

  for (i = 0; i < ARRAY_SIZE(sunxi_irtx_regs_offset); i++)
    chip->regs_backup[i] =
        readl((unsigned long)(chip->reg_base) + sunxi_irtx_regs_offset[i]);
}

static inline void sunxi_irtx_restore_regs(struct sunxi_cir_tx_t *chip) {
  int i;

  for (i = 0; i < ARRAY_SIZE(sunxi_irtx_regs_offset); i++)
    writel(chip->regs_backup[i],
           (unsigned long)(chip->reg_base) + sunxi_irtx_regs_offset[i]);
}

static int hal_cir_tx_resume(struct pm_device *dev, suspend_mode_t mode) {
  struct sunxi_cir_tx_t *cir_tx = (struct sunxi_cir_tx_t *)dev->data;
  int ret = 0;

  if (hal_cir_clk_init(cir_tx)) {
    CIR_TX_DBG("cir_tx_clk_init err!\n");
    ret = CIR_TX_CLK_ERR;
    goto err0;
  }

  if (hal_cir_gpio_init(cir_tx)) {
    CIR_TX_DBG("cir_tx_gpio_init err!\n");
    ret = CIR_TX_PIN_ERR;
    goto err1;
  }

  hal_cir_reg_cfg();
  sunxi_irtx_restore_regs(cir_tx);
  hal_enable_irq(cir_tx->irq);
  CIR_TX_DBG("hal cir_tx resume\n");

  return 0;

err1:
  hal_cir_clk_exit(cir_tx);
err0:
  return ret;
}

static int hal_cir_tx_suspend(struct pm_device *dev, suspend_mode_t mode) {
  struct sunxi_cir_tx_t *cir_tx = (struct sunxi_cir_tx_t *)dev->data;

  hal_disable_irq(cir_tx->irq);
  sunxi_irtx_save_regs(cir_tx);
  hal_cir_gpio_exit(cir_tx);
  hal_cir_clk_exit(cir_tx);
  CIR_TX_DBG("hal cir_tx suspend\n");

  return 0;
}

struct pm_devops pm_cir_tx_ops = {
    .suspend = hal_cir_tx_suspend,
    .resume = hal_cir_tx_resume,
};
#endif

cir_tx_status_t hal_cir_tx_init(struct sunxi_cir_tx_t **cir_tx_ptr) {
  int ret;
  struct sunxi_cir_tx_t *cir_tx = 0;

  if (cir_tx_ptr == NULL) {
    return CIR_TX_PORT_ERR;
  }

  *cir_tx_ptr = NULL;
  cir_tx = hal_malloc(sizeof(*cir_tx));
  if (cir_tx == NULL) {
    CIR_TX_ERR("cir_tx malloc error\n");
    return CIR_TX_PORT_ERR;
  }

  memset(cir_tx, 0, sizeof(*cir_tx));

  cir_tx->reg_base = reg_base[0];
  cir_tx->irq = irq[0];
  cir_tx->pin = &pin[0];
  cir_tx->status = 1;

  ret = hal_cir_hw_init(cir_tx);
  if (ret) {
    CIR_TX_ERR("cir_tx hardware init error, ret:%d\n", ret);
    cir_tx->status = 0;
    hal_free(cir_tx);
    return ret;
  } else {
    CIR_TX_DBG("cir_tx hardware init success\n");
  }

#ifdef CONFIG_COMPONENTS_PM
  cir_tx->pm.name = "cir_tx";
  cir_tx->pm.ops = &pm_cir_tx_ops;
  cir_tx->pm.data = cir_tx;
  pm_devops_register(&cir_tx->pm);
#endif
  *cir_tx_ptr = cir_tx;
  g_cir_tx = cir_tx;

  return ret;
}

cir_tx_status_t hal_cir_tx_deinit(struct sunxi_cir_tx_t *cir_tx) {
  if (cir_tx == NULL) {
    return CIR_TX_PORT_ERR;
  }

#ifdef CONFIG_COMPONENTS_PM
  pm_devops_unregister(&cir_tx->pm);
#endif
  hal_cir_hw_exit(cir_tx);
  cir_tx->status = 0;
  if (g_cir_tx == cir_tx) {
    g_cir_tx = NULL;
  }

  hal_free(cir_tx);
  return 0;
}
