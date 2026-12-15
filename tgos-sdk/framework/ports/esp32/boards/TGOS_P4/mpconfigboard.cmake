include(boards/mpconfigboard_esp32p4_common.cmake)

# TGOS: append our revision fix last so it wins over sdkconfig.p4.
list(APPEND SDKCONFIG_DEFAULTS
    boards/TGOS_P4/sdkconfig.tgos_p4
)
