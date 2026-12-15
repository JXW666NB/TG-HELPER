/*
 * tg_input - unified input events for TGOS.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * Right now this wraps the PAJ7620U2 gesture sensor on the shared I2C bus
 * (SDA=GPIO7, SCL=GPIO8, address 0x73). The system UI and Python apps read
 * events through the same API, so adding an IMU or keys later does not change
 * callers.
 *
 * Polling model: the caller polls (or the C shell polls once per frame). The
 * sensor latches a gesture in its interrupt flags, so a poll right after a
 * gesture returns it exactly once.
 */

#include "../tg_devmgr/tg_devmgr.h"
#include <string.h>

#include "py/runtime.h"
#include "py/obj.h"

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include <math.h>

#include "paj7620.h"
#include "mpu6050.h"
#include "tg_input.h"

#define TG_I2C_SDA 7
#define TG_I2C_SCL 8
#define PAJ7620_ADDR 0x73

/* The two sensors are devices too: the gesture sensor reads the hand in front of the lens and the IMU reads the
 * head, and both are shared by the shell, the applications and the wake logic. Registering them makes "who is
 * using the IMU" answerable from the console instead of a guess.
 *
 * They are held by "input" for the session: unlike the camera or the speaker there is no scenario where somebody
 * else should own the accelerometer, but the registry still records that they exist and who has them. */
static bool s_sensors_leased;
static const tg_dev_desc_t s_gesture_desc = {
    .name = "gesture",
    .priority = 1,
    .always_on = true,
    .ops = { .up = NULL, .down = NULL },
};
static const tg_dev_desc_t s_imu_desc = {
    .name = "imu",
    .priority = 1,
    .always_on = true,
    .ops = { .up = NULL, .down = NULL },
};

static const char *TAG = "tg_input";

static const char *canonical_name(const char *name);

/* Retrying the I2C probes on every poll starved the UI: each failed MPU init
 * blocked for about a second, so the shell could not redraw. Attempts are now
 * spaced out. */
static int64_t s_last_open_try_ms;

/* ---------------------------------------------------------------------------
 * The sensors are sampled by a task of their own. Consumers (the C shell, any
 * Python code) only ever read the queue and the cached values below - no I2C in
 * their path, so a slow or missing sensor can never stall the UI.
 * ------------------------------------------------------------------------- */
/* One slot, no queue: the sampler only ever publishes the latest gesture and a
 * sequence number. Nothing accumulates, so no burst of input can wedge the
 * consumer or fill a buffer. */
#define GEST_LEN 16
static volatile char s_gest[GEST_LEN];
static volatile uint32_t s_gest_seq;
static volatile int64_t s_gest_us;
/* Diagnostics: why a gesture did or did not reach the shell. The sampler and the
 * shell share core 1, so poll/raw/event counts tell "sensor never saw it" apart
 * from "shell ate it". */
static volatile unsigned s_stat_polls, s_stat_err, s_stat_raw, s_stat_ev;
static volatile uint8_t s_stat_f1, s_stat_f2;
static volatile int64_t s_stat_raw_us;
static portMUX_TYPE s_gest_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_task_run;
static TaskHandle_t s_task;
static float s_cache_ax, s_cache_ay, s_cache_az;

static void evt_push(const char *g)
{
    if (g == NULL || g[0] == 0) {
        return;
    }
    taskENTER_CRITICAL(&s_gest_mux);
    size_t n = 0;
    for (; g[n] && n < GEST_LEN - 1; n++) {
        s_gest[n] = g[n];
    }
    s_gest[n] = 0;
    s_gest_seq++;
    s_gest_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_gest_mux);
}

static const char *evt_pop(void)
{
    static char out[GEST_LEN];
    static uint32_t seen;
    if (s_gest_seq == seen) {
        return NULL;                     /* nothing new since the last read */
    }
    taskENTER_CRITICAL(&s_gest_mux);
    seen = s_gest_seq;
    size_t n = 0;
    for (; s_gest[n] && n < GEST_LEN - 1; n++) {
        out[n] = s_gest[n];
    }
    out[n] = 0;
    taskEXIT_CRITICAL(&s_gest_mux);
    return out;
}
static int64_t s_last_imu_try_ms;
static void imu_zero(void);

static i2c_master_bus_handle_t s_bus;
static bool s_ready;
static uint16_t s_part_id;

