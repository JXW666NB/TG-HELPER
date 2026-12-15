#ifndef TG_RECMGR_H
#define TG_RECMGR_H

#include <stdbool.h>

/* 录音管理者 —— 与音频输出管理器同构。
 *
 * 整个系统里只有它碰麦克风和录音文件；界面、角标、/ctl、未来的手机端都只读它发布的变量。
 * 这样"录音"这件事只有一条路径，不会出现两个进程各自 start/stop、各自写 WAV 的情况。
 */

typedef enum {
    TG_REC_IDLE = 0,
    TG_REC_RECORDING,
    TG_REC_PAUSED,      /* 让路：麦克风被更高优先级占用，或编解码器不在 16 kHz */
    TG_REC_ERROR,
} tg_rec_state_t;

typedef struct {
    tg_rec_state_t state;
    int seconds;            /* 已录制时长 */
    int bytes;              /* 已写字节（不含 WAV 头） */
    int rate;               /* 采样率 */
    char path[64];          /* 当前文件 */
    char reason[40];        /* 暂停/错误原因，给界面和诊断看 */
} tg_rec_status_t;

/* 开始一段新录音。返回 false 表示没能开始（卡不可用等），原因在 tg_rec_status() 里。 */
bool tg_rec_begin(void);

/* 结束当前录音并收尾（写文件尾、归还麦克风）。没有在录时是空操作。 */
void tg_rec_end(void);

/* 读一份当前状态（任何任务、任何页都可以调用）。 */
void tg_rec_status(tg_rec_status_t *out);

/* 便捷查询 */
bool tg_rec_active(void);          /* 正在录或在暂停中 */
int tg_rec_seconds(void);
int tg_rec_bytes(void);
const char *tg_rec_path(void);

/* 给角标用：正在后台录音时填 "mm:ss" 并返回 1。 */
int tg_rec_badge(char *buf, int cap);

void tg_rec_stats(int *loops, int *zero, int *samples, int *rate, int *state);

#endif
