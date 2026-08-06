/*
 * supervisor.h — picohost reconciler + capsule process supervisor.
 *
 * Owns the actual fork/exec/reap loop. Runs on its own thread,
 * woken by both a 2-second timeout and SIGCHLD via signalfd.
 *
 * The control plane only mutates capsule cards in state.db; the
 * supervisor notices on its next reconcile and converges.
 */
#ifndef PICOHOST_SUPERVISOR_H
#define PICOHOST_SUPERVISOR_H

#include <stdbool.h>
#include <stdint.h>

struct picowal_client;

/* Block SIGCHLD on all threads. Must be called once, BEFORE any
 * thread is created (including the control plane). Returns 0 on
 * success, -1 on failure. */
int  picohost_supervisor_pre_thread_init(void);

/* Start the supervisor. Spawns one worker thread. `state` is a
 * client for picowald's state API (see picowal_client.h) — the
 * supervisor never opens state.db itself. `fence_sock` is the local
 * picowald data-fence socket path passed to clustered picoweb primaries
 * (may be NULL/"" when unused); `repl_token` is the picowal replication
 * token injected into clustered picoweb capsules via the PICOWAL_WRITE_TOKEN
 * env (never argv/log; may be NULL when no clustered picoweb runs here). */
int  picohost_supervisor_start(struct picowal_client *state, const char *node_id,
                               const char *fence_sock, const char *repl_token);

/* Stop the supervisor, terminate all running capsules. */
void picohost_supervisor_stop(void);

/* For tests / future /status endpoint — how many capsules are
 * currently in the running set. */
int  picohost_supervisor_running_count(void);

#endif
