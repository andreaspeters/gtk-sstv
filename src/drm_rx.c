/* drm_rx.c - HamDRM receiver state machine.
 *
 * audio -> 12 kHz complex baseband -> OFDM synchronisation -> FAC/MSC
 * decoding -> MOT pictures.  Independent implementation for sstv-for-linux.
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>

#include "drm.h"

#define FS        DRM_RX_FS
#define ACQ_LEN   (FS * 8 / 5)      /* 1.6 s analysed per search */
#define ACQ_STEP  (FS * 2 / 5)      /* retry every 0.4 s */
#define MIX1      1600.0            /* centre of the 350 .. 2850 Hz band */
#define MIX2      1250.0            /* carrier 0 back to 0 Hz */
#define MAXOFF    150.0
#define RS_HW     6
#define RS_FC     4000.0
#define RS_TAB    512
#define SRO_GAIN  0.02

static float rs_kernel[RS_HW * RS_TAB + 2];

static gdouble sinc(gdouble x)
{
  return fabs(x) < 1e-9 ? 1.0 : sin(G_PI * x) / (G_PI * x);
}

static void cfg_scaled(drm_rx *r)
{
  r->nfft = r->c.nfft / 4;
  r->nguard = r->c.nguard / 4;
  r->symlen = r->nfft + r->nguard;
  g_free(r->dft);
  r->dft = g_malloc(sizeof(drm_cpx) * r->nfft);
  for (gint n = 0; n < r->nfft; n++)
    r->dft[n] = drm_cpx_exp(-2.0 * G_PI * n / r->nfft);
}

static void msc_free(drm_rx *r)
{
  g_free(r->fr_y); g_free(r->fr_w);
  g_free(r->sf_y); g_free(r->sf_w);
  g_free(r->celltab);
  r->fr_y = NULL; r->fr_w = NULL;
  r->sf_y = NULL; r->sf_w = NULL;
  r->celltab = NULL;
  for (gint i = 0; i < 5; i++) {
    g_free(r->dl_y[i]); g_free(r->dl_w[i]);
    r->dl_y[i] = NULL; r->dl_w[i] = NULL;
    r->dl_id[i] = -100;
  }
  for (gint l = 0; l < 3; l++) {
    g_free(r->bittab[l]);
    r->bittab[l] = NULL;
  }
}

static void msc_setup(drm_rx *r)
{
  msc_free(r);
  drm_cfg *c = &r->c;
  gint nfr = 0;
  for (gint s = 0; s < c->nsym; s++) nfr += c->nmsc_sym[s];
  r->fr_y = g_malloc0(sizeof(drm_cpx) * (nfr + 8));
  r->fr_w = g_malloc0(sizeof(gfloat) * (nfr + 8));
  r->sf_y = g_malloc0(sizeof(drm_cpx) * (3 * (gsize)nfr + 8));
  r->sf_w = g_malloc0(sizeof(gfloat) * (3 * (gsize)nfr + 8));
  r->celltab = g_malloc(sizeof(gint) * c->nmux);
  drm_block_table(r->celltab, c->nmux, 5);
  for (gint i = 0; i < 5; i++) {
    r->dl_y[i] = g_malloc0(sizeof(drm_cpx) * c->nmux);
    r->dl_w[i] = g_malloc0(sizeof(gfloat) * c->nmux);
    r->dl_id[i] = -100;
  }
  for (gint l = 0; l < c->levels; l++)
    if (c->ilv[l]) {
      r->bittab[l] = g_malloc(sizeof(gint) * 2 * c->nmux);
      drm_block_table(r->bittab[l], 2 * c->nmux, c->ilv[l]);
    }
  r->sf_pos = 0;
  r->sf_done = 0;
}

gint drm_rx_init(drm_rx *r, gint input_fs, drm_image_fn done, gpointer user)
{
  memset(r, 0, sizeof *r);
  r->infs = input_fs;
  if (!rs_kernel[0]) {
    for (gint i = 0; i <= RS_HW * RS_TAB + 1; i++) {
      gdouble t = (gdouble)i / RS_TAB;
      gdouble win = t < RS_HW ? 0.5 + 0.5 * cos(G_PI * t / RS_HW) : 0.0;
      rs_kernel[i] = (float)(sinc(t) * win);
    }
  }
  r->rs_base = r->rs_step = (gdouble)input_fs / FS;
  r->rs_nh = 4096;
  r->rs_hist = g_malloc0(sizeof(gfloat) * r->rs_nh);
  r->nfir = 97;
  r->fir = g_malloc(sizeof(gdouble) * r->nfir);
  for (gint i = 0; i < r->nfir; i++) {
    gdouble t = i - (r->nfir - 1) / 2.0;
    gdouble w = 0.42 - 0.5 * cos(2.0 * G_PI * i / (r->nfir - 1)) +
                0.08 * cos(4.0 * G_PI * i / (r->nfir - 1));
    r->fir[i] = 2.0 * 1650.0 / FS * sinc(2.0 * 1650.0 / FS * t) * w;
  }
  r->firbuf = g_malloc0(sizeof(drm_cpx) * r->nfir);
  r->w1 = 2.0 * G_PI * MIX1 / FS;
  r->w2 = 2.0 * G_PI * MIX2 / FS;
  r->zcap = FS * 6;
  r->z = g_malloc(sizeof(drm_cpx) * r->zcap);
  drm_mot_init(&r->mot, done, user);
  drm_rx_reset(r);
  return 0;
}