/* ---- IMU alternative control mode ----------------------------------------
 * The glasses can be driven by head movement instead of hand gestures. Both
 * paths produce the same gesture names, so the UI does not care which is on. */
static bool s_imu_ready;
static bool s_imu_mode;
static float s_tilt_roll, s_tilt_pitch;
static float s_base_roll, s_base_pitch;   /* zero point captured on mode entry */
static float s_peak_roll, s_peak_pitch;   /* largest |angle| seen since last reset */
static bool s_have_base;
static bool s_still;                       /* device is being held steady */
static int64_t s_still_ms;                 /* how long it has been steady */
static float s_prev_ax, s_prev_ay, s_prev_az;

/* Linear acceleration (gravity removed) gives what the gyro cannot: whether the
 * glasses are moving at all, taps, and shakes. */
static float s_lin_mag;          /* |a| - 1 g, magnitude of linear acceleration */
static float s_gyro_mag_dps;     /* |gx|+|gy|+|gz| */
static bool s_moving;            /* tilt readings are frozen while moving */
static float s_frozen_roll, s_frozen_pitch;
static bool s_tap_armed = true;
static int64_t s_last_tap_ms;
static int s_lin_hist[8];        /* recent "big acceleration" flags, 20 Hz ring */
static int s_lin_idx;
static int s_tap_count;
static bool s_armed_h, s_armed_v;      /* hysteresis latches */
static int64_t s_last_nod_ms;

/* --------------------------------------------------------------- helpers */

/* Non-raising bring-up: safe to call from a FreeRTOS task (no mp_raise). */
static void sensors_register(void);
static esp_err_t input_open_err(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (s_last_open_try_ms != 0 && (now_ms - s_last_open_try_ms) < 2000) {
        return ESP_ERR_NOT_FOUND;   /* already known absent, do not block again */
    }
    s_last_open_try_ms = now_ms;

    if (s_bus == NULL) {
        i2c_master_bus_config_t cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = TG_I2C_SDA,
            .scl_io_num = TG_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2c bus init failed (%d)", (int)err);
            return err;
        }
    }

    /* The PAJ7620 powers up slowly (measured on battery power: it can need
     * several hundred ms and a retry before it answers on I2C), so probing
     * once right after boot is not enough. Retry like the firmware driver does. */
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 10; attempt++) {
        err = paj7620_probe(s_bus, PAJ7620_ADDR, &s_part_id);
        if (err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "PAJ7620 probe attempt %d failed, retrying", attempt + 1);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PAJ7620 not found (%d)", (int)err);
        return err;
    }
    err = paj7620_gesture_init(s_bus, PAJ7620_ADDR);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gesture init failed (%d)", (int)err);
        return err;
    }
    s_ready = true;
    ESP_LOGI(TAG, "PAJ7620 ready (part id 0x%04x) on SDA%d/SCL%d",
             s_part_id, TG_I2C_SDA, TG_I2C_SCL);
    sensors_register();
    return ESP_OK;
}

/* Python-facing wrapper: raises so the REPL shows a useful message. */
/* Register and take the two sensors. Called from input_open(), which both the shell (the C poll path) and Python
 * (tg_input) go through, so the registry knows about them as soon as anything touches the input subsystem - not
 * only when a Python application happens to import the module. */
static void sensors_register(void)
{
    tg_dev_register(&s_gesture_desc);
    tg_dev_register(&s_imu_desc);
    if (!s_sensors_leased) {
        tg_dev_acquire("gesture", "input", NULL);
        tg_dev_acquire("imu", "input", NULL);
        s_sensors_leased = true;
    }
}

static void input_open(void)
{
    esp_err_t err = input_open_err();
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError,
                          MP_ERROR_TEXT("tg_input: init failed (%d)"), (int)err);
    }
}

/* ---------------------------------------------------------------- IMU mode */

/* Thresholds target deliberate control, not subtle motion: the wearer moves
 * decisively when they mean to operate the glasses, and asking for a big
 * movement is what keeps walking and casual head turns from triggering it. */
#define TILT_H_ENTER 14.0f   /* a comfortable deliberate head tilt */
#define TILT_H_EXIT   6.0f   /* back near centre to re-arm */
#define TILT_V_ENTER 12.0f
#define TILT_V_EXIT   5.0f
#define NOD_RATE_DPS 150.0f  /* measured head nods are ~150-250 dps */
#define NOD_COOLDOWN_MS 700

