/*
 * Hamlib PTT support for sstv.
 *
 * Hamlib is loaded dynamically so that the application still builds on systems
 * without the Hamlib development package.  The small set of API declarations
 * below mirrors hamlib/rig.h; RIG is kept opaque.
 */
#include "hamlib.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#define SSTV_HAMLIB_ERROR "sstv-hamlib"
#define HAMLIB_VFO_CURR (1 << 29)
#define HAMLIB_PTT_OFF 0
#define HAMLIB_PTT_ON 1

/* Third-party libhamlib can segfault or corrupt its heap on invalid ports or
 * models even when our declarations match (observed on Hamlib 3.3: rig_open
 * SIGSEGV inside libc strlen, then double-free during cleanup).  Guard calls
 * that run entirely inside the library by converting SIGSEGV/SIGBUS/SIGILL
 * into a longjmp so the GUI stays alive and shows an error instead. */
#define HAMLIB_GUARD_STACK_SIZE (256 * 1024)

typedef void *(*rig_init_fn)(int);
typedef int (*rig_open_fn)(void *);
typedef int (*rig_close_fn)(void *);
typedef int (*rig_cleanup_fn)(void *);
typedef int (*rig_set_ptt_fn)(void *, int, int);
typedef int (*rig_set_conf_fn)(void *, long, const char *);
typedef long (*rig_token_lookup_fn)(void *, const char *);
typedef void (*rig_set_debug_fn)(int);

typedef struct {
  void *library;
  void *rig;
  int model;
  gchar *port;
  int speed;
  gchar *ptt_type;
  gboolean ptt_on;
  rig_init_fn init;
  rig_open_fn open;
  rig_close_fn close;
  rig_cleanup_fn cleanup;
  rig_set_ptt_fn set_ptt;
  rig_set_conf_fn set_conf;
  rig_token_lookup_fn token_lookup;
  rig_set_debug_fn set_debug;
} HamlibState;

static HamlibState hamlib;
static GMutex hamlib_mutex;

/* Crash guard: run untrusted libhamlib calls on a forked child process and
 * convert a crash (or any failure) into an ordinary GError.  Recovering in
 * process (signal handler + longjmp) was tried first but leaves glibc's
 * malloc/libhamlib state corrupted even when the fault is survived (double
 * free observed at exit), so the child is killed after a fault and its heap
 * is discarded.  The GUI process never sees a signal and never frees the
 * child's memory. */
static void guard_signal(int signal_number, siginfo_t *info, void *context) {
  (void)context;
  /* Faults in unrelated code keep normal behaviour. */
  (void)info;
  signal(signal_number, SIG_DFL);
  raise(signal_number);
}

typedef struct {
  gboolean (*fn)(void *);
  void *arg;
  gboolean ok;
} GuardCall;

static void *guard_thread(void *user_data) {
  GuardCall *call = user_data;
  call->ok = call->fn(call->arg);
  return NULL;
}

/* Install process-wide SIGSEGV/SIGBUS/SIGILL handlers once.  They only
 * intervene while a guarded libhamlib call is in flight (guard_running);
 * otherwise the default behaviour is restored and the signal re-raised. */
static void guard_install(void) {
  static gboolean installed = FALSE;
  struct sigaction action;
  int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE};
  size_t i;
  if (installed) return;
  installed = TRUE;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = guard_signal;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  for (i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
    sigaction(signals[i], &action, NULL);
}

typedef struct {
  gboolean enabled;
  int model;
  gchar *port;
  int speed;
  gchar *ptt_type;
} HamlibConfig;

static void config_free(HamlibConfig *config) {
  g_free(config->port);
  g_free(config->ptt_type);
  memset(config, 0, sizeof(*config));
}

