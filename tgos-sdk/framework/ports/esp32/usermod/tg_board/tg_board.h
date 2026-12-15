/* TGOS board configuration.
 *
 * One place for every pin the firmware needs. The glasses build keeps the values that were verified on the V3
 * board; the lamp build (TGOS_BOARD_L2) takes its own header. Adding a new TGOS device means adding a header here,
 * not editing drivers.
 */
#pragma once

#if defined(TGOS_BOARD_L2)
#include "tg_board_l2.h"
#else
#include "tg_board_p4_glasses.h"
#endif
