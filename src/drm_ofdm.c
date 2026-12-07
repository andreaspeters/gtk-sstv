/* drm_ofdm.c - HamDRM mode tables, cell map and derived geometry.
 *
 * Independent implementation for the sstv-for-linux receiver.  Only the
 * on-air protocol constants are reproduced; no foreign source is used.
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "drm.h"

typedef struct {
  gint nfft, gnum, gden, nsym;
  gint kmin[2], kmax[2];
  gint ntime;
  const gint (*time)[2];
  const gint (*freq)[2];
  const gint (*fac)[2];
  gint fint, tint;
  gint x, y, k0;
  gint wzcols;
  const gint *w, *z;
  gint q;
  gint boost[2][4];
} drm_mode_tab;

static const gint timeA[16][2] = {
  {6,973},{7,205},{11,717},{12,264},{15,357},{16,357},{23,952},{29,440},
  {30,856},{33,88},{34,88},{38,68},{39,836},{41,836},{45,836},{46,1008}
};
static const gint timeB[15][2] = {
  {6,304},{10,331},{11,108},{14,620},{17,192},{18,704},{27,44},{28,432},
  {30,588},{33,844},{34,651},{38,651},{40,651},{41,460},{44,944}
};
static const gint timeE[8][2] = {
  {7,432},{8,331},{13,108},{14,620},{21,192},{22,704},{26,44},{27,304}
};

static const gint freqA[3][2] = { {9,205},{27,836},{36,215} };
static const gint freqB[3][2] = { {8,331},{24,651},{32,555} };
static const gint freqE[3][2] = { {5,788},{15,1014},{20,332} };

static const gint facA[45][2] = {
  {1,10},{1,22},{1,30},{1,50},{2,14},{2,26},{2,34},{3,18},{3,30},{3,38},
  {4,22},{4,34},{4,42},{5,18},{5,26},{5,38},{5,46},{6,22},{6,30},{6,42},
  {6,50},{7,26},{7,34},{7,46},{8,10},{8,30},{8,38},{8,50},{9,14},{9,34},
  {9,42},{10,18},{10,38},{10,46},{11,10},{11,22},{11,42},{11,50},{12,14},
  {12,26},{12,46},{13,18},{13,30},{14,22},{14,34}
};
static const gint facB[45][2] = {
  {0,21},{1,11},{1,23},{1,35},{2,13},{2,25},{2,37},{3,15},{3,27},{3,39},
  {4,5},{4,17},{4,29},{4,41},{5,7},{5,19},{5,31},{6,9},{6,21},{6,33},
  {7,11},{7,23},{7,35},{8,13},{8,25},{8,37},{9,15},{9,27},{9,39},{10,5},
  {10,17},{10,29},{10,41},{11,7},{11,19},{11,31},{12,9},{12,21},{12,33},
  {13,11},{13,23},{13,35},{14,13},{14,25},{14,37}
};
static const gint facE[45][2] = {
  {1,7},{1,23},{2,8},{2,16},{2,24},{3,9},{3,17},{4,10},{4,18},{5,11},
  {5,19},{6,4},{6,12},{7,13},{7,21},{8,6},{8,14},{8,22},{9,7},{9,23},
  {10,8},{10,16},{10,24},{11,9},{11,13},{11,17},{12,10},{12,18},{13,11},
  {13,19},{14,4},{14,12},{14,16},{15,13},{15,21},{16,6},{16,14},{16,22},
  {17,7},{17,23},{18,8},{18,16},{18,24},{19,9},{19,17}
};

static const gint wA[15] = {228,341,455,455,569,683,683,796,910,910,0,114,114,228,341};
static const gint zA[15] = {0,81,248,18,106,106,122,116,31,129,129,39,33,32,111};
static const gint wB[15] = {512,0,512,0,512,0,512,0,512,0,512,0,512,0,512};
static const gint zB[15] = {0,57,164,64,12,168,255,161,106,118,25,232,132,233,38};
static const gint wE[20] = {512,0,512,0,512,0,512,0,512,0,512,0,512,0,512,0,512,0,512,0};
static const gint zE[20] = {0,57,164,64,12,168,255,161,106,118,25,232,132,233,38,
                            168,255,161,106,118};

static const drm_mode_tab modes[3] = {
  { 1152, 1, 9, 15, {2,2}, {54,58}, 16, timeA, freqA, facA, 4, 5, 4, 5, 2, 3, wA, zA, 36,
     { {2,4,50,54}, {2,6,54,58} } },
  { 1024, 1, 4, 15, {1,1}, {45,51}, 15, timeB, freqB, facB, 2, 3, 2, 3, 1, 5, wB, zB, 12,
     { {1,3,43,45}, {1,3,49,51} } },
  {  640, 1, 2, 20, {1,1}, {29,31},  8, timeE, freqE, facE, 1, 4, 1, 4, 1, 5, wE, zE, 10,
     { {1,29,0,0}, {1,31,0,0} } }
};

static drm_cpx polar(gdouble amp, gint ph1024)
{
  gdouble ph = 2.0 * G_PI * ph1024 / 1024.0;
  drm_cpx r = { amp * cos(ph), amp * sin(ph) };
  return r;
}

static gint imod(gint a, gint b) { return a < 0 ? a % b + b : a % b; }

gint drm_setup(drm_cfg *c, const drm_params *p)
{
  if (!c || !p || p->mode < 0 || p->mode > 2 || p->so < 0 || p->so > 1 ||
      p->qam < 0 || p->qam > 2 || p->prot < 0 || p->prot > 1)
    return -1;

  memset(c, 0, sizeof *c);
  c->p = *p;
  const drm_mode_tab *m = &modes[p->mode];
  c->nfft = m->nfft;
  c->nguard = m->nfft * m->gnum / m->gden;
  c->symlen = c->nfft + c->nguard;
  c->nsym = m->nsym;
  c->kmin = m->kmin[p->so];
  c->kmax = m->kmax[p->so];
  c->ncar = c->kmax - c->kmin + 1;
  c->idc = 6000 * c->nfft / 48000;
  const gint *boost = m->boost[p->so];
  gint nsf = c->nsym * DRM_FRAMES_SF;

  for (gint s = 0; s < nsf; s++) {
    gint fs = s % c->nsym;
    gint k0 = (gint)(m->fint / 2.0 + 0.5) + m->fint * (fs % m->tint);
    for (gint k = c->kmin; k <= c->kmax; k++) {
      gint ci = k - c->kmin;
      guint8 ty = CT_MSC;
      drm_cpx v = { 0, 0 };

      for (gint i = 0; i < DRM_FAC_CELLS; i++)
        if (m->fac[i][0] == fs && m->fac[i][1] == k) { ty = CT_FAC; break; }

      if (k >= k0 && (k - k0) % (m->fint * m->tint) == 0) {
        gint n = fs % m->y, mm = fs / m->y;
        gint pp = (k - m->k0 - n * m->x) / (m->x * m->y);
        gint ph = imod(4 * m->z[n * m->wzcols + mm] +
                       pp * m->w[n * m->wzcols + mm] +
                       pp * pp * (1 + fs) * m->q, 1024);
        gint b = 0;
        for (gint i = 0; i < 4; i++) if (boost[i] == k) b = 1;
        ty = CT_SCAT | (b ? CT_BOOST : 0);
        v = polar(b ? 2.0 : sqrt(2.0), ph);
      }

      if (fs == 0) {
        for (gint i = 0; i < m->ntime; i++)
          if (m->time[i][0] == k) {
            ty = (ty & CT_SCAT) ? (ty | CT_TIME) : CT_TIME;
            v = polar(sqrt(2.0), m->time[i][1]);
          }
      }

      for (gint i = 0; i < 3; i++)
        if (m->freq[i][0] == k) {
          ty = (ty & (CT_SCAT | CT_TIME)) ? (ty | CT_FREQ) : CT_FREQ;
          gint ph = m->freq[i][1];
          if (p->mode == DRM_MODE_E && i != 2 && (fs & 1)) ph = (ph + 512) % 1024;
          v = polar(sqrt(2.0), ph);
        }

      if (k == 0 || (p->mode == DRM_MODE_A && (k == 1 || k == -1))) {
        ty = CT_DC;
        v = (drm_cpx){ 0, 0 };
      }
      c->type[s][ci] = ty;
      c->pilot[s][ci] = (ty & CT_PILOT) ? v : (drm_cpx){ 0, 0 };
    }
  }

  gint total = 0;
  for (gint s = 0; s < nsf; s++) {
    c->nmsc_sym[s] = c->nfac_sym[s] = 0;
    for (gint ci = 0; ci < c->ncar; ci++) {
      if (c->type[s][ci] == CT_MSC) { c->nmsc_sym[s]++; total++; }
      if (c->type[s][ci] == CT_FAC) c->nfac_sym[s]++;
    }
  }
  c->nmux = total / DRM_FRAMES_SF;
  c->ndummy = total - c->nmux * DRM_FRAMES_SF;
  c->nmsc_sym[nsf - 1] -= c->ndummy;

  gint n2 = 2 * c->nmux - 12;
  if (p->qam == DRM_QAM4) {
    c->levels = 1;
    c->rate[0] = 6;
    c->ilv[0] = 21;
  } else if (p->qam == DRM_QAM16) {
    c->levels = 2;
    c->rate[0] = p->prot ? 4 : 2;
    c->rate[1] = p->prot ? 9 : 7;
    c->ilv[0] = 13;
    c->ilv[1] = 21;
  } else {
    c->levels = 3;
    static const gint r64[2][3] = { {0,4,9}, {2,7,10} };
    for (gint i = 0; i < 3; i++) c->rate[i] = r64[p->prot][i];
    c->ilv[0] = 0;
    c->ilv[1] = 13;
    c->ilv[2] = 21;
  }
  c->nbits = 0;
  for (gint i = 0; i < c->levels; i++) {
    const gint *pt = drm_punct[c->rate[i]];
    c->m[i] = pt[0] * (n2 / pt[1]);
    c->tailpat[i] = n2 - pt[1] * (n2 / pt[1]);
    c->nbits += c->m[i];
  }
  c->nbytes = c->nbits / 8;
  c->paclen = c->nbytes - 3;
  return 0;
}

gdouble drm_frame_seconds(const drm_cfg *c)
{
  return (gdouble)c->symlen * c->nsym / 48000.0;
}
