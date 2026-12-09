#include "prefs_config.h"

#include <string.h>

static void set(GKeyFile *config, const gchar *key, const gchar *value) {
  g_key_file_set_string(config, "slowrx", key, value);
}

int main(void) {
  GKeyFile *config = g_key_file_new();
  GDateTime *now = g_date_time_new_utc(2026, 12, 9, 13, 5, 0);
  gchar *stamp, *date, *time, *preset, *expanded;
  gchar **presets;

  set(config, "date_format", "DD/MM/YYYY");
  set(config, "time_format", "HHMMSS");
  set(config, "tx_callsign", "DK1ABC");
  set(config, "tx_locator", "JO62QM");
  set(config, "tx_location", "Berlin");
  set(config, "message_presets", "\nTNX %M DE %G\n%T DE %C");

  date = sstv_config_date(config, now);
  g_assert_cmpstr(date, ==, "09/12/2026");
  g_free(date);

  time = sstv_config_time(config, now);
  g_assert_cmpstr(time, ==, "130500");
  g_free(time);

  stamp = sstv_config_timestamp(config, now);
  g_assert_cmpstr(stamp, ==, "09/12/2026 130500 UTC");
  g_free(stamp);

  presets = sstv_config_presets(config);
  g_assert_cmpstr(presets[0], ==, "TNX %M DE %G");
  g_assert_cmpstr(presets[1], ==, "%T DE %C");
  g_assert_null(presets[2]);
  g_strfreev(presets);

  preset = sstv_config_first_preset(config);
  g_assert_cmpstr(preset, ==, "TNX %M DE %G");
  g_free(preset);

  expanded = sstv_expand_message(config, "%T DE %C %D %L %G %%x", "DL2XYZ", now);
  g_assert_cmpstr(expanded, ==, "130500 DE DL2XYZ 09/12/2026 Berlin JO62QM %x");
  g_free(expanded);

  expanded = sstv_expand_message(config, "%N %M", "DL2XYZ", now);
  g_assert_cmpstr(expanded, ==, "DL2XYZ DK1ABC");
  g_free(expanded);

  g_date_time_unref(now);
  g_key_file_unref(config);
  g_print("prefs_config: OK\n");
  return 0;
}