/* Adaptive zero: while the glasses are held still, the neutral point slowly
 * follows the current attitude. Without this, a user who enables the mode while
 * leaning, walking or lying down would keep a permanently skewed zero. */
#define STILL_GYRO_DPS   22.0f   /* below this the head is considered steady */
#define STILL_ACC_JITTER 0.05f   /* g, sample-to-sample movement */
#define STILL_SETTLE_MS  2000    /* steady this long before adapting */
/* Very slow on purpose: a fast zero eats the deliberate head movements the user
 * is trying to make (measured: 2 s time constant made tilts disappear). */
#define ADAPT_ALPHA      0.003f

/* Acceleration features */
/* Casual walking oscillates around 0.2-0.4 g; a deliberate knock or shake is
 * far sharper, so the thresholds sit well above daily noise. */
#define MOTION_LIN_G     0.85f
#define MOTION_GYRO_DPS  220.0f
#define TAP_G_ENTER      0.90f
#define TAP_G_RELEASE    0.40f
#define TAP_COOLDOWN_MS  450
#define SHAKE_WINDOW     8
#define SHAKE_HITS       5

static esp_err_t imu_open_err(void)
{
    if (s_imu_ready) {
        return ESP_OK;
    }
    if (s_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (s_last_imu_try_ms != 0 && (now_ms - s_last_imu_try_ms) < 5000) {
        return ESP_ERR_NOT_FOUND;   /* back off, retrying every poll froze the UI */
    }
    s_last_imu_try_ms = now_ms;
    esp_err_t err = mpu6050_init(s_bus, 0x68);
    for (int i = 0; i < 3 && err != ESP_OK; i++) {
        vTaskDelay(pdMS_TO_TICKS(120));
        err = mpu6050_init(s_bus, 0x68);
    }
    if (err == ESP_OK) {
        s_imu_ready = true;
        ESP_LOGI(TAG, "MPU ready (WHO_AM_I 0x%02x)", mpu6050_who_am_i());
        imu_zero();
    } else {
        ESP_LOGE(TAG, "MPU not found (%d)", (int)err);
    }
    return err;
}

static float clampf(float v)
{
    return (v > 1.0f) ? 1.0f : (v < -1.0f) ? -1.0f : v;
}

/* The sensor sits on the temple arm, so which axis carries gravity depends on
 * how it was glued in. Pick the dominant gravity axis and treat the other two
 * as the tilt plane.
 *
 * The reported angles are relative to an adaptive zero point: whenever the head
 * is held still for a moment, the zero creeps towards the current attitude. So
 * it does not matter whether the wearer was upright, reclining or walking when
 * the mode was enabled - the neutral position converges on how they actually
 * hold their head. */
static void imu_update_tilt(void)
{
    mpu6050_data_t d;
    if (mpu6050_read(&d) != ESP_OK) {
        return;
    }
    s_cache_ax = d.ax;
    s_cache_ay = d.ay;
    s_cache_az = d.az;
    const float rad2deg = 57.29578f;
    const float ax = fabsf(d.ax), ay = fabsf(d.ay), az = fabsf(d.az);

    float roll, pitch;
    if (az >= ax && az >= ay) {
        roll = asinf(clampf(d.ay)) * rad2deg;
        pitch = asinf(clampf(d.ax)) * rad2deg;
    } else if (ax >= ay) {
        roll = asinf(clampf(d.ay)) * rad2deg;
        pitch = asinf(clampf(d.az)) * rad2deg;
    } else {
        roll = asinf(clampf(d.ax)) * rad2deg;
        pitch = asinf(clampf(d.az)) * rad2deg;
    }

    /* --- linear acceleration: |a| minus the 1 g that gravity always gives --- */
    const float a_mag = sqrtf(d.ax * d.ax + d.ay * d.ay + d.az * d.az);
    s_lin_mag = fabsf(a_mag - 1.0f);

    const float gyro_mag = fabsf(d.gx) + fabsf(d.gy) + fabsf(d.gz);
    s_gyro_mag_dps = gyro_mag;

    /* Movement (walking, turning the head quickly) adds linear acceleration on
     * top of the gravity vector, which corrupts the tilt reading. Freeze the
     * reported angle while that is happening so the cursor cannot run away. */
    s_moving = (s_lin_mag > MOTION_LIN_G) || (gyro_mag > MOTION_GYRO_DPS);

    const float jitter = fabsf(d.ax - s_prev_ax) + fabsf(d.ay - s_prev_ay) + fabsf(d.az - s_prev_az);
    s_prev_ax = d.ax;
    s_prev_ay = d.ay;
    s_prev_az = d.az;

    const bool steady = (gyro_mag < STILL_GYRO_DPS) && (jitter < STILL_ACC_JITTER);
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (!steady) {
        s_still = false;
        s_still_ms = 0;
    } else if (!s_still) {
        s_still = true;
        s_still_ms = now_ms;
    }

    if (!s_have_base) {
        s_base_roll = roll;
        s_base_pitch = pitch;
        s_have_base = true;
    } else if (s_still && (now_ms - s_still_ms) > STILL_SETTLE_MS) {
        /* slow pull towards the current attitude */
        s_base_roll += (roll - s_base_roll) * ADAPT_ALPHA;
        s_base_pitch += (pitch - s_base_pitch) * ADAPT_ALPHA;
    }

    if (s_moving) {
        s_tilt_roll = s_frozen_roll;   /* hold the last stable reading */
        s_tilt_pitch = s_frozen_pitch;
        return;
    }
    s_frozen_roll = roll - s_base_roll;
    s_frozen_pitch = pitch - s_base_pitch;
    s_tilt_roll = s_frozen_roll;
    s_tilt_pitch = s_frozen_pitch;

    /* remember how far the head actually went, so tuning uses real numbers */
    if (fabsf(s_tilt_roll) > s_peak_roll) {
        s_peak_roll = fabsf(s_tilt_roll);
    }
    if (fabsf(s_tilt_pitch) > s_peak_pitch) {
        s_peak_pitch = fabsf(s_tilt_pitch);
    }
}

/* Capture the neutral position from steady samples only. Movement during
 * calibration is the classic way to end up with a crooked zero, so samples are
 * skipped while the device is moving, and the adaptive zero keeps refining it
 * afterwards anyway. */
static void imu_zero(void)
{
    float r = 0, p = 0;
    int n = 0;
    s_have_base = false;
    for (int i = 0; i < 40 && n < 12; i++) {
        mpu6050_data_t d;
        if (mpu6050_read(&d) == ESP_OK) {
            const float gyro_mag = fabsf(d.gx) + fabsf(d.gy) + fabsf(d.gz);
            const float jitter = fabsf(d.ax - s_prev_ax) + fabsf(d.ay - s_prev_ay) + fabsf(d.az - s_prev_az);
            s_prev_ax = d.ax;
            s_prev_ay = d.ay;
            s_prev_az = d.az;
            if (gyro_mag < STILL_GYRO_DPS * 2.0f && jitter < STILL_ACC_JITTER * 2.0f) {
                imu_update_tilt();
                r += s_base_roll;
                p += s_base_pitch;
                n++;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    if (n > 0) {
        s_base_roll = r / n;
        s_base_pitch = p / n;
        s_have_base = true;
        ESP_LOGI(TAG, "IMU zero from %d still samples: roll %.1f pitch %.1f", n, s_base_roll, s_base_pitch);
    } else {
        s_have_base = false; /* fall back to first sample */
        ESP_LOGW(TAG, "IMU zero: no still samples, using first reading");
    }
    s_tilt_roll = s_tilt_pitch = 0.0f;
}

/* Turn the current tilt into a discrete gesture, once per movement. */
static const char *imu_poll(void)
{
    if (!s_imu_ready) {
        if (imu_open_err() != ESP_OK) {
            return NULL;
        }
    }
    imu_update_tilt();

    /* horizontal */
    if (s_armed_h) {
        if (s_tilt_roll <= -TILT_H_ENTER) {
            s_armed_h = false;
            return "left";
        }
        if (s_tilt_roll >= TILT_H_ENTER) {
            s_armed_h = false;
            return "right";
        }
    } else if (s_tilt_roll > -TILT_H_EXIT && s_tilt_roll < TILT_H_EXIT) {
        s_armed_h = true;
    }

    /* vertical */
    if (s_armed_v) {
        if (s_tilt_pitch <= -TILT_V_ENTER) {
            s_armed_v = false;
            return "up";
        }
        if (s_tilt_pitch >= TILT_V_ENTER) {
            s_armed_v = false;
            return "down";
        }
    } else if (s_tilt_pitch > -TILT_V_EXIT && s_tilt_pitch < TILT_V_EXIT) {
        s_armed_v = true;
    }

    /* --- acceleration features (measured above by imu_update_tilt) --- */
    const int64_t now = esp_timer_get_time() / 1000;

    /* record a "big acceleration" sample for shake detection */
    s_lin_hist[s_lin_idx] = (s_lin_mag > (TAP_G_RELEASE + 0.05f)) ? 1 : 0;
    s_lin_idx = (s_lin_idx + 1) % SHAKE_WINDOW;
    int hits = 0;
    for (int i = 0; i < SHAKE_WINDOW; i++) {
        hits += s_lin_hist[i];
    }

    /* Tap: one sharp spike. A tap also counts as movement, so this must not be
     * gated on !s_moving - that made it never fire at all. */
    if (s_tap_armed && s_lin_mag > TAP_G_ENTER) {
        s_tap_armed = false;
        s_last_tap_ms = now;
        s_tap_count++;
        return "forward";                 /* knock on the frame = confirm */
    }
    if (!s_tap_armed && s_lin_mag < TAP_G_RELEASE && (now - s_last_tap_ms) > 120) {
        s_tap_armed = true;
    }

    /* shake: many big samples in a short window -> exit */
    if (hits >= SHAKE_HITS && (now - s_last_nod_ms) > NOD_COOLDOWN_MS) {
        s_last_nod_ms = now;
        for (int i = 0; i < SHAKE_WINDOW; i++) {
            s_lin_hist[i] = 0;
        }
        return "back";
    }

    /* nod = confirm, tilt head back = back (gyro based, complements taps) */
    mpu6050_data_t d;
    if (mpu6050_read(&d) == ESP_OK) {
        if ((now - s_last_nod_ms) > NOD_COOLDOWN_MS) {
            if (d.gy <= -NOD_RATE_DPS) {
                s_last_nod_ms = now;
                return "forward";
            }
            if (d.gy >= NOD_RATE_DPS) {
                s_last_nod_ms = now;
                return "back";
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ public API */

static mp_obj_t py_init(void)
{
    input_open();
    return mp_obj_new_int(s_part_id);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_init_obj, py_init);

/* poll() -> gesture name (str) or None */
static mp_obj_t py_poll(void)
{
    input_open();
    uint8_t f1 = 0, f2 = 0;
    esp_err_t err = paj7620_read_flags(&f1, &f2);
    if (err != ESP_OK) {
        return mp_const_none;
    }
    const char *name = canonical_name(paj7620_gesture_name(f1, f2));
    if (name == NULL) {
        return mp_const_none;
    }
    return mp_obj_new_str(name, strlen(name));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_poll_obj, py_poll);

/* raw() -> (flag1, flag2) */
static mp_obj_t py_raw(void)
{
    input_open();
    uint8_t f1 = 0, f2 = 0;
    esp_err_t err = paj7620_read_flags(&f1, &f2);
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError,
                          MP_ERROR_TEXT("tg_input: read failed (%d)"), (int)err);
    }
    mp_obj_t t[2] = {mp_obj_new_int(f1), mp_obj_new_int(f2)};
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_raw_obj, py_raw);

/* set_range(max_z=0x18, light_thd=0x80, start_thd=0x80) */
static mp_obj_t py_set_range(size_t n_args, const mp_obj_t *args)
{
    input_open();
    uint8_t max_z = (n_args >= 1) ? (uint8_t)mp_obj_get_int(args[0]) : 0x18;
    uint8_t light = (n_args >= 2) ? (uint8_t)mp_obj_get_int(args[1]) : 0x80;
    uint8_t start = (n_args >= 3) ? (uint8_t)mp_obj_get_int(args[2]) : 0x80;
    esp_err_t err = paj7620_set_range(max_z, light, start);
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError,
                          MP_ERROR_TEXT("tg_input: set_range failed (%d)"), (int)err);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_set_range_obj, 0, 3, py_set_range);

/* mode(imu=None) -> current mode; with an argument switches gesture/IMU */
static mp_obj_t py_mode(size_t n_args, const mp_obj_t *args)
{
    if (n_args >= 1) {
        const bool want_imu = mp_obj_get_int(args[0]) != 0;
        if (want_imu) {
            input_open();
            esp_err_t err = imu_open_err();
            if (err != ESP_OK) {
                mp_raise_msg_varg(&mp_type_RuntimeError,
                                  MP_ERROR_TEXT("tg_input: imu init failed (%d)"), (int)err);
            }
        }
        s_imu_mode = want_imu;
        s_armed_h = s_armed_v = true;
    }
    return mp_obj_new_int(s_imu_mode ? 1 : 0);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_mode_obj, 0, 1, py_mode);

/* tilt() -> (roll, pitch, ax, ay, az) for debugging the IMU mode */
static mp_obj_t py_tilt(void)
{
    input_open();
    if (imu_open_err() != ESP_OK) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_input: imu not available"));
    }
    /* cached by the sampler task: no I2C from the Python thread */
    mp_obj_t t[7] = {
        mp_obj_new_float(s_tilt_roll),
        mp_obj_new_float(s_tilt_pitch),
        mp_obj_new_float(s_cache_ax),
        mp_obj_new_float(s_cache_ay),
        mp_obj_new_float(s_cache_az),
        mp_obj_new_float(s_base_roll),
        mp_obj_new_bool(s_still),
    };
    return mp_obj_new_tuple(7, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_tilt_obj, py_tilt);

/* motion() -> (lin_g, gyro_dps, moving, taps) for tuning the accel features */
static mp_obj_t py_motion(void)
{
    input_open();
    if (imu_open_err() != ESP_OK) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_input: imu not available"));
    }
    imu_update_tilt();
    mp_obj_t t[4] = {
        mp_obj_new_float(s_lin_mag),
        mp_obj_new_float(s_gyro_mag_dps),
        mp_obj_new_bool(s_moving),
        mp_obj_new_int(s_tap_count),
    };
    return mp_obj_new_tuple(4, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_motion_obj, py_motion);

/* peaks() -> (max_roll, max_pitch) since the last call; resets them */
static mp_obj_t py_peaks(void)
{
    mp_obj_t t[2] = {mp_obj_new_float(s_peak_roll), mp_obj_new_float(s_peak_pitch)};
    s_peak_roll = 0.0f;
    s_peak_pitch = 0.0f;
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_peaks_obj, py_peaks);

/* reset_peaks() -- clear without reading */
static mp_obj_t py_reset_peaks(void)
{
    s_peak_roll = 0.0f;
    s_peak_pitch = 0.0f;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_reset_peaks_obj, py_reset_peaks);

/* calibrate() -- re-capture the neutral position (wear the glasses as usual) */
static mp_obj_t py_calibrate(void)
{
    input_open();
    if (imu_open_err() != ESP_OK) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_input: imu not available"));
    }
    imu_zero();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_calibrate_obj, py_calibrate);

static mp_obj_t py_info(void)
{
    mp_obj_t dict = mp_obj_new_dict(3);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_ready), mp_obj_new_bool(s_ready));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_part_id), mp_obj_new_int(s_part_id));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_sda), mp_obj_new_int(TG_I2C_SDA));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_scl), mp_obj_new_int(TG_I2C_SCL));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

