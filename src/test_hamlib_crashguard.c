/* Test for the fork-based crash guard around libhamlib.
 *
 * We create a tiny shared library that deliberately crashes (segfaults) when
 * its entry points are called, mimicking a broken/missing libhamlib.  The test
 * verifies that the GUI process survives the child crash and gets a clean error
 * back — not a crash.
 *
 * The mock is compiled at test time by CMake; see CMakeLists.txt target
 * test_hamlib_crashguard.
 */
#include <string.h>
#include <glib.h>
#include "hamlib.h"

/* --- Mock library source (written to a temp file and compiled by CMake) --- */
/* The mock exports rig_init, rig_open, rig_close, rig_cleanup,
 * rig_set_ptt, rig_set_conf, rig_token_lookup, rig_set_debug.
 * rig_init and rig_open crash with SIGSEGV to simulate a bad libhamlib. */

static gboolean run_mock_test(void) {
  GKeyFile *config;
  GError *error = NULL;
  gboolean result;
  int pass = 0;

  config = g_key_file_new();
  g_key_file_load_from_data(config,
      "[slowrx]\nhamlib_enabled=true\nhamlib_model=2\n"
      "hamlib_port=127.0.0.1:4532\nhamlib_speed=0\nhamlib_ptt_type=RIG\n",
      -1, G_KEY_FILE_NONE, NULL);

  /* Test 1: sstv_hamlib_test with a crashing mock must return FALSE
   * (not crash the test process). */
  result = sstv_hamlib_test(config, &error);
  if (result) {
    g_printerr("FAIL: test with crashing mock should return FALSE\n");
  } else if (error == NULL) {
    g_printerr("FAIL: error must be set when mock crashes\n");
  } else {
    g_print("PASS: crashing mock handled gracefully: %s\n", error->message);
    pass++;
  }
  g_clear_error(&error);

  /* Test 2: repeated calls must not accumulate corruption. */
  for (int i = 0; i < 5; i++) {
    result = sstv_hamlib_test(config, &error);
    g_clear_error(&error);
    if (result) {
      g_printerr("FAIL: repeated call %d unexpectedly succeeded\n", i);
      g_key_file_unref(config);
      sstv_hamlib_shutdown();
      return FALSE;
    }
  }
  g_print("PASS: repeated crash calls survived\n");
  pass++;

  g_key_file_unref(config);
  sstv_hamlib_shutdown();
  return pass == 2;
}

int main(void) {
  if (!run_mock_test()) return 1;
  g_print("All crashguard tests passed.\n");
  return 0;
}