void drm_rx_free(drm_rx *r)
{
  msc_free(r);
  g_free(r->rs_hist); g_free(r->fir); g_free(r->firbuf);
  g_free(r->z); g_free(r->dft);
  drm_mot_free(&r->mot);
  memset(r, 0, sizeof *r);
}

void drm_rx_reset(drm_rx *r)
{
  r->state = DRM_RX_SEARCH;
  r->params_ok = 0;
  r->acq_next = r->zbase + r->zlen;
  r->frame_id = -1;
  r->bad_frames = 0;
}

static drm_cpx zat(drm_rx *r, glong n) { return r->z[n - r->zbase]; }

/* DFT of one OFDM symbol, with frequency correction applied at the input. */
static void demod(drm_rx *r, glong w, gdouble foff, gdouble ph0,
                  gint kfrom, gint kto, drm_cpx *out)
{
  gint N = r->nfft;
  drm_cpx u[512];
  gdouble dph = -2.0 * G_PI * foff / FS;
  drm_cpx rot = drm_cpx_exp(ph0), st = drm_cpx_exp(dph);
  for (gint n = 0; n < N; n++) {
    u[n] = drm_cpx_mul(zat(r, w + n), rot);
    rot = drm_cpx_mul(rot, st);
  }
  for (gint k = kfrom; k <= kto; k++) {
    drm_cpx acc = { 0, 0 };
    gint kk = ((k % N) + N) % N, idx = 0;
    for (gint n = 0; n < N; n++) {
      acc = drm_cpx_add(acc, drm_cpx_mul(u[n], r->dft[idx]));
      idx += kk;
      if (idx >= N) idx -= N;
    }
    out[k - kfrom] = drm_cpx_scale(acc, 1.0 / N);
  }
}