static const mp_rom_map_elem_t tg_input_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_input)},
    {MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&py_init_obj)},
    {MP_ROM_QSTR(MP_QSTR_poll), MP_ROM_PTR(&py_poll_obj)},
    {MP_ROM_QSTR(MP_QSTR_raw), MP_ROM_PTR(&py_raw_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_range), MP_ROM_PTR(&py_set_range_obj)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_mode), MP_ROM_PTR(&py_mode_obj)},
    {MP_ROM_QSTR(MP_QSTR_tilt), MP_ROM_PTR(&py_tilt_obj)},
    {MP_ROM_QSTR(MP_QSTR_calibrate), MP_ROM_PTR(&py_calibrate_obj)},
    {MP_ROM_QSTR(MP_QSTR_motion), MP_ROM_PTR(&py_motion_obj)},
    {MP_ROM_QSTR(MP_QSTR_peaks), MP_ROM_PTR(&py_peaks_obj)},
    {MP_ROM_QSTR(MP_QSTR_reset_peaks), MP_ROM_PTR(&py_reset_peaks_obj)},
};
static MP_DEFINE_CONST_DICT(tg_input_globals, tg_input_globals_table);

const mp_obj_module_t tg_input_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_input_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_input, tg_input_module);


/* --------------------------- C API for tg_shell --------------------------- */

