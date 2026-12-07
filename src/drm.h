/* drm.h - HamDRM (digital SSTV) receiver API for sstv-for-linux
 *
 * This is an independent implementation of the HamDRM waveform (OFDM,
 * FAC/MSC, packet-mode MOT) written for this application.  It deliberately
 * shares no source code with any other project; only the on-air protocol
 * constants are reproduced.
 */
#ifndef SSTV_DRM_H
#define SSTV_DRM_H

#include <glib.h>
#include <math.h>

G_BEGIN_DECLS

#define DRM_FRAMES_SF   3
#define DRM_FAC_CELLS   45
#define DRM_FAC_BITS    48
#define DRM_MAX_SYM     20
#define DRM_MAX_CAR     64
#define DRM_RX_FS       12000

enum { DRM_MODE_A = 0, DRM_MODE_B = 1, DRM_MODE_E = 2 };
enum { DRM_QAM4 = 0, DRM_QAM16 = 1, DRM_QAM64 = 2 };
enum {
  CT_MSC   = 1,
  CT_FAC   = 2,
  CT_SCAT  = 4,
  CT_TIME  = 8,
  CT_FREQ  = 16,
  CT_BOOST = 32,
  CT_DC    = 64
};
#define CT_PILOT (CT_SCAT | CT_TIME | CT_FREQ)

typedef struct { gdouble re, im; } drm_cpx;

static inline drm_cpx drm_cpx_add(drm_cpx a, drm_cpx b) {
  drm_cpx r = { a.re + b.re, a.im + b.im }; return r;
}
static inline drm_cpx drm_cpx_sub(drm_cpx a, drm_cpx b) {
  drm_cpx r = { a.re - b.re, a.im - b.im }; return r;
}
static inline drm_cpx drm_cpx_mul(drm_cpx a, drm_cpx b) {
  drm_cpx r = { a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re }; return r;
}
static inline drm_cpx drm_cpx_conj(drm_cpx a) {
  drm_cpx r = { a.re, -a.im }; return r;
}
static inline drm_cpx drm_cpx_scale(drm_cpx a, gdouble s) {
  drm_cpx r = { a.re * s, a.im * s }; return r;
}
static inline gdouble drm_cpx_abs2(drm_cpx a) { return a.re * a.re + a.im * a.im; }
static inline gdouble drm_cpx_abs(drm_cpx a) { return sqrt(drm_cpx_abs2(a)); }
static inline gdouble drm_cpx_arg(drm_cpx a) { return atan2(a.im, a.re); }
static inline drm_cpx drm_cpx_div(drm_cpx a, drm_cpx b) {
  gdouble d = drm_cpx_abs2(b);
  drm_cpx r = d > 1e-30 ? drm_cpx_scale(drm_cpx_mul(a, drm_cpx_conj(b)), 1.0 / d)
                        : (drm_cpx){ 0, 0 };
  return r;
}
static inline drm_cpx drm_cpx_exp(gdouble ph) {
  drm_cpx r = { cos(ph), sin(ph) }; return r;
}

/* ---- channel coding (drm_coding.c) -------------------------------------- */
extern const gint drm_punct[13][10];       /* {groups, ones, masks...} */
extern const gint drm_punct_tail[12][6];
void   drm_block_table(gint *t, gint size, gint t0);
void   drm_energy_dispersal(guint8 *bits, gint n);
void   drm_punct_table(gint *tab, gint nin, gint rate, gint tailpat, gboolean fac);
gint   drm_conv_encode(const guint8 *in, gint nin, gint rate, gint tailpat,
                       gboolean fac, guint8 *out);
guint  drm_crc(const guint8 *data, gint nbytes, gint degree);
void   drm_viterbi(const gfloat *llr, gint nin, gint rate, gint tailpat,
                   gboolean fac, guint8 *out);
void   drm_qam_points(gint qam, const gdouble **tab, gint *n);

/* ---- configuration / cell map (drm_ofdm.c) ------------------------------ */
typedef struct {
  gint   mode;                     /* DRM_MODE_A / B / E */
  gint   so;                       /* 0 = 2.3 kHz, 1 = 2.5 kHz */
  gint   qam;                      /* DRM_QAM4 / 16 / 64 */
  gint   prot;                     /* 0 = high, 1 = normal protection */
  gint   ilong;                    /* 1 = long interleaver */
  gchar  call[10];                 /* service label */
} drm_params;

