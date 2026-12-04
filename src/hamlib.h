#ifndef SSTV_HAMLIB_H
#define SSTV_HAMLIB_H

#include <glib.h>

G_BEGIN_DECLS

/* Key PTT through Hamlib.  With hamlib_enabled=false this is a no-op. */
gboolean sstv_hamlib_set_ptt(GKeyFile *config, gboolean on, GError **error);
/* Open and immediately close the configured rig, for the Properties dialog. */
gboolean sstv_hamlib_test(GKeyFile *config, GError **error);
/* Release PTT and the rig at application shutdown.  Safe to call repeatedly. */
void sstv_hamlib_shutdown(void);
/* Human readable description of the current configuration. */
gchar *sstv_hamlib_description(GKeyFile *config);

G_END_DECLS
#endif
