/* drm_mot.c - HamDRM MOT packet/data-group reassembly
 *
 * Clean-room implementation against drm.h.  Handles MOT packet CRC
 * checking, data-group de-framing (bit reader), header and body
 * segments of type 3/4 objects and reports completed images through
 * the done() callback.
 */

#include <string.h>
#include "drm.h"

/* ------------------------------------------------------------------ */
/* bit reader (MSB-first over a byte buffer)                          */
/* ------------------------------------------------------------------ */

typedef struct {
  const guint8 *d;
  glong  nbits;   /* total readable bits */
  glong  pos;     /* current bit position */
} bits_r;

static void
bits_init (bits_r *r, const guint8 *d, glong nbits)
{
  r->d = d;
  r->nbits = nbits;
  r->pos = 0;
}

/* Read up to 32 bits MSB-first. */
static guint
bits_read (bits_r *r, gint n)
{
  guint v = 0;
  for (gint i = 0; i < n; i++, r->pos++) {
    if (r->pos >= r->nbits)
      return v;
    v = (v << 1) |
        (guint)((r->d[r->pos >> 3] >> (7 - (r->pos & 7))) & 1);
  }
  return v;
}

static void
bits_skip (bits_r *r, gint n)
{
  r->pos += n;
  if (r->pos > r->nbits)
    r->pos = r->nbits;
}

/* ------------------------------------------------------------------ */
/* object slot helpers                                                  */
/* ------------------------------------------------------------------ */

static void
obj_clear (drm_mot_obj *o)
{
  if (o->seg) {
    for (gint i = 0; i < o->nseg; i++)
      g_free (o->seg[i]);
    g_free (o->seg);
    o->seg = NULL;
  }
  if (o->seglen) {
    g_free (o->seglen);
    o->seglen = NULL;
  }
  g_free (o->hdr);
  memset (o, 0, sizeof *o);
  o->last = -1;
}

/* Ensure the segment tables of o can hold at least nseg entries. */
static void
obj_grow (drm_mot_obj *o, gint need)
{
  if (need <= o->nseg)
    return;
  gint newseg = o->nseg ? o->nseg : 8;
  while (newseg < need)
    newseg += 64;
  o->seg = g_renew (guint8 *, o->seg, newseg);
  for (gint i = o->nseg; i < newseg; i++)
    o->seg[i] = NULL;
  o->seglen = g_renew (gint, o->seglen, newseg);
  for (gint i = o->nseg; i < newseg; i++)
    o->seglen[i] = 0;
  o->nseg = newseg;
}

/* ------------------------------------------------------------------ */
/* public lifecycle                                                       */
/* ------------------------------------------------------------------ */

void
drm_mot_init (drm_mot *m, drm_image_fn done, gpointer user)
{
  memset (m, 0, sizeof *m);
  for (gint i = 0; i < MOT_RX_OBJ; i++)
    m->obj[i].last = -1;
  m->done = done;
  m->user = user;
  m->cur = -1;
}

void
drm_mot_free (drm_mot *m)
{
  for (gint i = 0; i < MOT_RX_OBJ; i++)
    obj_clear (&m->obj[i]);
  m->cur = -1;
}

void
drm_mot_flush (drm_mot *m)
{
  if (m->cur >= 0 && m->cur < MOT_RX_OBJ)
    obj_clear (&m->obj[m->cur]);
  m->cur = -1;
}

void
drm_mot_progress (const drm_mot *m, gint *have, gint *total,
                  const gchar **name)
{
  gint hv = 0, tot = 0;
  const gchar *nm = "";
  if (m->cur >= 0 && m->cur < MOT_RX_OBJ) {
    const drm_mot_obj *o = &m->obj[m->cur];
    hv = o->nhave;
    if (o->last >= 0)
      tot = o->last + 1;
    else if (o->bodysize > 0)
      tot = 0;          /* body size known but no final segment yet */
    nm = o->name[0] ? o->name : "";
  }
  if (have) *have = hv;
  if (total) *total = tot;
  if (name) *name = nm;
}

/* ------------------------------------------------------------------ */
/* object completion / partial flush                                        */
/* ------------------------------------------------------------------ */

static void
emit_partial (const drm_mot_obj *o, gboolean complete,
              drm_image_fn done, gpointer user)
{
  if (!o->done && o->nhave == 0)
    return;
  if (!done)
    return;

  /* contiguous prefix of present segments */
  gint cnt = 0;
  glong len = 0;
  if (o->done) {
    /* full object already handled by check_done; nothing extra */
    return;
  }
  while (cnt < o->nseg && o->seg && o->seg[cnt]) {
    len += o->seglen[cnt];
    cnt++;
  }
  if (cnt == 0)
    return;

  guint8 *buf = g_malloc ((gsize)len);
  guint8 *p = buf;
  for (gint i = 0; i < cnt; i++) {
    memcpy (p, o->seg[i], (gsize)o->seglen[i]);
    p += o->seglen[i];
  }
  done (user, o->name[0] ? o->name : "drm_image.jpg",
        buf, (gsize)len, complete);
  g_free (buf);
}