/* ---- acquisition -------------------------------------------------------- */
static gint acquire(drm_rx *r, glong a0)
{
  gint len = ACQ_LEN;
  gdouble best = 0;
  gint bm = -1;
  glong bd = 0;
  drm_cpx bg = { 0, 0 };
  drm_cpx *cc = g_malloc(sizeof(drm_cpx) * (len + 1));
  gdouble *ee = g_malloc(sizeof(gdouble) * (len + 1));

  /* guard-interval correlation for each robustness mode */
  for (gint m = 0; m < 3; m++) {
    drm_params p = { m, 1, DRM_QAM4, 0, 1, "" };
    drm_cfg c;
    drm_setup(&c, &p);
    gint N = c.nfft / 4, G = c.nguard / 4, L = N + G;
    gint nn = len - N;
    cc[0] = (drm_cpx){ 0, 0 };
    ee[0] = 0;
    for (gint n = 0; n < nn; n++) {
      drm_cpx x0 = zat(r, a0 + n), x1 = zat(r, a0 + n + N);
      drm_cpx xc = drm_cpx_mul(x0, drm_cpx_conj(x1));
      cc[n + 1] = drm_cpx_add(cc[n], xc);
      ee[n + 1] = ee[n] + 0.5 * (drm_cpx_abs2(x0) + drm_cpx_abs2(x1));
    }
    for (gint d = 0; d < L; d++) {
      drm_cpx g = { 0, 0 };
      gdouble e = 0;
      for (gint s = d; s + G < nn; s += L) {
        g = drm_cpx_add(g, drm_cpx_sub(cc[s + G], cc[s]));
        e += ee[s + G] - ee[s];
      }
      gdouble rho = e > 0 ? drm_cpx_abs(g) / e : 0;
      if (rho > best) { best = rho; bm = m; bd = d; bg = g; }
    }
  }
  g_free(cc);
  g_free(ee);
  if (bm < 0 || best < 0.2) return 0;

  drm_params p = { bm, 1, DRM_QAM4, 0, 1, "" };
  drm_setup(&r->c, &p);
  cfg_scaled(r);
  drm_cfg *c = &r->c;
  gint N = r->nfft, G = r->nguard, L = r->symlen;
  gdouble df = (gdouble)FS / N;
  gdouble eps = -drm_cpx_arg(bg) * FS / (2.0 * G_PI * N);
  gint B = (gint)ceil(MAXOFF / df) + 1;
  gint back = G / 4;
  glong w0 = a0 + bd + G - back;
  gint S = (gint)((len - (w0 - a0) - N) / L);
  if (S > 3 * c->nsym) S = 3 * c->nsym;
  if (S < c->nsym + 5) return 0;
  gint kf = c->kmin - B, kt = c->kmax + B;
  drm_cpx (*Y)[DRM_MAX_CAR + 32] = g_malloc(sizeof(*Y) * S);
  for (gint s = 0; s < S; s++)
    demod(r, w0 + (glong)s * L, eps, -2.0 * G_PI * eps * s * L / FS,
          kf, kt, Y[s]);

  /* integer frequency offset from frequency-pilot continuity */
  static const gint fp[3][3] = { {9,27,36}, {8,24,32}, {5,15,20} };
  gdouble bestb = -1;
  gint bb = 0;
  for (gint b = -B; b <= B; b++) {
    gdouble num = 0, nrm = 0;
    for (gint i = 0; i < 3; i++) {
      drm_cpx acc = { 0, 0 };
      for (gint s = 1; s < S; s++) {
        drm_cpx v = drm_cpx_mul(Y[s][fp[bm][i] + b - kf],
                                drm_cpx_conj(Y[s - 1][fp[bm][i] + b - kf]));
        acc = drm_cpx_add(acc, v);
        nrm += drm_cpx_abs(v);
      }
      num += drm_cpx_abs(acc);
    }
    gdouble score = nrm > 0 ? num / nrm : 0;
    if (score > bestb) { bestb = score; bb = b; }
  }
  if (bestb < 0.3) { g_free(Y); return 0; }

  gdouble ftot = eps + bb * df;
  for (gint s = 0; s < S; s++)
    demod(r, w0 + (glong)s * L, ftot, -2.0 * G_PI * ftot * s * L / FS,
          kf, kt, Y[s]);

  /* 2.3 vs 2.5 kHz bandwidth */
  drm_params p0 = { bm, 0, DRM_QAM4, 0, 1, "" };
  drm_cfg c0;
  drm_setup(&c0, &p0);
  gdouble ein = 0, eout = 0;
  gint nin = 0, nout = 0;
  for (gint s = 0; s < S; s++)
    for (gint k = c->kmin; k <= c->kmax; k++) {
      gdouble e = drm_cpx_abs2(Y[s][k + bb - kf]);
      if (k <= c0.kmax) { ein += e; nin++; }
      else { eout += e; nout++; }
    }
  gint so = (nout && ein > 0 && eout / nout > 0.25 * ein / nin) ? 1 : 0;
  p.so = so;
  drm_setup(&r->c, &p);
  c = &r->c;

  /* frame start from the scattered-pilot lattice */
  static const gint tint[3] = { 5, 3, 4 };
  gint T = tint[bm];
  gdouble sc[DRM_MAX_SYM] = { 0 };
  gdouble scmax = -1, sc2 = -1;
  gint bo = 0;
  for (gint o = 0; o < c->nsym; o++) {
    gdouble sum = 0, nrm = 0;
    for (gint s = 0; s + T < S; s++) {
      gint f1 = (s + o) % c->nsym, f2 = (s + T + o) % c->nsym;
      for (gint k = c->kmin; k <= c->kmax; k++) {
        gint ci = k - c->kmin;
        if (!(c->type[f1][ci] & CT_SCAT) || !(c->type[f2][ci] & CT_SCAT)) continue;
        drm_cpx a = drm_cpx_div(Y[s][k + bb - kf], c->pilot[f1][ci]);
        drm_cpx d = drm_cpx_div(Y[s + T][k + bb - kf], c->pilot[f2][ci]);
        sum += drm_cpx_mul(a, drm_cpx_conj(d)).re;
        nrm += drm_cpx_abs(a) * drm_cpx_abs(d);
      }
    }
    sc[o] = nrm > 0 ? sum / nrm : 0;
  }
  for (gint o = 0; o < c->nsym; o++) {
    if (sc[o] > scmax) { sc2 = scmax; scmax = sc[o]; bo = o; }
    else if (sc[o] > sc2) sc2 = sc[o];
  }

  gdouble emax = 0;
  gdouble es[3 * DRM_MAX_SYM + 2];
  for (gint s = 0; s < S; s++) {
    es[s] = 0;
    for (gint k = c->kmin; k <= c->kmax; k++)
      es[s] += drm_cpx_abs2(Y[s][k + bb - kf]);
    if (es[s] > emax) emax = es[s];
  }
  gint sfirst = 0;
  while (sfirst < S - 1 && es[sfirst] < 0.2 * emax) sfirst++;
  g_free(Y);
  if (scmax < 0.45 || scmax < sc2 + 0.3) return 0;

  w0 += (glong)sfirst * L;
  bo = (bo + sfirst) % c->nsym;
  r->foff = ftot;
  r->wpos = w0;
  r->fs_next = bo;
  r->phase_ref = 0;
  r->n_ref = w0;
  r->nsym_rx = 0;
  r->tacc = 0;
  r->tslope0 = back;
  r->tinit = 0;
  r->fr_full = 0;
  r->nfac = r->nfr = 0;
  r->frame_id = -1;
  r->bad_frames = 0;
  r->fac_since_sync = 0;
  r->params_ok = 0;
  r->mode = bm;
  r->so = so;
  r->state = DRM_RX_SYNC;
  msc_setup(r);
  return 1;
}

