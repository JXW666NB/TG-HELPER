/* TGOS 新板引脚模板：复制到 usermod/tg_board/tg_board_mydev.h，并在 tg_board.h 增加分支。
 * 驱动通过 tg_board.h 取用，不要把引脚写死在驱动里。 */
#pragma once

/* ---- 屏幕（ST7735S；换控制器见 docs/PORTING.md §2）---- */
#define TG_W 160
#define TG_H 128
#define TG_PIN_SCL 18
#define TG_PIN_SDA 15
#define TG_PIN_CS  19
#define TG_PIN_DC  17
#define TG_PIN_RST 16
#define TG_PIN_BL  (-1)      /* 有背光控制脚则填引脚 */

/* ---- 输入（PAJ7620 手势 / MPU6050 IMU，I2C）---- */
#define TG_PIN_I2C_SDA 4
#define TG_PIN_I2C_SCL 5

/* ---- 音频（I2S；具体 codec 初始化在板级/ tg_audio 中）---- */
/* #define TG_PIN_I2S_BCLK ... */
/* #define TG_PIN_I2S_WS   ... */
/* #define TG_PIN_I2S_DOUT ... */
/* #define TG_PIN_I2S_DIN  ... */

/* ---- 摄像头（可选，P4 CSI）---- */
/* #define TG_PIN_CAM_* ... */

/* ---- SD 卡（SDMMC，在 mpconfigboard.h 里配槽位/宽度）---- */
