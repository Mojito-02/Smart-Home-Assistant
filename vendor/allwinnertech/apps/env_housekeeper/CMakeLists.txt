# ##############################################################################
# vendor/allwinnertech/apps/env_housekeeper/CMakeLists.txt
#
# Licensed under the Apache License, Version 2.0.
#
# ##############################################################################

if(CONFIG_ENV_HOUSEKEEPER)
  nuttx_add_application(
    NAME
    ${CONFIG_ENV_HOUSEKEEPER_PROGNAME}
    PRIORITY
    ${CONFIG_ENV_HOUSEKEEPER_PRIORITY}
    STACKSIZE
    ${CONFIG_ENV_HOUSEKEEPER_STACKSIZE}
    SRCS
    env_housekeeper_core.c
    env_housekeeper_main.c)
endif()
