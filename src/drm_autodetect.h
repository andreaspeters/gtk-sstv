/* drm_autodetect.h - run the HamDRM detector while GetVIS() waits. */
#ifndef SSTV_DRM_AUTODETECT_H
#define SSTV_DRM_AUTODETECT_H

#include <glib.h>
#include "drm.h"

G_BEGIN_DECLS

/* Start a fresh detection attempt. Call once when GetVIS() starts waiting. */
void     drm_autodetect_reset(gint input_fs);

/* Feed PCM samples at the rate passed to drm_autodetect_reset(). Returns TRUE
   as soon as a HamDRM transmission is confirmed by valid FAC frames. */
gboolean drm_autodetect_process(const gint16 *samples, gint n);

/* Transfer the already synchronised receiver to the image receive path. */
gboolean drm_autodetect_ready(void);
void     drm_autodetect_take(drm_rx *out);

G_END_DECLS
#endif