/* One stable contract for callers: the driver's short upper-case names are
 * mapped to full lower-case words. */
static const char *canonical_name(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    if (strcmp(name, "FWD") == 0) {
        return "forward";       /* hand towards the sensor  -> confirm */
    }
    if (strcmp(name, "BACK") == 0) {
        return "back";          /* hand away from sensor    -> back/exit */
    }
    if (strcmp(name, "CW") == 0) {
        return "clockwise";     /* -> volume up */
    }
    if (strcmp(name, "CCW") == 0) {
        return "counterclockwise"; /* -> volume down */
    }

    static char buf[16];
    size_t i = 0;
    for (; name[i] != 0 && i < sizeof(buf) - 1; i++) {
        char c = name[i];
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    buf[i] = 0;
    return buf;
}

static void input_task(void *arg)
{
    (void)arg;
    while (s_task_run) {
        if (s_imu_mode) {
            if (!s_imu_ready) {
                imu_open_err();          /* internally throttled */
            } else {
                const char *g = imu_poll();
                if (g != NULL) {
                    evt_push(g);
                }
            }
        } else {
            if (!s_ready) {
                input_open_err();        /* internally throttled */
            } else {
                uint8_t f1 = 0, f2 = 0;
                s_stat_polls++;
                esp_err_t rerr = paj7620_read_flags(&f1, &f2);
                if (rerr != ESP_OK) {
                    /* PAJ7620 shares I2C with the ES8311 codec; a failed read must not
                     * drop a gesture whose flag is already latched. One quick retry. */
                    vTaskDelay(1);
                    rerr = paj7620_read_flags(&f1, &f2);
                }
                if (rerr == ESP_OK) {
                    if (f1 || f2) {
                        s_stat_raw++;
                        s_stat_f1 = f1;
                        s_stat_f2 = f2;
                        s_stat_raw_us = esp_timer_get_time();
                        const char *g = canonical_name(paj7620_gesture_name(f1, f2));
                        if (g != NULL) {
                            evt_push(g);
                            s_stat_ev++;
                        }
                    }
                } else {
                    s_stat_err++;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(s_imu_mode ? 20 : 20));
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

/* Start the sampler once; safe to call repeatedly. */
static void input_task_start(void)
{
    if (s_task != NULL) {
        return;
    }
    s_task_run = true;
    /* Priority 6, above the shell (5): at 4 the sampler was starved while the shell
     * redrew, so hand gestures arrived late or not at all (measured PITFALLS 9,
     * commit c6f8e5b). The revert 493dd4b set it back to 4 and it stayed lost. */
    if (xTaskCreatePinnedToCore(input_task, "tg_input", 4096, NULL, 6, &s_task, 1) != pdPASS) {
        s_task_run = false;
        s_task = NULL;
        ESP_LOGE(TAG, "input task create failed");
    }
}

/* Consumers only ever take an event from the queue. */
const char *tg_input_poll(void)
{
    return evt_pop();
}

void tg_input_stats(unsigned *polls, unsigned *errs, unsigned *raw, unsigned *events,
                    unsigned *f1, unsigned *f2, int *age_ms)
{
    if (polls) *polls = s_stat_polls;
    if (errs) *errs = s_stat_err;
    if (raw) *raw = s_stat_raw;
    if (events) *events = s_stat_ev;
    if (f1) *f1 = s_stat_f1;
    if (f2) *f2 = s_stat_f2;
    if (age_ms) *age_ms = (s_stat_raw_us != 0) ? (int)((esp_timer_get_time() - s_stat_raw_us) / 1000) : -1;
}

bool tg_input_ready(void)
{
    return s_imu_mode ? s_imu_ready : s_ready;
}

void *tg_input_bus(void)
{
    input_open();
    return (void *)s_bus;
}

/* The gesture sensor owns the shared bus; the codec sits on the same wires and needs
 * the same handle instead of opening a second one. */
i2c_master_bus_handle_t tg_input_i2c_bus(void)
{
    (void)input_open_err();
    return s_bus;
}

bool tg_input_set_mode(bool imu)
{
    input_task_start();
    if (imu && imu_open_err() != ESP_OK) {
        return false;
    }
    s_imu_mode = imu;
    s_armed_h = s_armed_v = true;
    return true;
}

bool tg_input_imu_mode(void)
{
    return s_imu_mode;
}

bool tg_input_open(void)
{
    input_task_start();
    return input_open_err() == ESP_OK;
}
