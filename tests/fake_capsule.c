/*
 * fake_capsule — a tiny test capsule binary.
 *
 * Used by tests/e2e_supervisor.sh to verify picokube spawns,
 * supervises, and terminates capsule processes correctly without
 * needing a real picoweb install. Prints argv+envp to stdout and
 * sleeps until SIGTERM.
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv, char **envp) {
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);

    printf("[fake_capsule] pid=%d uid=%d gid=%d cwd_argv0=%s\n",
           (int)getpid(), (int)getuid(), (int)getgid(), argv[0]);
    for (int i = 0; i < argc; i++) printf("  argv[%d]=%s\n", i, argv[i]);
    for (int i = 0; envp[i]; i++)  printf("  env: %s\n", envp[i]);
    fflush(stdout);

    /* If --fail is passed, exit non-zero immediately. */
    for (int i = 0; i < argc; i++) if (strcmp(argv[i], "--fail") == 0) return 7;

    while (!g_stop) sleep(1);
    printf("[fake_capsule] pid=%d exiting cleanly\n", (int)getpid());
    return 0;
}
