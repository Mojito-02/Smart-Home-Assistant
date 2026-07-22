# SPDX-License-Identifier: Apache-2.0
if(CONFIG_IR_GPIO_TEST)
  nuttx_add_application(
    NAME ${CONFIG_IR_GPIO_TEST_PROGNAME}
    PRIORITY ${CONFIG_IR_GPIO_TEST_PRIORITY}
    STACKSIZE ${CONFIG_IR_GPIO_TEST_STACKSIZE}
    SRCS ir_gpio_test.c)
endif()