/* ---- MSC decoding ------------------------------------------------------- */
static void llr_axis(gint qam, gint levels, gint l, gdouble v, gfloat w,
                     const guint8 *known, gfloat *out)
{
  const gdouble *tab;
  gint npt;
  drm_qam_points(qam, &tab, &npt);
  gdouble d0 = 1e30, d1 = 1e30;
  gint shift = levels - 1 - l;
  for (gint idx = 0; idx < npt; idx++) {
    gint ok = 1;
    for (gint j = 0; j < l; j++)
      if (((idx >> (levels - 1 - j)) & 1) != known[j]) { ok = 0; break; }
    if (!ok) continue;
    gdouble d = (v - tab[idx]) * (v - tab[idx]);
    if ((idx >> shift) & 1) { if (d < d1) d1 = d; }
    else if (d < d0) d0 = d;
  }
  *out = (gfloat)(w * (d1 - d0));
}

static void msc_decode(drm_rx *r, const drm_cpx *q, const gfloat *w)
{
  drm_cfg *c = &r->c;
  gint n2 = 2 * c->nmux;
  gfloat *llr = g_malloc(sizeof(gfloat) * n2);
  gfloat *dl = g_malloc(sizeof(gfloat) * n2);
  guint8 *dec[3] = { NULL, NULL, NULL };
  guint8 *info = g_malloc0(c->nbits + 8);
  guint8 *tmp = g_malloc(n2 + 16);
  gint pos = 0;
  for (gint l = 0; l < c->levels; l++) {
    for (gint i = 0; i < c->nmux; i++) {
      guint8 kr[3], ki[3];
      for (gint j = 0; j < l; j++) {
        kr[j] = dec[j][2 * i];
        ki[j] = dec[j][2 * i + 1];
      }
      llr_axis(c->p.qam, c->levels, l, q[i].re, w[i], kr, &llr[2 * i]);
      llr_axis(c->p.qam, c->levels, l, q[i].im, w[i], ki, &llr[2 * i + 1]);
    }
    if (r->bittab[l])
      for (gint i = 0; i < n2; i++) dl[r->bittab[l][i]] = llr[i];
    else
      memcpy(dl, llr, sizeof(gfloat) * n2);
    drm_viterbi(dl, c->m[l], c->rate[l], c->tailpat[l], FALSE, info + pos);
    if (l + 1 < c->levels) {
      dec[l] = g_malloc0(n2 + 16);
      drm_conv_encode(info + pos, c->m[l], c->rate[l], c->tailpat[l], FALSE, tmp);
      if (r->bittab[l])
        for (gint i = 0; i < n2; i++) dec[l][i] = tmp[r->bittab[l][i]];
      else
        memcpy(dec[l], tmp, n2);
    }
    pos += c->m[l];
  }
  drm_energy_dispersal(info, c->nbits);
  guint8 *bytes = g_malloc0(c->nbytes + 1);
  for (gint i = 0; i < c->nbytes * 8; i++)
    bytes[i >> 3] |= (guint8)(info[i] << (7 - (i & 7)));
  glong before = r->mot.pk_ok;
  drm_mot_packet(&r->mot, bytes, c->nbytes);
  if (r->mot.pk_ok > before) r->msc_ok++; else r->msc_bad++;
  for (gint l = 0; l < 3; l++) g_free(dec[l]);
  g_free(bytes);
  g_free(info);
  g_free(tmp);
  g_free(llr);
  g_free(dl);
}

