/*
 * supervisor.h — picokube reconciler + capsule process supervisor.
 *
 * Owns the actual fork/exec/reap loop. Runs on its own thread,
 * woken by both a 2-second timeout and SIGCHLD via signalfd.
 *
 * The control plane only mutates capsule cards in state.db; the
 * supervisor notices on its next reconcile and converges.
 */
#ifndef PICOKUBE_SUPERVISOR_H
#define PICOKUBE_SUPERVISOR_H

#include <stdbool.h>
#include <stdint.h>

struct picowal;

/* Block SIGCHLD on all threads. Must be called once, BEFORE any
 * thread is created (including the control plane). Returns 0 on
 * success, -1 on failure. */
int  picokube_supervisor_pre_thread_init(void);

/* Start the supervisor. Spawns one worker thread. */
int  picokube_supervisor_start(struct picowal *h);

/* Stop the supervisor, terminate all running capsules. */
void picokube_supervisor_stop(void);

/* For tests / future /status endpoint — how many capsules are
 * currently in the running set. */
int  picokube_supervisor_running_count(void);

#endif
