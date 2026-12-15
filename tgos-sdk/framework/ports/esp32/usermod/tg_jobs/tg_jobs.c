/*
 * tg_jobs - the job scheduler. See tg_jobs.h for why it exists.
 */
#include "tg_jobs.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "tg_jobs";

enum { JOB_FREE = 0, JOB_QUEUED, JOB_RUNNING, JOB_DONE, JOB_FAILED, JOB_WEDGED };

typedef struct {
    int state;
    char name[TG_JOB_NAME_MAX];
    tg_job_fn_t fn;
    void *arg;
    uint32_t deadline_ms;
    int64_t queued_us;
    int64_t started_us;
    int64_t ended_us;
} job_t;

static job_t s_jobs[TG_JOBS_MAX];
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_kick;
static volatile int s_current;          /* id running now, 0 when idle */
static volatile bool s_wedged;          /* a job overran its deadline and never returned */
static TaskHandle_t s_task;

const char *tg_job_state_name(int state)
{
    switch (state) {
    case JOB_QUEUED:  return "queue";
    case JOB_RUNNING: return "run";
    case JOB_DONE:    return "done";
    case JOB_FAILED:  return "fail";
    case JOB_WEDGED:  return "wedged";
    default:          return "free";
    }
}

static void jobs_worker(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_kick, portMAX_DELAY);

        int id = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < TG_JOBS_MAX; i++) {
            if (s_jobs[i].state == JOB_QUEUED) {
                id = i + 1;
                break;
            }
        }
        job_t job = { 0 };
        if (id > 0) {
            job = s_jobs[id - 1];
            s_jobs[id - 1].state = JOB_RUNNING;
            s_jobs[id - 1].started_us = esp_timer_get_time();
            s_current = id;
        }
        xSemaphoreGive(s_lock);
        if (id == 0) {
            continue;
        }

        ESP_LOGI(TAG, "job %d '%s' start", id, job.name);
        job.fn(job.arg);
        const int64_t ended = esp_timer_get_time();

        xSemaphoreTake(s_lock, portMAX_DELAY);
        const int64_t took_ms = (ended - job.started_us) / 1000;
        if (s_jobs[id - 1].state == JOB_WEDGED) {
            ESP_LOGW(TAG, "job %d '%s' finished after %d ms, past its deadline", id, job.name, (int)took_ms);
        } else {
            s_jobs[id - 1].state = JOB_DONE;
            ESP_LOGI(TAG, "job %d '%s' done in %d ms", id, job.name, (int)took_ms);
        }
        s_jobs[id - 1].ended_us = ended;
        s_current = 0;
        xSemaphoreGive(s_lock);
    }
}

bool tg_jobs_start(void)
{
    if (s_task != NULL) {
        return true;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        s_kick = xSemaphoreCreateBinary();
        if (s_lock == NULL || s_kick == NULL) {
            return false;
        }
    }
    if (xTaskCreate(jobs_worker, "tg_jobs", 6 * 1024, NULL, 3, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the worker");
        s_task = NULL;
        return false;
    }
    return true;
}

int tg_job_submit(const char *name, tg_job_fn_t fn, void *arg, uint32_t deadline_ms)
{
    if (fn == NULL || !tg_jobs_start()) {
        return 0;
    }
    if (s_wedged) {
        /* One stuck job must not become a pile of them: refuse until the board is restarted. */
        ESP_LOGW(TAG, "refusing '%s': a job is wedged", name ? name : "?");
        return 0;
    }
    int id = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < TG_JOBS_MAX; i++) {
        if (s_jobs[i].state == JOB_FREE || s_jobs[i].state == JOB_DONE ||
            s_jobs[i].state == JOB_FAILED || s_jobs[i].state == JOB_WEDGED) {
            memset(&s_jobs[i], 0, sizeof(s_jobs[i]));
            s_jobs[i].state = JOB_QUEUED;
            snprintf(s_jobs[i].name, sizeof(s_jobs[i].name), "%s", name ? name : "job");
            s_jobs[i].fn = fn;
            s_jobs[i].arg = arg;
            s_jobs[i].deadline_ms = deadline_ms;
            s_jobs[i].queued_us = esp_timer_get_time();
            id = i + 1;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    if (id == 0) {
        ESP_LOGW(TAG, "queue full, dropped '%s'", name ? name : "?");
        return 0;
    }
    xSemaphoreGive(s_kick);
    return id;
}

bool tg_job_should_stop(void)
{
    const int id = s_current;
    if (id <= 0) {
        return false;
    }
    bool stop = false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        const job_t *j = &s_jobs[id - 1];
        if (j->deadline_ms > 0 && j->started_us > 0) {
            const int64_t took_ms = (esp_timer_get_time() - j->started_us) / 1000;
            if (took_ms > (int64_t)j->deadline_ms) {
                s_jobs[id - 1].state = JOB_WEDGED;
                s_wedged = true;
                stop = true;
            }
        }
        xSemaphoreGive(s_lock);
    }
    return stop;
}

int tg_job_state(int id)
{
    if (id < 1 || id > TG_JOBS_MAX) {
        return -1;
    }
    return s_jobs[id - 1].state;
}

void tg_jobs_report(char *out, int cap)
{
    if (out == NULL || cap <= 0) {
        return;
    }
    /* The table is read under the same lock the worker writes it with: without it a report could see the state of
     * one update and the timestamps of another, which is how a finished job printed as "done" while its elapsed
     * time kept growing. */
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    int used = snprintf(out, cap, "[");
    const int64_t now = esp_timer_get_time();
    bool first = true;
    for (int i = 0; i < TG_JOBS_MAX && used < cap - 8; i++) {
        const job_t *j = &s_jobs[i];
        if (j->state == JOB_FREE) {
            continue;
        }
        const int64_t from = (j->state == JOB_RUNNING && j->started_us > 0) ? j->started_us
                           : (j->ended_us > 0 ? j->ended_us : j->queued_us);
        const int ms = (int)((now - from) / 1000);   /* int: the nano printf has no %lld */
        used += snprintf(out + used, cap - used, "%s{\"n\":\"%s\",\"s\":\"%s\",\"st\":%d,\"ms\":%d}",
                         first ? "" : ",", j->name, tg_job_state_name(j->state), j->state, ms);
        first = false;
    }
    snprintf(out + used, cap - used, "]");
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}