static void logical_frame(drm_rx *r, glong g, const drm_cpx *y, const gfloat *w)
{
  drm_cfg *c = &r->c;
  gint slot = (gint)(((g % 5) + 5) % 5);
  memcpy(r->dl_y[slot], y, sizeof(drm_cpx) * c->nmux);
  memcpy(r->dl_w[slot], w, sizeof(gfloat) * c->nmux);
  r->dl_id[slot] = g;

  drm_cpx *q = g_malloc(sizeof(drm_cpx) * c->nmux);
  gfloat *qw = g_malloc(sizeof(gfloat) * c->nmux);
  if (c->p.ilong) {
    glong h = g - 4;
    for (gint i = 0; i < c->nmux; i++) {
      glong src = h + i % 5;
      gint sl = (gint)(((src % 5) + 5) % 5);
      if (r->dl_id[sl] == src) {
        q[r->celltab[i]] = r->dl_y[sl][i];
        qw[r->celltab[i]] = r->dl_w[sl][i];
      } else {
        q[r->celltab[i]] = (drm_cpx){ 0, 0 };
        qw[r->celltab[i]] = 0;
      }
    }
  } else {
    for (gint i = 0; i < c->nmux; i++) {
      q[r->celltab[i]] = y[i];
      qw[r->celltab[i]] = w[i];
    }
  }
  gint have = 0;
  for (gint i = 0; i < c->nmux; i++) if (qw[i] > 0) have++;
  if (have > c->nmux / 2) msc_decode(r, q, qw);
  g_free(q);
  g_free(qw);
}

static void frame_msc(drm_rx *r, gint id)
{
  drm_cfg *c = &r->c;
  gint nfull = 0;
  for (gint s = 0; s < c->nsym; s++) nfull += c->nmsc_sym[s];
  gint nfr = r->nfr;
  if (nfr != nfull) return;
  if (id == 2) nfr -= c->ndummy;
  gint start = id * nfull;
  if (r->sf_pos != start) {
    if (id == 0 || r->sf_pos > start) { r->sf_pos = 0; r->sf_done = 0; }
    while (r->sf_pos < start) {
      r->sf_y[r->sf_pos] = (drm_cpx){ 0, 0 };
      r->sf_w[r->sf_pos] = 0;
      r->sf_pos++;
    }
  }
  memcpy(r->sf_y + r->sf_pos, r->fr_y, sizeof(drm_cpx) * nfr);
  memcpy(r->sf_w + r->sf_pos, r->fr_w, sizeof(gfloat) * nfr);
  r->sf_pos += nfr;
  glong sfstart = r->frames_abs - id;
  while (r->sf_done < 3 && r->sf_pos >= (r->sf_done + 1) * c->nmux) {
    logical_frame(r, sfstart + r->sf_done,
                  r->sf_y + (gsize)r->sf_done * c->nmux,
                  r->sf_w + (gsize)r->sf_done * c->nmux);
    r->sf_done++;
  }
}

/* ---- FAC ---------------------------------------------------------------- */
static gint fac_decode(drm_rx *r, gint *id)
{
  gfloat llr[2 * DRM_FAC_CELLS], dl[2 * DRM_FAC_CELLS];
  gint tab[2 * DRM_FAC_CELLS];
  guint8 bits[DRM_FAC_BITS];
  for (gint i = 0; i < DRM_FAC_CELLS; i++) {
    llr[2 * i]      = (gfloat)(r->fac_w[i] * r->fac_y[i].re);
    llr[2 * i + 1]  = (gfloat)(r->fac_w[i] * r->fac_y[i].im);
  }
  drm_block_table(tab, 2 * DRM_FAC_CELLS, 21);
  for (gint i = 0; i < 2 * DRM_FAC_CELLS; i++) dl[tab[i]] = llr[i];
  drm_viterbi(dl, DRM_FAC_BITS, 6, 0, TRUE, bits);
  drm_energy_dispersal(bits, DRM_FAC_BITS);
  guint8 by[6] = { 0 };
  for (gint i = 0; i < 48; i++) by[i >> 3] |= (guint8)(bits[i] << (7 - (i & 7)));
  if (drm_crc(by, 5, 8) != by[5]) return 0;

  static const gint idmap[4] = { -1, 1, 2, 0 };
  *id = idmap[by[0] >> 6];
  if (*id < 0) return 0;
  gint so = (by[0] >> 5) & 1;
  gint ilong = !((by[0] >> 4) & 1);
  gint mscflag = (by[0] >> 3) & 1;
  gint prot = (by[0] >> 2) & 1;
  gint ext = bits[9];
  if (!bits[6]) return 0;                       /* HamDRM: data service */
  gint qam = mscflag ? (ext ? DRM_QAM4 : DRM_QAM16) : DRM_QAM64;
  for (gint i = 0; i < 3; i++) {
    gint ch = 0;
    for (gint b = 0; b < 7; b++) ch = ch << 1 | bits[10 + i * 7 + b];
    gint at = *id * 3 + i;
    if (at >= 0 && at < 9)
      r->label[at] = (ch >= 32 && ch < 127) ? (gchar)ch : 0;
  }
  r->label[9] = 0;

  if (!r->params_ok || so != r->c.p.so || ilong != r->c.p.ilong ||
      qam != r->c.p.qam || prot != r->c.p.prot) {
    drm_params p = r->c.p;
    p.so = so; p.ilong = ilong; p.qam = qam; p.prot = prot;
    gint map_changed = so != r->c.p.so;
    drm_setup(&r->c, &p);
    msc_setup(r);
    r->so = so; r->qam = qam; r->prot = prot; r->ilong = ilong;
    r->params_ok = 1;
    if (map_changed) return 2;
  }

  gdouble num = 0, den = 0;
  for (gint i = 0; i < DRM_FAC_CELLS; i++) {
    drm_cpx y = r->fac_y[i];
    drm_cpx d = { y.re > 0 ? 0.7071 : -0.7071, y.im > 0 ? 0.7071 : -0.7071 };
    num += r->fac_w[i];
    den += r->fac_w[i] * drm_cpx_abs2(drm_cpx_sub(y, d));
  }
  gdouble snr = den > 0 ? 10.0 * log10(num / den) : 40.0;
  r->snr = r->fac_ok ? 0.8 * r->snr + 0.2 * snr : snr;
  return 1;
}

