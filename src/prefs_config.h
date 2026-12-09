#ifndef SLOWRX_PREFS_CONFIG_H
#define SLOWRX_PREFS_CONFIG_H

#include <glib.h>

#define SSTV_DEFAULT_DATE_FORMAT "MM/DD/YYYY"
#define SSTV_DEFAULT_TIME_FORMAT "HH:MM"

const gchar *sstv_default_message_presets(void);
gchar *sstv_config_date(GKeyFile *config, GDateTime *now);
gchar *sstv_config_time(GKeyFile *config, GDateTime *now);
gchar *sstv_config_timestamp(GKeyFile *config, GDateTime *now);
gchar *sstv_config_first_preset(GKeyFile *config);
gchar **sstv_config_presets(GKeyFile *config);
gchar *sstv_expand_message(GKeyFile *config, const gchar *text,
                           const gchar *their_call, GDateTime *now);

#endif