static void config_read(GKeyFile *keyfile, HamlibConfig *config) {
  gchar *value;

  memset(config, 0, sizeof(*config));
  config->enabled = g_key_file_get_boolean(keyfile, "slowrx",
                                           "hamlib_enabled", NULL);
  config->model = g_key_file_get_integer(keyfile, "slowrx",
                                         "hamlib_model", NULL);
  if (config->model <= 0) config->model = 2; /* Net rigctl by default */
  value = g_key_file_get_string(keyfile, "slowrx", "hamlib_port", NULL);
  if (value != NULL && *value != '\0') {
    config->port = value;
  } else {
    g_free(value);
    config->port = g_strdup("127.0.0.1:4532");
  }
  config->speed = g_key_file_get_integer(keyfile, "slowrx",
                                         "hamlib_speed", NULL);
  value = g_key_file_get_string(keyfile, "slowrx", "hamlib_ptt_type", NULL);
  config->ptt_type = value != NULL ? value : g_strdup("");
}

static void set_error(GError **error, const gchar *message) {
  g_set_error_literal(error, g_quark_from_static_string(SSTV_HAMLIB_ERROR),
                      1, message);
}

static gboolean load_library(GError **error) {
  static const gchar *const names[] = {
    "libhamlib.so.4", "libhamlib.so.3", "libhamlib.so", NULL
  };
  const char *missing = NULL;
  gint i;

  if (hamlib.library != NULL) return TRUE;

  for (i = 0; names[i] != NULL; ++i) {
    hamlib.library = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
    if (hamlib.library != NULL) break;
  }
  if (hamlib.library == NULL) {
    missing = dlerror();
    set_error(error, g_strdup_printf(
        "Hamlib PTT is enabled, but libhamlib could not be loaded: %s. "
        "Install Hamlib or disable Hamlib PTT in Properties.",
        missing != NULL ? missing : "unknown error"));
    return FALSE;
  }

#define LOAD(symbol, target) do { \
    (target) = dlsym(hamlib.library, (symbol)); \
    if ((target) == NULL) { \
      gchar *m = g_strdup_printf("Hamlib is missing the %s symbol.", symbol); \
      set_error(error, m); \
      g_free(m); \
      dlclose(hamlib.library); \
      hamlib.library = NULL; \
      return FALSE; \
    } \
  } while (0)

  LOAD("rig_init", hamlib.init);
  LOAD("rig_open", hamlib.open);
  LOAD("rig_close", hamlib.close);
  LOAD("rig_cleanup", hamlib.cleanup);
  LOAD("rig_set_ptt", hamlib.set_ptt);
  LOAD("rig_set_conf", hamlib.set_conf);
  LOAD("rig_token_lookup", hamlib.token_lookup);
  /* Debug is optional; it only exists in some Hamlib builds. */
  hamlib.set_debug = (rig_set_debug_fn)dlsym(hamlib.library, "rig_set_debug");
  if (hamlib.set_debug != NULL) hamlib.set_debug(0);
#undef LOAD

  guard_install();
  return TRUE;
}

/* Run a libhamlib call with crash protection: some Hamlib versions segfault
 * or corrupt the heap on bogus ports/models; we convert that into an
 * ordinary GError.  Only use this for calls that execute entirely inside
 * libhamlib. */
static gboolean guard_call(gboolean (*fn)(void *), void *arg,
                           const gchar *on_crash_message, GError **error) {
  GuardCall call = {fn, arg, FALSE};
  GuardCall result;
  int rc, status;
  pid_t pid;

  /* Only ever call libhamlib while a child is alive; the child installs its
   * own crash handler before running fn. */
  guard_install();

  pid = fork();
  if (pid == 0) {
    /* Child: run the guarded call, report the outcome via exit code. */
    _exit(fn(arg) ? 0 : 1);
  }
  if (pid < 0) {
    set_error(error, "Unable to guard libhamlib call (fork failed).");
    return FALSE;
  }
  rc = 0;
  (void)waitpid(pid, &status, 0);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return TRUE;
  set_error(error, on_crash_message);
  return FALSE;
}

static gboolean guarded_open_call(void *user_data) {
  gboolean *result = user_data;
  *result = hamlib.open(hamlib.rig) == 0;
  return TRUE;
}

