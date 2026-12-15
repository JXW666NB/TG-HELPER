list(APPEND SDKCONFIG_DEFAULTS
    boards/sdkconfig.p4_wifi_common
    boards/sdkconfig.p4_wifi_c5
    # TGOS: pin overrides must come last so they beat the standard preset
    boards/TGOS_P4/sdkconfig.tgos_c5_pins
)

list(APPEND MICROPY_DEF_BOARD
    MICROPY_HW_BOARD_NAME="TGOS V3 glasses (ESP32-P4 rev3 + ESP32-C5)"
    MICROPY_PY_NETWORK_WLAN=1
    MICROPY_PY_BLUETOOTH=1
)
