/* test_drm.c - offline HamDRM receiver test (WAV in, decoded image out). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "drm.h"
#include "drm_autodetect.h"

static const gchar *outdir = ".";
static gint images = 0;
static gint bad_image = 0;
static gboolean auto_detected = FALSE;
static gdouble auto_time = -1;

static void on_image(gpointer user, const gchar *name, const guint8 *data,
                     gsize len, gboolean partial)
{
  (void)user;
  if (partial) {
    g_print("partial image: %s (%zu bytes)\n", name, len);
    return;
  }
  gchar *path = g_build_filename(outdir, name ? name : "drm_image.jpg", NULL);
  GError *err = NULL;
  if (!g_file_set_contents(path, (const gchar *)data, (gssize)len, &err)) {
    g_printerr("cannot write %s: %s\n", path, err ? err->message : "?");
    if (err) g_error_free(err);
    bad_image++;
  } else {
    g_print("received %s (%zu bytes)\n", path, len);
    images++;
  }
  if (len >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
    g_print("image format: PNG\n");
  g_free(path);
}

typedef struct {
  gint rate, channels, bits;
  gint16 *samples;
  gsize count;
} wav_data;

static guint32 get_le32(const guint8 *p)
{
  return (guint32)p[0] | ((guint32)p[1] << 8) |
         ((guint32)p[2] << 16) | ((guint32)p[3] << 24);
}
static guint16 get_le16(const guint8 *p)
{
  return (guint16)p[0] | ((guint16)p[1] << 8);
}

static wav_data *read_wav(const gchar *path)
{
  FILE *f = fopen(path, "rb");
  if (!f) { perror(path); return NULL; }
  guint8 hdr[12];
  if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
    g_printerr("not a RIFF/WAVE file\n");
    fclose(f);
    return NULL;
  }
  wav_data *w = g_new0(wav_data, 1);
  gboolean have_fmt = FALSE;
  for (;;) {
    guint8 ch[8];
    if (fread(ch, 1, 8, f) != 8) break;
    guint32 size = get_le32(ch + 4);
    if (!memcmp(ch, "fmt ", 4) && size >= 16) {
      guint8 fmt[40];
      guint32 n = size > sizeof fmt ? sizeof fmt : size;
      if (fread(fmt, 1, n, f) != n) break;
      w->bits = get_le16(fmt + 14);
      w->rate = (gint)get_le32(fmt + 4);
      w->channels = get_le16(fmt + 2);
      have_fmt = TRUE;
      if (size > n) fseek(f, size - n, SEEK_CUR);
    } else if (!memcmp(ch, "data", 4)) {
      if (!have_fmt) { g_printerr("data chunk before fmt\n"); break; }
      gsize nsamp = size / 2;
      w->samples = g_malloc(nsamp * sizeof(gint16));
      if (fread(w->samples, 1, size, f) != size) { g_printerr("short data chunk\n"); break; }
      w->count = nsamp;
      break;
    } else {
      fseek(f, (size + 1) & ~1u, SEEK_CUR);
    }
  }
  fclose(f);
  if (!w->samples || w->bits != 16 || w->rate <= 0 || w->channels <= 0) {
    g_printerr("unsupported or empty WAV (%d Hz, %d ch, %d bit)\n",
               w->rate, w->channels, w->bits);
    g_free(w->samples);
    g_free(w);
    return NULL;
  }
  return w;
}

static gboolean self_test(void)
{
  gboolean ok = TRUE;
  /* CRC vectors computed with the protocol algorithm */
  const guint8 text[9] = "123456789";
  guint c8 = drm_crc(text, 9, 8), c16 = drm_crc(text, 9, 16);
  g_print("selftest crc8=0x%02x crc16=0x%04x\n", c8, c16);
  if (c8 != 0x4b || c16 != 0xd64e) ok = FALSE;

  for (gint size = 4; size <= 256; size *= 2) {
    gint *t = g_malloc(sizeof(gint) * size);
    guint8 *seen = g_malloc0(size);
    drm_block_table(t, size, 5);
    gboolean perm = TRUE;
    for (gint i = 0; i < size; i++)
      if (t[i] < 0 || t[i] >= size || seen[t[i]]++) perm = FALSE;
    if (!perm) { g_printerr("selftest: interleaver not a permutation (size %d)\n", size); ok = FALSE; }
    g_free(seen);
    g_free(t);
  }

  /* convolutional encode / soft Viterbi round trip for all relevant rates */
  guint8 in[64], enc[512], dec[64];
  gfloat llr[512];
  for (gint rate = 0; rate < 13; rate++) {
    for (gint i = 0; i < 64; i++) in[i] = (guint8)((i * 7 + rate) & 1);
    gint nenc = drm_conv_encode(in, 64, rate, 0, TRUE, enc);
    for (gint i = 0; i < nenc; i++) llr[i] = enc[i] ? -1.0f : 1.0f;
    drm_viterbi(llr, 64, rate, 0, TRUE, dec);
    if (memcmp(in, dec, 64)) {
      g_printerr("selftest: viterbi round trip failed at rate %d\n", rate);
      ok = FALSE;
    }
  }
  drm_cfg cfg;
  drm_params prm = { DRM_MODE_A, 0, DRM_QAM4, 0, 1, "TEST" };
  if (drm_setup(&cfg, &prm) != 0 || cfg.nmux <= 0 || cfg.nbytes <= 0 || cfg.paclen <= 0) {
    g_printerr("selftest: drm_setup failed\n");
    ok = FALSE;
  } else {
    g_print("selftest cfg: nmux=%d nbits=%d nbytes=%d paclen=%d\n",
            cfg.nmux, cfg.nbits, cfg.nbytes, cfg.paclen);
  }
  g_print("selftest: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}

int main(int argc, char **argv)
{
  if (argc == 1) return self_test() ? 0 : 1;
  if (argc < 2) {
    g_printerr("usage: %s [input.wav [output_dir]]\n", argv[0]);
    return 2;
  }
  if (argc > 2) outdir = argv[2];
  wav_data *w = read_wav(argv[1]);
  if (!w) return 2;
  g_print("wav: %d Hz, %d channel(s), %zu samples (%.1f s)\n",
          w->rate, w->channels, w->count, (gdouble)w->count / w->rate / w->channels);

  drm_rx rx;
  drm_rx_init(&rx, w->rate, on_image, NULL);
  drm_autodetect_reset(w->rate);
  gfloat *chunk = g_malloc(sizeof(gfloat) * 4096);
  gsize pos = 0;
  while (pos < w->count) {
    gsize slice_start = pos;
    gint n = 0;
    while (n < 4096 && pos < w->count) {
      gint32 v = 0;
      for (gint c = 0; c < w->channels; c++)
        v += w->samples[pos++];
      chunk[n++] = (gfloat)(v / w->channels) / 32768.0f;
    }
    if (w->channels == 1 && !auto_detected &&
        drm_autodetect_process(w->samples + slice_start, n)) {
      auto_detected = TRUE;
      auto_time = (gdouble)pos / w->rate;
    }
    drm_rx_process(&rx, chunk, n);
  }
  g_free(chunk);
  drm_mot_flush(&rx.mot);
  g_print("state=%d mode=%d so=%d qam=%d snr=%.1f label='%s' fac=%ld/%ld msc=%ld/%ld\n",
          rx.state, rx.mode, rx.so, rx.qam, rx.snr, rx.label,
          rx.fac_ok, rx.fac_bad, rx.msc_ok, rx.msc_bad);
  if (auto_detected)
    g_print("auto-detect: yes (after %.1f s)\n", auto_time);
  else
    g_print("auto-detect: no\n");
  if (images > 0 && !auto_detected) {
    g_printerr("FAIL: digital signal decoded but auto-detection did not trigger\n");
    bad_image++;
  }
  drm_rx_free(&rx);
  g_free(w->samples);
  g_free(w);
  if (bad_image) return 1;
  if (images < 1) {
    g_printerr("FAIL: no complete image decoded\n");
    return 1;
  }
  g_print("PASS: %d image(s) decoded\n", images);
  return 0;
}
