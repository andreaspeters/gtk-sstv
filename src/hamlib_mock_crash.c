/* Mock libhamlib that crashes on rig_open to test the fork-based crash guard.
 *
 * This shared library exports the same symbol names as real libhamlib but
 * deliberately segfaults in rig_open.  The test harness loads it via
 * LD_LIBRARY_PATH so that dlopen("libhamlib.so") in hamlib.c finds this mock.
 *
 * After verifying that the fork guard catches the crash, the test process
 * continues normally. */
#include <string.h>

/* Force a segfault to simulate a broken libhamlib. */
static void crash(void) {
    volatile int *p = NULL;
    *p = 42;
}

/* All exported symbols match the real libhamlib API signatures. */
void *rig_init(int model) {
    (void)model;
    /* Return a fake "handle" — a non-NULL pointer to a dummy struct. */
    static int dummy;
    return &dummy;
}

int rig_open(void *rig) {
    (void)rig;
    crash();  /* Deliberate SIGSEGV */
    return 0;
}

int rig_close(void *rig) {
    (void)rig;
    return 0;
}

int rig_cleanup(void *rig) {
    (void)rig;
    return 0;
}

int rig_set_ptt(void *rig, int vfo, int tx) {
    (void)rig; (void)vfo; (void)tx;
    return 0;
}

int rig_set_conf(void *rig, long tok, const char *val) {
    (void)rig; (void)tok; (void)val;
    return 0;
}

long rig_token_lookup(void *rig, const char *name) {
    (void)rig;
    /* Return a non-zero token for known parameters. */
    if (strcmp(name, "rig_pathname") == 0) return 1;
    if (strcmp(name, "ptt_type") == 0) return 2;
    if (strcmp(name, "serial_speed") == 0) return 3;
    return 0;
}

int rig_set_debug(int level) {
    (void)level;
    return 0;
}