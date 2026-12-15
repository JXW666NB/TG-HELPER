/*

 * tg_shell - C-level control API.
 *
 * The shell can be driven from outside (serial, HTTP, BLE) so the UI can be
 * exercised without a hand in front of the sensor.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Feed a gesture ("left"/"right"/"up"/"down"/"forward"/"back"/
 * "clockwise"/"counterclockwise"/"wave"). Returns false if the shell is not
 * running. */
/* Resident Bluetooth advertising: the glasses are discoverable as soon as the firmware runs, with no
 * application involved. The preference is persisted, so the settings page can switch it off for good. */
/* Called by the console once the co-processor controller is initialised and enabled. Starting the service before
 * that only produces HCI timeouts, so the request is an event instead of a guessed delay. */
void tg_shell_ble_hw_ready(void);

/* Show the phone / computer link state on the clock page. */
void tg_shell_link_state(int phone, int pc);
void tg_shell_link_wifi(int up);

/* Computer pairing (address + key), stored in NVS so a wedged card cannot break it. */
void tg_shell_pc_set(const char *url, const char *key);
void tg_shell_pc_task_set(const char *text);
void tg_shell_iot_cmd_set(const char *device, const char *command);
const char *tg_shell_pc_task_take(void);
const char *tg_shell_pc_url(void);
const char *tg_shell_pc_key(void);
/* System question dialog: right swipe confirms, left swipe refuses. */
void tg_shell_ask_show(const char *text, int kind);
int  tg_shell_ask_answer(void);
bool tg_shell_ask_live(void);
void tg_shell_ask_reset(void);

bool tg_shell_ble_adv_want(void);
bool tg_shell_ble_adv_up(void);
void tg_shell_ble_adv_set(bool on);

bool tg_shell_inject(const char *name);

/* Switch page: home / menu / settings / guide. */
void tg_shell_gesture(const char *gesture);
/* Set the volume and show the volume overlay, the same one the rotate gesture shows. */
void tg_shell_set_volume(int volume);
int tg_shell_volume(void);
bool tg_shell_set_page(const char *name);

int tg_shell_selection(void);
int tg_shell_slots(void);
bool tg_shell_running(void);

/* Hand the screen to a Python app: the shell stops drawing and queues gestures
 * for the app instead. */
/* Where the splash screen hands over: "guide" on first boot, "home" after. */
void tg_shell_set_boot_target(const char *page);

void tg_shell_app_begin(void);
void tg_shell_app_end(void);
bool tg_shell_app_active(void);
const char *tg_shell_app_event(void);
void tg_shell_mark_guide_done(void);
void tg_shell_set_apps(const char **ids, const char **labels, const char **vers, int count);
void tg_shell_request_app(const char *name);

/* Open an application (or a built-in page) by its menu id from outside the shell; returns true when found. */
bool tg_shell_open_app_by_id(const char *id);
void tg_host_run_app(void);
void tg_shell_repl_break(void);
bool tg_shell_take_app_request(char *buf, size_t len);

/* Snapshot for remote clients: page index, guide step, volume (any may be NULL). */
void tg_shell_state(int *page_index, int *guide_step, int *volume);

/* Diagnostics: rendered frames so far, and the smallest free stack (bytes) the
 * shell task has had - a shrinking high-water mark means the task needs a
 * bigger stack. */
int tg_shell_frames(void);
int tg_shell_stack_free(void);

/* Draw the "forwarding to the phone" panel (black, clock, note). */
void tg_shell_draw_forward(void);

#ifdef __cplusplus
}

#endif

void tg_shell_ask_set(const char *text);
const char *tg_shell_ask_take(void);

void tg_shell_config_set(const char *text);
const char *tg_shell_config_take(void);

int tg_shell_wake_probes(void);

void tg_shell_wake_hits(int *hits, int *score1000, int *rms, int *floor_rms);

/* Start the shell from C, without Python (used by the system boot). */
void tg_shell_boot(void);

void tg_shell_ai_scroll_to_line(int line);
/* Last Python application failure, for the console. */
const char *tg_shell_app_error(void);
int tg_shell_app_ids(const char **out, int max);
/* Open a Python application by id, the same path the menu uses. */
bool tg_shell_open_app(const char *id);