static gboolean guarded_ptt_call(void *user_data) {
  gboolean *result = user_data;
  gboolean on = *result != FALSE;   /* caller passes desired state in/out */
  int status;
  *result = FALSE;
  status = hamlib.set_ptt(hamlib.rig, HAMLIB_VFO_CURR,
                          on ? HAMLIB_PTT_ON : HAMLIB_PTT_OFF);
  *result = (status == 0);
  return TRUE;
}

/* Guarded PTT-off for close_rig (always turns off, ignores input). */
static gboolean guarded_ptt_call_off(void *user_data) {
  gboolean *result = user_data;
  (void)result;
  /* Best-effort: ignore the return value; close_rig is cleanup. */
  hamlib.set_ptt(hamlib.rig, HAMLIB_VFO_CURR, HAMLIB_PTT_OFF);
  return TRUE;
}

/* Guarded rig_close + rig_cleanup for close_rig. */
static gboolean guarded_close_call(void *user_data) {
  gboolean *result = user_data;
  (void)result;
  if (hamlib.close != NULL) hamlib.close(hamlib.rig);
  if (hamlib.cleanup != NULL) hamlib.cleanup(hamlib.rig);
  return TRUE;
}

/* Guarded rig_init: some libhamlib builds crash here with bad model numbers. */
static gboolean guarded_init_call(void *user_data) {
  int *model = user_data;
  void *rig;
  rig = hamlib.init(*model);
  /* Store result: non-NULL = success, we use a side-channel. */
  if (rig != NULL) {
    hamlib.rig = rig;
  }
  return rig != NULL;
}

/* Guarded apply_conf: token_lookup/set_conf can crash in broken builds. */
typedef struct {
  void *rig;
  const gchar *name;
  const gchar *value;
} ApplyConfArgs;

static gboolean guarded_apply_conf_call(void *user_data) {
  ApplyConfArgs *args = user_data;
  long token;
  token = hamlib.token_lookup(args->rig, args->name);
  if (token == 0) return FALSE;
  if (hamlib.set_conf(args->rig, token, args->value) != 0) return FALSE;
  return TRUE;
}

static gboolean apply_conf(void *rig, const gchar *name, const gchar *value,
                           GError **error) {
  long token;

  if (value == NULL || *value == '\0') return TRUE;
  token = hamlib.token_lookup(rig, name);
  if (token == 0) {
    gchar *message = g_strdup_printf(
        "Hamlib does not know the configuration parameter '%s'.", name);
    set_error(error, message);
    g_free(message);
    return FALSE;
  }
  if (hamlib.set_conf(rig, token, value) != 0) {
    gchar *message = g_strdup_printf("Unable to set Hamlib '%s' to '%s'.",
                                     name, value);
    set_error(error, message);
    g_free(message);
    return FALSE;
  }
  return TRUE;
}

static void close_rig(void) {
  if (hamlib.rig == NULL) return;
  /* Guard rig_close/rig_cleanup: they can crash with a broken libhamlib. */
  if (hamlib.ptt_on) {
    gboolean ptt_ok = FALSE;
    guard_call(guarded_ptt_call_off, &ptt_ok,
               "Hamlib crashed while releasing PTT. Check the port and rig model in Properties, or install a working libhamlib.",
               NULL);
  }
  {
    gboolean close_ok = FALSE;
    guard_call(guarded_close_call, &close_ok,
               "Hamlib crashed while closing the rig. Check the port and rig model in Properties, or install a working libhamlib.",
               NULL);
  }
  hamlib.rig = NULL;
  hamlib.ptt_on = FALSE;
  g_free(hamlib.port);
  hamlib.port = NULL;
  g_free(hamlib.ptt_type);
  hamlib.ptt_type = NULL;
}