static void frame_end(drm_rx *r)
{
  gint id = -1, ok = 0;
  if (!r->fr_full) { r->nfac = 0; r->nfr = 0; return; }
  r->fr_full = 0;
  if (r->nfac == DRM_FAC_CELLS) ok = fac_decode(r, &id);
  r->frames_abs++;
  if (ok) {
    r->fac_ok++;
    r->fac_since_sync++;
    r->bad_frames = 0;
  } else {
    r->fac_bad++;
    r->bad_frames++;
    id = r->frame_id >= 0 ? (r->frame_id + 1) % 3 : -1;
    if (r->bad_frames >= 8 || (r->fac_since_sync == 0 && r->bad_frames >= 4)) {
      r->state = DRM_RX_SEARCH;
      r->params_ok = 0;
      r->acq_next = r->wpos;
      drm_mot_flush(&r->mot);
    }
  }
  r->frame_id = id;
  if (ok == 1 && r->params_ok && id >= 0 && r->state == DRM_RX_SYNC)
    frame_msc(r, id);
  else if (ok != 1 && r->params_ok && id >= 0 && r->bad_frames < 3)
    frame_msc(r, id);
  r->nfac = 0;
  r->nfr = 0;
}

/* ---- tracking / equalisation -------------------------------------------- */
static void equalize(drm_rx *r, glong j)
{
  drm_cfg *c = &r->c;
  drm_rx_sym *sj = &r->ring[j % 16];
  static const gint fint_t[3] = { 4, 2, 1 }, tint_t[3] = { 5, 3, 4 };
  gint fint = fint_t[c->p.mode], T = tint_t[c->p.mode];
  gint kbase = (gint)(fint / 2.0 + 0.5);
  drm_cpx H[DRM_MAX_CAR] = { { 0, 0 } };

  for (gint k = kbase; k <= c->kmax; k += fint) {
    if (k < c->kmin) continue;
    gint ci = k - c->kmin;
    gint rk = ((k - kbase) / fint) % T;
    gint back = ((sj->fs - rk) % T + T) % T;
    glong j1 = j - back, j2 = j1 + T;
    drm_cpx h1 = { 0, 0 }, h2 = { 0, 0 };
    gint have1 = j1 >= 0 && j1 > r->nsym_rx - 16;
    gint have2 = j2 < r->nsym_rx;
    if (have1) h1 = r->ring[j1 % 16].h[ci];
    if (have2) h2 = r->ring[j2 % 16].h[ci];
    if (have1 && have2) H[ci] = drm_cpx_add(h1, drm_cpx_scale(drm_cpx_sub(h2, h1), (gdouble)back / T));
    else H[ci] = have1 ? h1 : h2;
  }

  static const gdouble sw = 0.25;
  drm_cpx tmp[DRM_MAX_CAR];
  gint first = kbase < c->kmin ? kbase + fint * ((c->kmin - kbase + fint - 1) / fint) : kbase;
  drm_cpx g = { 0, 0 };
  for (gint k = first; k + fint <= c->kmax; k += fint)
    g = drm_cpx_add(g, drm_cpx_mul(H[k + fint - c->kmin],
                                   drm_cpx_conj(H[k - c->kmin])));
  drm_cpx rot = drm_cpx_abs(g) > 0 ? drm_cpx_scale(g, 1.0 / drm_cpx_abs(g))
                                   : (drm_cpx){ 1, 0 };
  for (gint k = first; k <= c->kmax; k += fint) {
    gint ci = k - c->kmin;
    drm_cpx lo = k - fint >= first ? drm_cpx_mul(H[ci - fint], rot) : H[ci];
    drm_cpx hi = k + fint <= c->kmax ? drm_cpx_mul(H[ci + fint], drm_cpx_conj(rot)) : H[ci];
    drm_cpx a = drm_cpx_scale(H[ci], 1 - 2 * sw);
    tmp[ci] = drm_cpx_add(a, drm_cpx_scale(drm_cpx_add(lo, hi), sw));
  }
  for (gint k = first; k <= c->kmax; k += fint)
    H[k - c->kmin] = tmp[k - c->kmin];

  for (gint k = c->kmin; k <= c->kmax; k++) {
    gint ci = k - c->kmin;
    if (k >= kbase && (k - kbase) % fint == 0) continue;
    gint ka = kbase + ((k - kbase) / fint) * fint;
    if (k < kbase) ka = kbase;
    gint kb = ka + fint;
    if (ka < c->kmin) ka = kb;
    if (kb > c->kmax) kb = ka;
    drm_cpx ha = H[ka - c->kmin], hb = H[kb - c->kmin];
    H[ci] = kb == ka ? ha
      : drm_cpx_add(ha, drm_cpx_scale(drm_cpx_sub(hb, ha), (gdouble)(k - ka) / (kb - ka)));
  }

  drm_cpx sl = { 0, 0 };
  for (gint k = kbase; k + fint <= c->kmax; k += fint)
    if (k >= c->kmin)
      sl = drm_cpx_add(sl, drm_cpx_mul(H[k + fint - c->kmin],
                                       drm_cpx_conj(H[k - c->kmin])));
  gdouble tau = -drm_cpx_arg(sl) / fint * r->nfft / (2.0 * G_PI);
  if (r->tinit < 3 * T) r->tinit++;
  else {
    gdouble e = tau - r->tslope0;
    if (e > 3) e = 3; else if (e < -3) e = -3;
    r->tacc += 0.05 * (e - r->tacc);
    r->sro += SRO_GAIN * r->tacc / r->symlen;
    if (r->sro > 0.006) r->sro = 0.006;
    else if (r->sro < -0.006) r->sro = -0.006;
    r->rs_step = r->rs_base * (1 + r->sro);
  }

  gint fs = sj->fs;
  if (fs == 0) { r->nfac = 0; r->nfr = 0; r->fr_full = 1; }
  for (gint ci = 0; ci < c->ncar; ci++) {
    guint8 ty = c->type[fs][ci];
    if (ty != CT_MSC && ty != CT_FAC) continue;
    gdouble hh = drm_cpx_abs2(H[ci]);
    drm_cpx y = hh > 1e-12 ? drm_cpx_div(sj->y[ci], H[ci]) : (drm_cpx){ 0, 0 };
    gfloat w = (gfloat)hh;
    if (ty == CT_FAC) {
      if (r->nfac < DRM_FAC_CELLS) {
        r->fac_y[r->nfac] = y;
        r->fac_w[r->nfac] = w;
        r->nfac++;
      }
    } else if (r->fr_y) {
      r->fr_y[r->nfr] = y;
      r->fr_w[r->nfr] = w;
      r->nfr++;
    }
  }
  if (fs == c->nsym - 1) frame_end(r);
}