static void
check_done (drm_mot *m, drm_mot_obj *o)
{
  if (o->done)
    return;
  if (!o->hdrok || o->last < 0 || o->nhave < o->last + 1)
    return;

  glong sum = 0;
  for (gint i = 0; i <= o->last; i++) {
    if (!o->seg[i])
      return;
    sum += o->seglen[i];
  }
  if (o->bodysize > 0 && sum != o->bodysize)
    return;

  guint8 *buf = g_malloc ((gsize)sum);
  guint8 *p = buf;
  for (gint i = 0; i <= o->last; i++) {
    memcpy (p, o->seg[i], (gsize)o->seglen[i]);
    p += o->seglen[i];
  }
  o->done = 1;
  if (m->done)
    m->done (m->user, o->name[0] ? o->name : "drm_image.jpg",
             buf, (gsize)sum, FALSE);
  g_free (buf);
}

static void
flush_obj (drm_mot *m, drm_mot_obj *o)
{
  if (!o || !o->used || o->done || o->nhave == 0 || o->flushed >= o->nhave)
    return;
  emit_partial (o, TRUE, m->done, m->user);
  o->flushed = o->nhave;
}

/* Find a slot for tid, flushing/evicting as needed. */
static drm_mot_obj *
get_obj (drm_mot *m, guint tid)
{
  /* reuse an existing used slot with the same tid */
  for (gint i = 0; i < MOT_RX_OBJ; i++)
    if (m->obj[i].used && m->obj[i].tid == tid) {
      m->cur = i;
      return &m->obj[i];
    }
  /* flush current, then take an unused or oldest slot */
  flush_obj (m, m->cur >= 0 ? &m->obj[m->cur] : NULL);
  m->cur = -1;

  drm_mot_obj *slot = NULL;
  for (gint i = 0; i < MOT_RX_OBJ; i++)
    if (!m->obj[i].used) {
      slot = &m->obj[i];
      break;
    }
  if (!slot) {                     /* all busy: evict the oldest */
    gint oldest = 0;
    for (gint i = 1; i < MOT_RX_OBJ; i++)
      if (m->obj[i].age < m->obj[oldest].age)
        oldest = i;
    flush_obj (m, &m->obj[oldest]);
    obj_clear (&m->obj[oldest]);
    slot = &m->obj[oldest];
  }

  slot->used = 1;
  slot->tid = tid;
  slot->age = ++m->clock;
  slot->last = -1;
  slot->done = 0;
  slot->flushed = 0;
  slot->nhave = 0;
  slot->segsize = 0;
  slot->hdr = NULL;
  slot->hdrlen = 0;
  slot->hdrok = 0;
  slot->bodysize = 0;
  slot->name[0] = '\0';
  slot->nseg = 0;
  slot->seg = NULL;
  slot->seglen = NULL;
  m->cur = (gint)(slot - m->obj);
  return slot;
}

/* ------------------------------------------------------------------ */
/* header segment (MOT type 3)                                                 */
/* ------------------------------------------------------------------ */

static void
parse_header (drm_mot *m, drm_mot_obj *o)
{
  if (o->hdrlen < 7)
    return;

  bits_r r;
  bits_init (&r, o->hdr, (glong)o->hdrlen * 8);

  guint32 bodysize = (guint32)bits_read (&r, 28);
  guint32 hsize    = (guint32)bits_read (&r, 13);
  bits_skip (&r, 6);
  bits_skip (&r, 9);

  if (hsize > (guint32)o->hdrlen)
    hsize = (guint32)o->hdrlen;
  o->bodysize = (glong)bodysize;

  while (r.pos + 8 <= (glong)hsize * 8) {
    guint pli = bits_read (&r, 2);
    guint id  = bits_read (&r, 6);
    guint len = 0;
    if (pli == 1) {
      len = 1;
    } else if (pli == 2) {
      len = 4;
    } else if (pli == 3) {
      guint ext = (guint)bits_read (&r, 1);
      len = (gint)bits_read (&r, ext ? 15 : 7);
    }
    glong start = r.pos / 8;
    if (start + (glong)len > (glong)hsize)
      break;
    if (id == 12 && len > 1) {
      /* filename parameter: len-1 payload bytes after the length byte */
      const guint8 *src = o->hdr + start + 1;
      gint n = len - 1;
      if (n > 95)
        n = 95;
      for (gint i = 0; i < n; i++) {
        guint8 c = src[i];
        if (c == '/' || c == '\\' || c < 0x20)
          c = '_';
        o->name[i] = (gchar)c;
      }
      o->name[n] = '\0';
    }
    r.pos = (start + (glong)len) * 8;
  }
  o->hdrok = 1;
}

/* ------------------------------------------------------------------ */
/* data group                                                            */
/* ------------------------------------------------------------------ */