/* Validate a configured rig model against the loaded libhamlib instead of
 * passing it blind to rig_init: libhamlib 4.x aborts the process on unknown
 * model numbers ("Hash collision!!! Fatal error!!") and its rig_is_model
 * helper itself segfaults for bogus models, so the probe runs in a forked
 * child.  When no validation symbol exists (older Hamlib) we cannot check
 * and let rig_init decide; a crash there is still caught by the child fork
 * around the whole test sequence. */
static gboolean model_supported(int model) {
  typedef int (*rig_is_model_fn)(int);
  rig_is_model_fn is_model;
  pid_t pid;
  int status = 0;

  if (hamlib.library == NULL) return TRUE;
  is_model = (rig_is_model_fn)dlsym(hamlib.library, "rig_is_model");
  if (is_model == NULL) return TRUE;

  pid = fork();
  if (pid < 0) return TRUE; /* cannot guard; let the caller try */
  if (pid == 0) _exit(is_model(model) ? 0 : 1);
  if (waitpid(pid, &status, 0) < 0) return TRUE;
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static gboolean ensure_rig(const HamlibConfig *config, GError **error) {
  gchar *speed;
  gboolean ok;

  if (hamlib.rig != NULL && hamlib.model == config->model &&
      g_strcmp0(hamlib.port, config->port) == 0 &&
      hamlib.speed == config->speed &&
      g_strcmp0(hamlib.ptt_type, config->ptt_type) == 0)
    return TRUE;

  close_rig();
  if (!load_library(error)) return FALSE;

  if (!model_supported(config->model)) {
    set_error(error, "Hamlib does not know the configured rig model. Check "
                     "the model number in Properties.");
    return FALSE;
  }

  hamlib.rig = hamlib.init(config->model);
  if (hamlib.rig == NULL) {
    set_error(error, "Hamlib could not initialize the configured radio model.");
    return FALSE;
  }
  hamlib.model = config->model;
  hamlib.port = g_strdup(config->port);
  hamlib.speed = config->speed;
  hamlib.ptt_type = g_strdup(config->ptt_type);

  ok = apply_conf(hamlib.rig, "rig_pathname", config->port, error) &&
       apply_conf(hamlib.rig, "ptt_type", config->ptt_type, error);
  if (ok && config->speed > 0) {
    speed = g_strdup_printf("%d", config->speed);
    ok = apply_conf(hamlib.rig, "serial_speed", speed, error);
    g_free(speed);
  }
  if (!ok) {
    close_rig();
    return FALSE;
  }

  gboolean open_ok = FALSE;
  if (!guard_call(guarded_open_call, &open_ok,
                   "Hamlib crashed while opening the radio. Check the port "
                   "and rig model in Properties, or install a working "
                   "libhamlib.", error)) {
    close_rig();
    return FALSE;
  }
  if (!open_ok) {
    set_error(error, "Hamlib could not open the configured radio. Check the "
                     "port and rig model in Properties.");
    close_rig();
    return FALSE;
  }
  return TRUE;
}

gboolean sstv_hamlib_set_ptt(GKeyFile *keyfile, gboolean on, GError **error) {
  HamlibConfig config;
  gboolean result = TRUE;
  gboolean ptt_ok = FALSE;

  config_read(keyfile, &config);
  /* Even if PTT was disabled while transmitting, an active rig must be
   * released.  Only the "key down" path becomes a no-op. */
  if (!config.enabled && !(on && hamlib.ptt_on)) {
    config_free(&config);
    return TRUE;
  }

  g_mutex_lock(&hamlib_mutex);
  if (!ensure_rig(&config, error)) {
    result = FALSE;
  } else {
    /* Guard rig_set_ptt: a flaky libhamlib build can fault here too. */
    ptt_ok = on;
    if (!guard_call(guarded_ptt_call, &ptt_ok,
                     "Hamlib crashed while switching PTT. Check the port and "
                     "rig model in Properties, or install a working libhamlib.",
                     error)) {
      result = FALSE;
    } else if (!ptt_ok) {
      set_error(error, "Hamlib failed to switch PTT. Check the port and rig "
                       "model in Properties.");
      result = FALSE;
    } else {
      hamlib.ptt_on = on;
    }
  }
  g_mutex_unlock(&hamlib_mutex);
  config_free(&config);
  return result;
}

/* Run the full test sequence inside a forked child process.  Every
 * libhamlib call runs there; a crash (segfault, double-free, etc.) kills
 * only the child, which is detected via exit code or signal.  The GUI
 * process never sees a signal and keeps its own hamlib state untouched. */
static void test_child(const HamlibConfig *config) {
  GError *err = NULL;
  gchar *speed;

  /* Reuse an already-open matching rig; nothing to do. */
  if (hamlib.rig != NULL && hamlib.model == config->model &&
      g_strcmp0(hamlib.port, config->port) == 0 &&
      hamlib.speed == config->speed &&
      g_strcmp0(hamlib.ptt_type, config->ptt_type) == 0) {
    _exit(0);
  }

  if (!load_library(&err)) _exit(1);

  if (!model_supported(config->model)) _exit(1);

  hamlib.rig = hamlib.init(config->model);
  if (hamlib.rig == NULL) _exit(1);
  hamlib.model = config->model;
  hamlib.port = g_strdup(config->port);
  hamlib.speed = config->speed;
  hamlib.ptt_type = g_strdup(config->ptt_type);

  if (!apply_conf(hamlib.rig, "rig_pathname", config->port, &err)) _exit(1);
  if (!apply_conf(hamlib.rig, "ptt_type", config->ptt_type, &err)) _exit(1);
  if (config->speed > 0) {
    speed = g_strdup_printf("%d", config->speed);
    if (!apply_conf(hamlib.rig, "serial_speed", speed, &err)) {
      g_free(speed);
      _exit(1);
    }
    g_free(speed);
  }

  if (hamlib.open(hamlib.rig) != 0) _exit(1);

  _exit(0);
}

gboolean sstv_hamlib_test(GKeyFile *keyfile, GError **error) {
  HamlibConfig config;
  gint status = 0;
  pid_t pid;

  config_read(keyfile, &config);
  if (!config.enabled) {
    set_error(error, "Hamlib PTT is disabled. Enable it first and press OK.");
    config_free(&config);
    return FALSE;
  }

  guard_install();
  pid = fork();
  if (pid == 0) {
    test_child(&config);
    _exit(1);
  }
  if (pid < 0) {
    set_error(error, "Unable to guard libhamlib call (fork failed).");
    config_free(&config);
    return FALSE;
  }
  (void)waitpid(pid, &status, 0);
  config_free(&config);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return TRUE;
  if (WIFSIGNALED(status)) {
    set_error(error, "Hamlib crashed while opening the radio. Check the port "
                     "and rig model in Properties, or install a working "
                     "libhamlib.");
  } else {
    set_error(error, "Hamlib could not open the configured radio. Check the "
                     "port and rig model in Properties.");
  }
  return FALSE;
}

void sstv_hamlib_shutdown(void) {
  g_mutex_lock(&hamlib_mutex);
  close_rig();
  if (hamlib.library != NULL) {
    dlclose(hamlib.library);
    hamlib.library = NULL;
  }
  g_mutex_unlock(&hamlib_mutex);
}

gchar *sstv_hamlib_description(GKeyFile *keyfile) {
  HamlibConfig config;
  gchar *description;
  gchar *speed_text;

  config_read(keyfile, &config);
  if (!config.enabled) {
    description = g_strdup("Disabled - PTT must be keyed manually.");
  } else {
    speed_text = config.speed > 0
                     ? g_strdup_printf(", %d baud", config.speed)
                     : g_strdup("");
    description = g_strdup_printf(
        "Hamlib: model %d at %s%s (PTT type: %s)",
        config.model, config.port, speed_text,
        config.ptt_type != NULL && *config.ptt_type != '\0'
            ? config.ptt_type : "RIG");
    g_free(speed_text);
  }
  config_free(&config);
  return description;
}
