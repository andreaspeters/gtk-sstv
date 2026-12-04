#include <string.h>
#include <glib.h>
#include "hamlib.h"

int main(void) {
  GKeyFile *config = g_key_file_new();
  GError *error = NULL;
  gchar *description;
  int status = 0;

  /* Default configuration has Hamlib disabled: keying must be a no-op and
   * must not attempt to load libhamlib. */
  g_key_file_load_from_data(config, "[slowrx]\ndevice=default\n", -1,
                            G_KEY_FILE_NONE, NULL);
  if (!sstv_hamlib_set_ptt(config, TRUE, &error) || error != NULL) {
    g_printerr("Disabled Hamlib PTT should be a no-op: %s\n",
               error != NULL ? error->message : "unexpected failure");
    status = 1;
  }
  g_clear_error(&error);
  if (sstv_hamlib_test(config, &error) || error == NULL) {
    g_printerr("Testing disabled Hamlib should fail with a message\n");
    status = 1;
  }
  g_clear_error(&error);

  description = sstv_hamlib_description(config);
  if (description == NULL || strstr(description, "Disabled") == NULL) {
    g_printerr("Unexpected configuration description: %s\n",
               description != NULL ? description : "(null)");
    status = 1;
  }
  g_free(description);

  sstv_hamlib_shutdown();
  g_key_file_unref(config);
  return status;
}
