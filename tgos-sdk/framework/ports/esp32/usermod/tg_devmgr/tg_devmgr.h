/*
 * tg_devmgr - one registry of the hardware, and one rule: a device has at most one owner at a time.
 *
 * Why this exists. Three separate failures in one week had the same shape:
 *
 *   * the wake engine and an application both read I2S, which is two readers of one channel and
 *     reboots this board;
 *   * the TF card and the C5 radio share the SDMMC controller, and a failed card init left the
 *     controller unusable for the radio, which restarted the host and reset the board;
 *   * the camera streamed while the card was written, and the supply sagged.
 *
 * None of those is a bug in a driver. Each is the system wanting the same resource twice with no
 * place that knows it. This is that place.
 *
 * The model is the one every desktop and phone uses, cut down to fit a microcontroller:
 *
 *   * a driver registers a device once, at boot, with the operations that bring it up and shut it
 *     down (registering is static; nothing is loaded from disk - this is not a PC);
 *   * a caller acquires the device under its own name, and gets an error, not a race, when someone
 *     else holds it;
 *   * a holder with higher priority may preempt a lower one (an application taking the microphone
 *     from the wake engine), and the manager calls the displaced holder's release hook so it can
 *     stand down properly instead of being raced;
 *   * acquire/release are reference counted, so nested use inside one subsystem is free;
 *   * the state of every device is visible from the console, which is the part that turns "the board
 *     rebooted again" into "the speaker was held by the wake engine".
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define TG_DEV_NAME_MAX 16
#define TG_DEV_OWNER_MAX 24
#define TG_DEV_MAX 12

/* A device is brought up on first acquire and shut down on last release, unless the driver says it
 * is always on (the panel, the bus the radio needs). */
typedef struct tg_dev_ops {
    /* Called once, before the first holder gets the device. Return 0 on success. */
    int (*up)(const void *arg);
    /* Called after the last holder lets go. May be NULL for always-on devices. */
    void (*down)(void);
} tg_dev_ops_t;

typedef struct tg_dev_desc {
    const char *name;
    /* Higher wins when two holders want the same device. 0 is an application, 1 the shell,
     * 2 something the device cannot work without. */
    int priority;
    bool always_on;
    tg_dev_ops_t ops;
} tg_dev_desc_t;

/* Register a device. Call once per device during boot; re-registering the same name updates it. */
void tg_dev_register(const tg_dev_desc_t *desc);

/* Take the device for `owner`. Returns 0 on success, -1 if it is held by someone with equal or
 * higher priority (or the bring-up failed). If `arg` is not NULL it is handed to up(). */
int tg_dev_acquire(const char *name, const char *owner, const void *arg);

/* Same, but the caller states its own priority for this claim. A higher one displaces the current holder,
 * which is expected to notice through tg_dev_held_by() and stand down. */
int tg_dev_acquire_prio(const char *name, const char *owner, const void *arg, int prio);

/* Priorities used on this board. */
#define TG_DEV_PRIO_WAKE      0
#define TG_DEV_PRIO_RECORDER  1
#define TG_DEV_PRIO_ASSISTANT 2

/* Give the device back. Reference counted, so it is safe to call once per acquire. */
void tg_dev_release(const char *name, const char *owner);

/* Is `owner` (or anyone, when NULL) holding this device? */
bool tg_dev_held_by(const char *name, const char *owner);

/* Log every device and who holds it. */
void tg_dev_dump(void);

/** How many devices are registered. */
int tg_dev_count(void);

/* Fill in up to `max` entries for the console. Returns how many were written. */
int tg_dev_snapshot(char names[][TG_DEV_NAME_MAX], char owners[][TG_DEV_OWNER_MAX], int *refs,
                    int *ups, int max);
