#ifndef TG_MEM_H
#define TG_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* System-owned memory policy: a reserved floor for the DMA paths that must not fail, tagged allocations,
 * and a report. See tg_mem.c for why. */

void tg_mem_set_floor(size_t bytes);
size_t tg_mem_floor(void);
void *tg_mem_alloc(const char *tag, size_t bytes, uint32_t caps);
void *tg_mem_calloc(const char *tag, size_t bytes, uint32_t caps);
void tg_mem_free(const char *tag, void *p, size_t bytes);
void tg_mem_report(char *out, int cap);

/* Record internal RAM at a named boot stage. Used to attribute the ~100 KB that disappears between the shell
 * starting and the wake engine being ready, instead of guessing which subsystem took it. */
void tg_mem_mark(const char *stage);
/* Would `bytes` more internal memory still leave the floor intact? Used to gate subsystems whose allocator we
 * do not control (a prebuilt decoder library allocates on its own). */
bool tg_mem_can_spare(size_t bytes);

/* A block of internal RAM kept aside for a subsystem whose allocator we do not control.
 *
 * The H.264 decoder allocates a small contiguous internal buffer and does not check the result; with the
 * firmware's internal heap fragmented (34 KB free but only 13.8 KB in one piece) that turned into a load access
 * fault. Reserving one contiguous piece at boot and handing it over just before a decode keeps that allocation
 * satisfiable without taking memory from any other subsystem. */
bool tg_mem_reserve_block(const char *tag, size_t bytes);
void *tg_mem_take_block(const char *tag, size_t *bytes);   /* release the reservation to the heap */
bool tg_mem_put_block(const char *tag);                     /* take it back again */

#endif