static void track_symbol(drm_rx *r)
{
  drm_cfg *c = &r->c;
  glong j = r->nsym_rx;
  drm_rx_sym *s = &r->ring[j % 16];
  gdouble ph = r->phase_ref - 2.0 * G_PI * r->foff * (gdouble)(r->wpos - r->n_ref) / FS;
  demod(r, r->wpos, r->foff, ph, c->kmin, c->kmax, s->y);
  s->fs = r->fs_next;
  for (gint ci = 0; ci < c->ncar; ci++)
    s->h[ci] = (c->type[s->fs][ci] & CT_PILOT)
      ? drm_cpx_div(s->y[ci], c->pilot[s->fs][ci]) : (drm_cpx){ 0, 0 };
  r->nsym_rx++;

  if (j > 0) {
    drm_rx_sym *p = &r->ring[(j - 1) % 16];
    drm_cpx acc = { 0, 0 };
    for (gint ci = 0; ci < c->ncar; ci++)
      if ((c->type[s->fs][ci] & CT_FREQ) && (c->type[p->fs][ci] & CT_FREQ))
        acc = drm_cpx_add(acc, drm_cpx_mul(s->h[ci], drm_cpx_conj(p->h[ci])));
    gdouble dfr = drm_cpx_arg(acc) / (2.0 * G_PI * r->symlen / (gdouble)FS);
    if (fabs(dfr) < 20.0) {
      gdouble phn = r->phase_ref - 2.0 * G_PI * r->foff * (gdouble)(r->wpos - r->n_ref) / FS;
      r->foff += 0.05 * dfr;
      r->phase_ref = phn;
      r->n_ref = r->wpos;
    }
  }

  static const gint tint_t[3] = { 5, 3, 4 };
  gint T = tint_t[c->p.mode];
  if (j - T >= 0) equalize(r, j - T);
  if (r->state != DRM_RX_SYNC) return;

  r->wpos += r->symlen;
  r->fs_next = (r->fs_next + 1) % c->nsym;
  gint d = 0;
  if (r->tacc > 0.6) d = 1;
  else if (r->tacc < -0.6) d = -1;
  if (d) {
    r->wpos += d;
    r->tacc -= d;
    for (gint i = 0; i < 16; i++)
      for (gint ci = 0; ci < c->ncar; ci++) {
        gint k = c->kmin + ci;
        drm_cpx rt = drm_cpx_exp(2.0 * G_PI * k * d / r->nfft);
        r->ring[i].h[ci] = drm_cpx_mul(r->ring[i].h[ci], rt);
        r->ring[i].y[ci] = drm_cpx_mul(r->ring[i].y[ci], rt);
      }
  }
}

