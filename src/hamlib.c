/*
 * Hamlib PTT support for sstv.
 *
 * Hamlib is loaded dynamically so that the application still builds on systems
 * without the Hamlib development package.  The small set of API declarations
 * below mirrors hamlib/rig.h; RIG is kept opaque.
 */
#include "hamlib.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#define SSTV_HAMLIB_ERROR "sstv-hamlib"
#define HAMLIB_VFO_CURR (1 << 29)
#define HAMLIB_PTT_OFF 0
#define HAMLIB_PTT_ON 1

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
  config->port = value != NULL && *value != '\0'
                     ? value : g_strdup("127.0.0.1:4532");
  g_free(value);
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
  gint i;

  if (hamlib.library != NULL) return TRUE;

  for (i = 0; names[i] != NULL; ++i) {
    hamlib.library = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
    if (hamlib.library != NULL) break;
  }
  if (hamlib.library == NULL) {
    gchar *message = g_strdup_printf(
        "Hamlib PTT is enabled, but %s could not be loaded: %s. "
        "Install Hamlib or disable Hamlib PTT in Properties.",
        "libhamlib", dlerror() != NULL ? dlerror() : "unknown error");
    set_error(error, message);
    g_free(message);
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
  if (hamlib.ptt_on) hamlib.set_ptt(hamlib.rig, HAMLIB_VFO_CURR, HAMLIB_PTT_OFF);
  hamlib.close(hamlib.rig);
  hamlib.cleanup(hamlib.rig);
  hamlib.rig = NULL;
  hamlib.ptt_on = FALSE;
  g_free(hamlib.port);
  hamlib.port = NULL;
  g_free(hamlib.ptt_type);
  hamlib.ptt_type = NULL;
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

  if (hamlib.open(hamlib.rig) != 0) {
    gchar *message = g_strdup_printf(
        "Hamlib could not open the radio at '%s'. Check the port and rig model "
        "in Properties.", config->port);
    set_error(error, message);
    g_free(message);
    close_rig();
    return FALSE;
  }
  return TRUE;
}

gboolean sstv_hamlib_set_ptt(GKeyFile *keyfile, gboolean on, GError **error) {
  HamlibConfig config;
  gboolean result = TRUE;
  int status;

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
    status = hamlib.set_ptt(hamlib.rig, HAMLIB_VFO_CURR,
                            on ? HAMLIB_PTT_ON : HAMLIB_PTT_OFF);
    if (status != 0) {
      gchar *message = g_strdup_printf(
          "Hamlib failed to switch PTT %s (error %d).",
          on ? "on" : "off", status);
      set_error(error, message);
      g_free(message);
      result = FALSE;
    } else {
      hamlib.ptt_on = on;
    }
  }
  g_mutex_unlock(&hamlib_mutex);
  config_free(&config);
  return result;
}

gboolean sstv_hamlib_test(GKeyFile *keyfile, GError **error) {
  HamlibConfig config;
  gboolean result;

  config_read(keyfile, &config);
  if (!config.enabled) {
    set_error(error, "Hamlib PTT is disabled. Enable it first and press OK.");
    config_free(&config);
    return FALSE;
  }
  g_mutex_lock(&hamlib_mutex);
  result = ensure_rig(&config, error);
  if (result) close_rig();
  g_mutex_unlock(&hamlib_mutex);
  config_free(&config);
  return result;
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