typedef struct {
  drm_params p;
  gint nfft, nguard, symlen, nsym;
  gint kmin, kmax, ncar, idc;
  guint8  type[DRM_FRAMES_SF * DRM_MAX_SYM][DRM_MAX_CAR];
  drm_cpx pilot[DRM_FRAMES_SF * DRM_MAX_SYM][DRM_MAX_CAR];
  gint nmsc_sym[DRM_FRAMES_SF * DRM_MAX_SYM];
  gint nfac_sym[DRM_FRAMES_SF * DRM_MAX_SYM];
  gint nmux, ndummy;
  gint levels;
  gint rate[3], m[3], tailpat[3], ilv[3];
  gint nbits, nbytes, paclen;
} drm_cfg;

gint   drm_setup(drm_cfg *c, const drm_params *p);
gdouble drm_frame_seconds(const drm_cfg *c);

/* ---- MOT object reassembly (drm_mot.c) ---------------------------------- */
#define MOT_HDR_SEG  98
#define MOT_RX_OBJ   4

typedef void (*drm_image_fn)(gpointer user, const gchar *name,
                             const guint8 *data, gsize len, gboolean partial);

typedef struct {
  guint   tid;
  gint    used, age;
  guint8 *hdr;
  gint    hdrlen, hdrok;
  glong   bodysize;
  gchar   name[96];
  guint8 **seg;
  gint   *seglen;
  gint    nseg, last, nhave, segsize;
  gint    done, flushed;
} drm_mot_obj;

typedef struct {
  gint   paclen;
  guint8 du[4096];
  gint   dulen, duok;
  drm_mot_obj obj[MOT_RX_OBJ];
  gint   cur;
  glong  pk_ok, pk_bad, dg_ok, dg_bad;
  drm_image_fn done;
  gpointer user;
  gint   clock;
} drm_mot;

void   drm_mot_init(drm_mot *m, drm_image_fn done, gpointer user);
void   drm_mot_free(drm_mot *m);
void   drm_mot_packet(drm_mot *m, const guint8 *pk, gint nbytes);
void   drm_mot_flush(drm_mot *m);
void   drm_mot_progress(const drm_mot *m, gint *have, gint *total, const gchar **name);

/* ---- receiver state machine (drm_rx.c) ---------------------------------- */
enum { DRM_RX_SEARCH = 0, DRM_RX_SYNC = 1 };

typedef struct {
  drm_cpx y[DRM_MAX_CAR];
  drm_cpx h[DRM_MAX_CAR];
  gint    fs;
} drm_rx_sym;

typedef struct {
  /* published status */
  gint   state;
  gint   mode, so, qam, prot, ilong, params_ok;
  gchar  label[10];
  gdouble foff, snr, level;
  glong  fac_ok, fac_bad, msc_ok, msc_bad;

  /* resampler / DDC */
  gint   infs;
  gdouble rs_pos, rs_step, rs_base, sro;
  gfloat *rs_hist;
  gint   rs_nh;
  gdouble *fir;
  gint   nfir;
  drm_cpx *firbuf;
  gint   firpos;
  gdouble ph1, ph2, w1, w2;
  drm_cpx *z;
  glong  zbase;
  gint   zlen, zcap;
  glong  acq_next;

  /* OFDM */
  drm_cfg c;
  gint   nfft, nguard, symlen;
  glong  wpos;
  gint   fs_next;
  gdouble phase_ref;
  glong  n_ref;
  drm_cpx *dft;
  drm_rx_sym ring[16];
  glong  nsym_rx;
  gdouble tslope0, tacc;
  gint   bad_frames, tinit, fr_full, fac_since_sync, nfac, nfr;
  glong  frames_abs, rs_count;

  drm_cpx fac_y[DRM_FAC_CELLS];
  gfloat  fac_w[DRM_FAC_CELLS];
  drm_cpx *fr_y;
  gfloat  *fr_w;
  gint    frame_id;
  drm_cpx *sf_y;
  gfloat  *sf_w;
  gint    sf_pos, sf_done;
  glong   lframe;
  drm_cpx *dl_y[5];
  gfloat  *dl_w[5];
  glong   dl_id[5];
  gint   *celltab, *bittab[3];

  drm_mot mot;
} drm_rx;

gint    drm_rx_init(drm_rx *r, gint input_fs, drm_image_fn done, gpointer user);
void    drm_rx_free(drm_rx *r);
void    drm_rx_reset(drm_rx *r);
void    drm_rx_process(drm_rx *r, const gfloat *x, gint n);
void    drm_rx_set_clock(drm_rx *r, gdouble ppm);

G_END_DECLS
#endif
