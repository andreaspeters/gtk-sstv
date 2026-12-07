/* drm_autodetect.c - background HamDRM detection for the VIS wait loop.
 *
 * The OFDM receiver's SEARCH state already discriminates a digital signal
 * from analogue SSTV/speech.  A transient sync is not enough: confirmation
 * requires two FAC frames with a valid CRC.  If a VIS burst is found first,
 * GetVIS() simply returns the analogue mode and this state is discarded.
 */
#include <string.h>

#include "drm_autodetect.h"

#define DRM_FAC_CONFIRM 2

static drm_rx detector;
static gint detector_fs = 0;
static gboolean initialized = FALSE;
static gboolean taken = FALSE;

void drm_autodetect_reset(gint input_fs)
{
  if (input_fs <= 0) input_fs = 44100;
  if (!initialized || taken || detector_fs != input_fs) {
    if (initialized && !taken) drm_rx_free(&detector);
    else if (initialized && taken) memset(&detector, 0, sizeof(detector));
    drm_rx_init(&detector, input_fs, NULL, NULL);
    detector_fs = input_fs;
    initialized = TRUE;
  } else {
    drm_rx_reset(&detector);
  }
  taken = FALSE;
}

gboolean drm_autodetect_process(const gint16 *samples, gint n)
{
  gfloat buf[512];
  if (!initialized) drm_autodetect_reset(44100);
  if (taken || samples == NULL || n <= 0) return FALSE;

  for (gint off = 0; off < n; off += (gint)G_N_ELEMENTS(buf)) {
    gint count = n - off < (gint)G_N_ELEMENTS(buf) ? n - off : (gint)G_N_ELEMENTS(buf);
    for (gint i = 0; i < count; i++)
      buf[i] = samples[off + i] / 32768.0f;
    drm_rx_process(&detector, buf, count);
  }

  return detector.state == DRM_RX_SYNC && detector.fac_ok >= DRM_FAC_CONFIRM;
}

gboolean drm_autodetect_ready(void)
{
  return initialized && !taken && detector.state == DRM_RX_SYNC &&
         detector.fac_ok >= DRM_FAC_CONFIRM;
}

void drm_autodetect_take(drm_rx *out)
{
  if (!drm_autodetect_ready()) return;
  memcpy(out, &detector, sizeof(drm_rx));
  /* Ownership of all allocated buffers moved to out. */
  memset(&detector, 0, sizeof(detector));
  initialized = FALSE;
  taken = TRUE;
}