/* ---- input pipeline ----------------------------------------------------- */
static void push_z(drm_rx *r, drm_cpx v)
{
  if (r->zlen == r->zcap) {
    glong keep_from = r->state == DRM_RX_SYNC ? r->wpos - 64 : r->acq_next;
    glong drop = keep_from - r->zbase;
    if (drop < r->zcap / 4) drop = r->zcap / 4;
    if (drop > r->zlen) drop = r->zlen;
    if (drop > 0) {
      memmove(r->z, r->z + drop, sizeof(drm_cpx) * (r->zlen - drop));
      r->zlen -= (gint)drop;
      r->zbase += drop;
      if (r->state == DRM_RX_SEARCH && r->acq_next < r->zbase) r->acq_next = r->zbase;
      if (r->state == DRM_RX_SYNC && r->wpos < r->zbase) drm_rx_reset(r);
    }
  }
  r->z[r->zlen++] = v;
}

static void at12k(drm_rx *r, gdouble x)
{
  drm_cpx m = drm_cpx_mul((drm_cpx){ x, 0 }, drm_cpx_exp(-r->ph1));
  r->ph1 += r->w1;
  if (r->ph1 > 2.0 * G_PI) r->ph1 -= 2.0 * G_PI;
  r->firbuf[r->firpos] = m;
  drm_cpx acc = { 0, 0 };
  gint p = r->firpos;
  for (gint i = 0; i < r->nfir; i++) {
    acc = drm_cpx_add(acc, drm_cpx_scale(r->firbuf[p], r->fir[i]));
    if (--p < 0) p = r->nfir - 1;
  }
  if (++r->firpos == r->nfir) r->firpos = 0;
  push_z(r, drm_cpx_mul(acc, drm_cpx_exp(r->ph2)));
  r->ph2 += r->w2;
  if (r->ph2 > 2.0 * G_PI) r->ph2 -= 2.0 * G_PI;
  r->level = 0.9995 * r->level + 0.0005 * fabs(x);

  glong have = r->zbase + r->zlen;
  if (r->state == DRM_RX_SEARCH) {
    if (have >= r->acq_next + ACQ_LEN) {
      if (!acquire(r, r->acq_next)) r->acq_next += ACQ_STEP;
    }
  }
  while (r->state == DRM_RX_SYNC && r->wpos + r->nfft + 2 <= have)
    track_symbol(r);
}

void drm_rx_set_clock(drm_rx *r, gdouble ppm)
{
  r->sro = isfinite(ppm) ? -ppm * 1e-6 : 0;
  r->rs_step = r->rs_base * (1 + r->sro);
}

void drm_rx_process(drm_rx *r, const gfloat *x, gint n)
{
  gdouble fc = RS_FC / r->infs;
  gdouble tstep = 2.0 * fc;
  gint hw = (gint)ceil(RS_HW / tstep) + 1;
  for (gint i = 0; i < n; i++) {
    r->rs_hist[r->rs_count & (r->rs_nh - 1)] = x[i];
    r->rs_count++;
    while (r->rs_pos + hw < r->rs_count) {
      glong c0 = (glong)floor(r->rs_pos);
      gdouble acc = 0;
      for (glong k = c0 - hw + 1; k <= c0 + hw; k++) {
        if (k < 0) continue;
        gdouble t = fabs((r->rs_pos - k) * tstep) * RS_TAB;
        gint ti = (gint)t;
        if (ti >= RS_HW * RS_TAB) continue;
        gdouble fr = t - ti;
        gdouble kv = rs_kernel[ti] * (1.0 - fr) + rs_kernel[ti + 1] * fr;
        acc += kv * r->rs_hist[k & (r->rs_nh - 1)];
      }
      at12k(r, acc * tstep);
      r->rs_pos += r->rs_step;
    }
  }
}
