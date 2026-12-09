#include "prefs_config.h"

#include <string.h>

static const gchar default_message_presets[] =
    "TNX %N FOR QSO\n"
    "TNX FOR QSO, 73\n"
    "73\n"
    "FB %T SIGS\n"
    "CQ SSTV\n"
    "%T DE %C";

const gchar *sstv_default_message_presets(void) {
  return default_message_presets;
}

static const gchar *date_pattern(const gchar *choice) {
  if (g_strcmp0(choice, "DD/MM/YYYY") == 0) return "%d/%m/%Y";
  if (g_strcmp0(choice, "YYYY-MM-DD") == 0) return "%Y-%m-%d";
  return "%m/%d/%Y";
}

static const gchar *time_pattern(const gchar *choice) {
  if (g_strcmp0(choice, "HH:MM:SS") == 0) return "%H:%M:%S";
  if (g_strcmp0(choice, "HHMM") == 0) return "%H%M";
  if (g_strcmp0(choice, "HHMMSS") == 0) return "%H%M%S";
  return "%H:%M";
}

gchar *sstv_config_date(GKeyFile *config, GDateTime *now) {
  gchar *choice = config != NULL
      ? g_key_file_get_string(config, "slowrx", "date_format", NULL) : NULL;
  gchar *result = g_date_time_format(
      now, date_pattern(choice != NULL ? choice : SSTV_DEFAULT_DATE_FORMAT));
  g_free(choice);
  return result;
}

gchar *sstv_config_time(GKeyFile *config, GDateTime *now) {
  gchar *choice = config != NULL
      ? g_key_file_get_string(config, "slowrx", "time_format", NULL) : NULL;
  gchar *result = g_date_time_format(
      now, time_pattern(choice != NULL ? choice : SSTV_DEFAULT_TIME_FORMAT));
  g_free(choice);
  return result;
}

gchar *sstv_config_timestamp(GKeyFile *config, GDateTime *now) {
  gchar *date = sstv_config_date(config, now);
  gchar *time = sstv_config_time(config, now);
  gchar *result = g_strdup_printf("%s %s UTC", date, time);
  g_free(date);
  g_free(time);
  return result;
}

gchar **sstv_config_presets(GKeyFile *config) {
  gchar *presets = config != NULL
      ? g_key_file_get_string(config, "slowrx", "message_presets", NULL) : NULL;
  const gchar *source = presets != NULL ? presets : default_message_presets;
  gchar **lines = g_strsplit(source, "\n", -1);
  GPtrArray *result = g_ptr_array_new_with_free_func(g_free);
  gchar **owned;
  guint i;

  for (i = 0; lines[i] != NULL; ++i) {
    gchar *line = g_strchomp(g_strdup(lines[i]));
    if (*line != '\0') g_ptr_array_add(result, line);
    else g_free(line);
  }
  g_ptr_array_add(result, NULL);
  owned = (gchar **)g_ptr_array_free(result, FALSE);
  g_strfreev(lines);
  g_free(presets);
  return owned;
}

gchar *sstv_config_first_preset(GKeyFile *config) {
  gchar **presets = sstv_config_presets(config);
  gchar *first = presets[0] != NULL ? g_strdup(presets[0])
                                    : g_strdup("TNX FOR QSO");
  g_strfreev(presets);
  return first;
}

/* Expand the macros shown in the Settings dialog. Their name is not
 * collected anywhere in the app, so %N falls back to the other station's
 * callsign rather than leaving a placeholder in a transmitted image. */
gchar *sstv_expand_message(GKeyFile *config, const gchar *text,
                           const gchar *their_call, GDateTime *now) {
  GString *result;
  gchar *date, *time, *my_call, *locator, *location, *expanded;
  const gchar *p;
  gboolean own_now;

  if (text == NULL) return NULL;
  own_now = now == NULL;
  if (own_now) now = g_date_time_new_now_utc();
  result = g_string_new(NULL);
  date = sstv_config_date(config, now);
  time = sstv_config_time(config, now);
  my_call = config != NULL
      ? g_key_file_get_string(config, "slowrx", "tx_callsign", NULL) : NULL;
  locator = config != NULL
      ? g_key_file_get_string(config, "slowrx", "tx_locator", NULL) : NULL;
  location = config != NULL
      ? g_key_file_get_string(config, "slowrx", "tx_location", NULL) : NULL;

  for (p = text; *p != '\0'; ++p) {
    if (*p != '%' || p[1] == '\0') {
      g_string_append_c(result, *p);
      continue;
    }
    ++p;
    switch (*p) {
      case '%': g_string_append_c(result, '%'); break;
      case 'M': g_string_append(result, my_call != NULL ? my_call : ""); break;
      case 'C': g_string_append(result, their_call != NULL ? their_call : ""); break;
      case 'N': g_string_append(result, their_call != NULL ? their_call : ""); break;
      case 'D': g_string_append(result, date); break;
      case 'T': g_string_append(result, time); break;
      case 'L': g_string_append(result, location != NULL ? location : ""); break;
      case 'G': g_string_append(result, locator != NULL ? locator : ""); break;
      default:
        g_string_append_c(result, '%');
        g_string_append_c(result, *p);
        break;
    }
  }

  expanded = g_strdup(result->str);
  g_string_free(result, TRUE);
  if (own_now) g_date_time_unref(now);
  g_free(date);
  g_free(time);
  g_free(my_call);
  g_free(locator);
  g_free(location);
  return expanded;
}
