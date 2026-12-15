# tg_ble.c lives in ports/esp32/main so that it is compiled exactly once.
#
# Every file under usermod is compiled twice - once as part of the main component, which has the NimBLE include
# paths, and once for micropython.elf, which does not. That second compile failed on NimBLE headers, and linking the
# bt component to the usermod interface did not propagate the include path. Keeping only the header here and the
# source in main is the straightforward fix.

target_include_directories(usermod INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)