static void
handle_dg (drm_mot *m, const guint8 *d, gint n)
{
  bits_r r;
  bits_init (&r, d, (glong)n * 8);

  guint ext   = (guint)bits_read (&r, 1);
  guint crcf  = (guint)bits_read (&r, 1);
  guint segf  = (guint)bits_read (&r, 1);
  guint uaf   = (guint)bits_read (&r, 1);
  guint type  = (guint)bits_read (&r, 4);
  guint pad   = (guint)bits_read (&r, 8);
  (void)pad;

  if (crcf) {
    if (n < 3) {
      m->dg_bad++;
      return;
    }
    guint crc_calc = drm_crc (d, n - 2, 16);
    guint crc_pk   = ((guint)d[n - 2] << 8) | d[n - 1];
    if (crc_calc != crc_pk) {
      m->dg_bad++;
      return;
    }
    n -= 2;
    r.nbits = (glong)n * 8;
  }
  m->dg_ok++;

  if (ext)
    bits_skip (&r, 16);

  gint last = 0, segnum = 0;
  if (segf) {
    last = (gint)bits_read (&r, 1);
    segnum = (gint)bits_read (&r, 15);
  }

  guint tid = 0;
  gboolean havetid = FALSE;
  if (uaf) {
    bits_skip (&r, 3);
    havetid = (gboolean)bits_read (&r, 1);
  }
  guint len = (guint)bits_read (&r, 4);
  if (havetid) {
    tid = bits_read (&r, 16);
    len -= 2;
  }
  if (len > 0)
    bits_skip (&r, (gint)len * 8);

  if (!havetid || !segf || (type != 3 && type != 4))
    return;

  bits_skip (&r, 3);
  guint ssize = (guint)bits_read (&r, 13);
  glong start = r.pos / 8;
  if (start + ssize > (glong)n)
    return;
  const guint8 *payload = d + start;

  drm_mot_obj *o = get_obj (m, tid);

  if (type == 3) {
    /* header segment */
    if ((glong)segnum * MOT_HDR_SEG != (glong)o->hdrlen) {
      /* segment numbering must be consistent with hdrlen */
    }
    if (segnum == 0) {
      /* new header: reset */
      g_free (o->hdr);
      o->hdr = NULL;
      o->hdrlen = 0;
      o->hdrok = 0;
      o->bodysize = 0;
      o->name[0] = '\0';
    }
    if (o->hdrlen > 0 && (glong)segnum * MOT_HDR_SEG <= o->hdrlen &&
        o->hdr) {
      /* duplicate segment already present: ignore */
      return;
    }
    glong off = (glong)segnum * MOT_HDR_SEG;
    guint8 *hdr = g_realloc (o->hdr, (gsize)(off + ssize));
    memset (hdr + o->hdrlen, 0, (gsize)(off + ssize - o->hdrlen));
    memcpy (hdr + off, payload, (gsize)ssize);
    o->hdr = hdr;
    o->hdrlen = (gint)(off + ssize);
    if (last)
      parse_header (m, o);
    return;
  }

  /* type == 4: body segment */
  if (segnum >= 32768)
    return;
  obj_grow (o, segnum + 1);
  if (last)
    o->last = segnum;
  else if (!o->segsize)
    o->segsize = (gint)ssize;

  if (!o->seg[segnum]) {
    guint8 *buf = g_malloc ((gsize)ssize);
    memcpy (buf, payload, (gsize)ssize);
    o->seg[segnum] = buf;
    o->seglen[segnum] = (gint)ssize;
    o->nhave++;
  }
  check_done (m, o);
}

/* ------------------------------------------------------------------ */
/* packet entry point                                                      */
/* ------------------------------------------------------------------ */

void
drm_mot_packet (drm_mot *m, const guint8 *pk, gint nbytes)
{
  if (nbytes < 3) {
    m->pk_bad++;
    return;
  }
  gint nb = nbytes;                    /* nb = paclen + 3, L = nb - 3 */
  gint L = nb - 3;

  /* CRC-16 over first nb-2 bytes, checked against big-endian trailer */
  guint crc_calc = drm_crc (pk, nb - 2, 16);
  guint crc_pk = ((guint)pk[nb - 2] << 8) | pk[nb - 1];
  if (crc_calc != crc_pk) {
    m->pk_bad++;
    m->duok = 0;
    return;
  }
  m->pk_ok++;

  guint first = (pk[0] >> 7) & 1;
  guint last  = (pk[0] >> 6) & 1;
  guint ppi   = (pk[0] >> 3) & 1;

  const guint8 *d = pk + 1;
  gint n = L;
  if (ppi) {
    n = pk[1];
    d = pk + 2;
    if (n > L - 1)
      n = L - 1;
  }

  if (first) {
    m->dulen = 0;
    m->duok = 1;
    if (!m->duok)
      return;
  }

  if (m->dulen + n <= (gint)sizeof m->du) {
    memcpy (m->du + m->dulen, d, (gsize)n);
    m->dulen += n;
  } else {
    m->duok = 0;
    return;
  }

  if (last) {
    if (m->duok)
      handle_dg (m, m->du, m->dulen);
    m->duok = 0;
  }
}
