#ifndef TG_DEC_H
#define TG_DEC_H

#include <stdbool.h>
#include <stdint.h>

/* Video decoding on its own task, with a deadline, so a stall cannot freeze the console. */

bool tg_dec_start(void);
bool tg_dec_wedged(void);
/* Returns bytes in out (160*80*2) on success, 0 on failure, -1 busy, -2 timed out. */
int tg_dec_frame(const char *path, int frame, uint16_t *out, int timeout_ms);
void tg_dec_report(char *out, int cap);

#endif
