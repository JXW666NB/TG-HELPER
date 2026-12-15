/*
 * tg_jobs - one scheduler for work that must not run in a request handler.
 *
 * Why this exists. Every serious failure on this board in the last weeks had the same shape: a request handler did
 * slow work inline. The HTTP server is a single task, so while /playwav drained the I2S buffer every other route
 * waited behind it, and when a storage read pulled a whole recording into memory the interpreter never became idle
 * again and the console died with it. Two ad-hoc worker tasks (install, playwav) were added one at a time to fix
 * the symptoms; this is the general mechanism those two were groping for.
 *
 * The model is the one a desktop or a phone uses, cut down for a microcontroller:
 *
 *   * a caller submits a named job with a deadline and gets an id back; it never does the work itself;
 *   * jobs run on a worker task that owns them, one at a time, in submission order;
 *   * the deadline is enforced: a job that overruns is marked wedged, which is visible from the console and stops
 *     new submissions from piling up behind it;
 *   * a job that wants to be interruptible polls tg_job_should_stop(), so a long job can stand down cleanly;
 *   * the state of every job - queued, running, done, failed, wedged - is readable from the console.
 *
 * Deliberately not here: preemption, priorities, time slicing, killing a thread. FreeRTOS cannot safely destroy a
 * task that is inside a driver, and pretending otherwise is how boards get corrupted. A wedged job is reported and
 * refuses company; it is not shot.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TG_JOBS_MAX 8
#define TG_JOB_NAME_MAX 16

typedef void (*tg_job_fn_t)(void *arg);

/* Start the worker. Idempotent; safe to call from any task. Returns false only if the task cannot be created. */
bool tg_jobs_start(void);

/* Queue a job. Returns the job id (1..TG_JOBS_MAX) or 0 when the queue is full or the scheduler is wedged.
 * deadline_ms: 0 means "no deadline"; anything else is how long the job may run before it is called wedged. */
int tg_job_submit(const char *name, tg_job_fn_t fn, void *arg, uint32_t deadline_ms);

/* Polled by long jobs: true when the scheduler wants this job to stop (its deadline passed). */
bool tg_job_should_stop(void);

/* State of one job: 0 queued, 1 running, 2 done, 3 failed, 4 wedged. -1 for an unknown id. */
int tg_job_state(int id);

/* JSON array of the jobs, for /ctl: [{"n":"playwav","s":"run","ms":120},...]. */
void tg_jobs_report(char *out, int cap);

/* Human-readable name of a state, for logs and the console page. */
const char *tg_job_state_name(int state);
