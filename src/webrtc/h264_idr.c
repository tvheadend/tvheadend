/*
 *  tvheadend, H.264 non-IDR I picture to IDR rewriter
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * See h264_idr.h. References: ITU-T H.264 7.3.2.1.1 (SPS), 7.3.2.2 (PPS),
 * 7.3.3 (slice header), 7.3.3.3 (dec_ref_pic_marking), 7.3.4 (slice data).
 *
 * Unsupported (AU is passed through, H264_IDR_ERROR): slice groups, field
 * pictures (PAFF), data partitioning, SVC/MVC NAL units, SP slices.
 */

#include <stdlib.h>
#include <string.h>
#include "h264_idr.h"

#define MAX_NALS 256

/* parameter sets ----------------------------------------------------- */

typedef struct {
  int valid;
  int log2_max_fn;        /* log2_max_frame_num */
  int poc_type;
  int log2_max_lsb;       /* log2_max_pic_order_cnt_lsb */
  int delta_always_zero;
  int frame_mbs_only;
  int separate_planes;
  int gaps;               /* gaps_in_frame_num_value_allowed_flag */
  size_t gaps_pos;        /* its bit position in the RBSP */
} sps_t;

typedef struct {
  int valid;
  unsigned sps_id;
  int cabac;
  int bottom_poc;         /* bottom_field_pic_order_in_frame_present_flag */
  int slice_groups;       /* unsupported if set */
  int redundant;
  int deblock_ctl;
} pps_t;

struct h264_idr {
  sps_t sps[32];
  pps_t pps[256];

  int active;             /* rewriting pictures after a conversion */
  int leading;            /* still dropping leading pictures */
  unsigned fn_offset;     /* frame_num offset */
  unsigned poc_offset;    /* pic_order_cnt_lsb offset */
  unsigned idr_pic_id;

  unsigned n_converted, n_dropped, n_failed;
};

/* bit reader --------------------------------------------------------- */

typedef struct {
  const uint8_t *d;
  size_t nbits;
  size_t pos;
  int err;
} br_t;

static unsigned
br_bit(br_t *b)
{
  unsigned v;
  if (b->pos >= b->nbits) {
    b->err = 1;
    return 0;
  }
  v = (b->d[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
  b->pos++;
  return v;
}

static uint32_t
br_bits(br_t *b, int n)
{
  uint32_t v = 0;
  while (n-- > 0)
    v = (v << 1) | br_bit(b);
  return v;
}

static uint32_t
br_ue(br_t *b)
{
  int z = 0;
  while (!br_bit(b)) {
    if (b->err || ++z > 31) {
      b->err = 1;
      return 0;
    }
  }
  if (z == 0)
    return 0;
  return ((uint32_t)1 << z) - 1 + br_bits(b, z);
}

static int32_t
br_se(br_t *b)
{
  uint32_t k = br_ue(b);
  return (k & 1) ? (int32_t)((k + 1) >> 1) : -(int32_t)(k >> 1);
}

/* bit writer --------------------------------------------------------- */

typedef struct {
  uint8_t *d;
  size_t cap;       /* bytes */
  size_t pos;       /* bits */
  int err;
} bw_t;

static void
bw_bit(bw_t *w, unsigned v)
{
  if ((w->pos >> 3) >= w->cap) {
    w->err = 1;
    return;
  }
  if ((w->pos & 7) == 0)
    w->d[w->pos >> 3] = 0;
  if (v)
    w->d[w->pos >> 3] |= 0x80 >> (w->pos & 7);
  w->pos++;
}

static void
bw_bits(bw_t *w, int n, uint32_t v)
{
  while (n-- > 0)
    bw_bit(w, (v >> n) & 1);
}

static void
bw_ue(bw_t *w, uint32_t v)
{
  uint64_t x = (uint64_t)v + 1;
  int n = 0;
  while ((x >> (n + 1)) != 0)
    n++;
  bw_bits(w, n, 0);
  bw_bit(w, 1);
  bw_bits(w, n, (uint32_t)(x & (((uint64_t)1 << n) - 1)));
}

static void
bw_copy(bw_t *w, const uint8_t *src, size_t from, size_t to)
{
  for (; from < to; ) {
    if ((w->pos & 7) == 0 && (from & 7) == 0 && to - from >= 8) {
      size_t n = (to - from) >> 3;
      if ((w->pos >> 3) + n > w->cap) {
        w->err = 1;
        return;
      }
      memcpy(w->d + (w->pos >> 3), src + (from >> 3), n);
      w->pos += n << 3;
      from += n << 3;
    } else {
      bw_bit(w, (src[from >> 3] >> (7 - (from & 7))) & 1);
      from++;
    }
  }
}

/* sets bits [pos, pos+n) of an existing buffer */
static void
put_bits_at(uint8_t *d, size_t pos, int n, uint32_t v)
{
  int i;
  for (i = 0; i < n; i++, pos++) {
    unsigned bit = (v >> (n - 1 - i)) & 1;
    uint8_t m = 0x80 >> (pos & 7);
    if (bit)
      d[pos >> 3] |= m;
    else
      d[pos >> 3] &= ~m;
  }
}

/* emulation prevention ----------------------------------------------- */

static size_t
unescape(uint8_t *dst, const uint8_t *src, size_t n)
{
  size_t i, o = 0;
  int zeros = 0;

  for (i = 0; i < n; i++) {
    if (zeros >= 2 && src[i] == 3) {
      zeros = 0;
      continue;
    }
    dst[o++] = src[i];
    zeros = src[i] == 0 ? zeros + 1 : 0;
  }
  return o;
}

/* dst needs n + n/2 + 2 bytes */
static size_t
escape(uint8_t *dst, const uint8_t *src, size_t n)
{
  size_t i, o = 0;
  int zeros = 0;

  for (i = 0; i < n; i++) {
    if (zeros >= 2 && src[i] <= 3) {
      dst[o++] = 3;
      zeros = 0;
    }
    dst[o++] = src[i];
    zeros = src[i] == 0 ? zeros + 1 : 0;
  }
  if (n && src[n - 1] == 0)
    dst[o++] = 3;
  return o;
}

/* parameter set parsing ---------------------------------------------- */

static void
skip_scaling_list(br_t *b, int size)
{
  int j, last = 8, next = 8;

  for (j = 0; j < size && !b->err; j++) {
    if (next != 0) {
      int delta = br_se(b);
      next = (last + delta + 256) & 255;
    }
    if (next != 0)
      last = next;
  }
}

/* p: RBSP after the NAL header byte */
/* returns the sps_id, or -1 */
static int
parse_sps(const uint8_t *p, size_t n, sps_t *out)
{
  br_t b = { p, n * 8, 0, 0 };
  sps_t s;
  unsigned profile, id, chroma = 1;
  int i;

  memset(&s, 0, sizeof(s));
  profile = br_bits(&b, 8);
  br_bits(&b, 16);                 /* constraint flags, level_idc */
  id = br_ue(&b);
  if (b.err || id > 31)
    return -1;
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
      profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
      profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
      profile == 135) {
    chroma = br_ue(&b);
    if (chroma == 3)
      s.separate_planes = br_bit(&b);
    br_ue(&b);                     /* bit_depth_luma_minus8 */
    br_ue(&b);                     /* bit_depth_chroma_minus8 */
    br_bit(&b);                    /* qpprime_y_zero_transform_bypass_flag */
    if (br_bit(&b)) {              /* seq_scaling_matrix_present_flag */
      for (i = 0; i < (chroma != 3 ? 8 : 12) && !b.err; i++)
        if (br_bit(&b))
          skip_scaling_list(&b, i < 6 ? 16 : 64);
    }
  }
  s.log2_max_fn = br_ue(&b) + 4;
  s.poc_type = br_ue(&b);
  if (s.poc_type == 0) {
    s.log2_max_lsb = br_ue(&b) + 4;
  } else if (s.poc_type == 1) {
    unsigned cnt;
    s.delta_always_zero = br_bit(&b);
    br_se(&b);
    br_se(&b);
    cnt = br_ue(&b);
    if (cnt > 255)
      return -1;
    while (cnt-- && !b.err)
      br_se(&b);
  }
  br_ue(&b);                       /* max_num_ref_frames */
  s.gaps_pos = b.pos;
  s.gaps = br_bit(&b);             /* gaps_in_frame_num_value_allowed_flag */
  br_ue(&b);                       /* pic_width_in_mbs_minus1 */
  br_ue(&b);                       /* pic_height_in_map_units_minus1 */
  s.frame_mbs_only = br_bit(&b);
  if (b.err || s.log2_max_fn > 16 || s.poc_type > 2 || s.log2_max_lsb > 16)
    return -1;
  s.valid = 1;
  *out = s;
  return (int)id;
}

static void
parse_pps(h264_idr_t *st, const uint8_t *p, size_t n)
{
  br_t b = { p, n * 8, 0, 0 };
  pps_t s;
  unsigned id;

  memset(&s, 0, sizeof(s));
  id = br_ue(&b);
  s.sps_id = br_ue(&b);
  s.cabac = br_bit(&b);
  s.bottom_poc = br_bit(&b);
  s.slice_groups = br_ue(&b) != 0;
  if (b.err || id > 255 || s.sps_id > 31)
    return;
  if (!s.slice_groups) {
    br_ue(&b);                     /* num_ref_idx_l0_default_active_minus1 */
    br_ue(&b);                     /* num_ref_idx_l1_default_active_minus1 */
    br_bit(&b);                    /* weighted_pred_flag */
    br_bits(&b, 2);                /* weighted_bipred_idc */
    br_se(&b);                     /* pic_init_qp_minus26 */
    br_se(&b);                     /* pic_init_qs_minus26 */
    br_se(&b);                     /* chroma_qp_index_offset */
    s.deblock_ctl = br_bit(&b);
    br_bit(&b);                    /* constrained_intra_pred_flag */
    s.redundant = br_bit(&b);
    if (b.err)
      return;
  }
  s.valid = 1;
  st->pps[id] = s;
}

/* NAL unit splitting ------------------------------------------------- */

typedef struct {
  size_t pay;       /* first byte after the start code (the NAL header) */
  size_t end;       /* end of the NAL (trailing zeros stripped) */
} nal_t;

static int
split_nals(const uint8_t *d, size_t len, nal_t *nals)
{
  size_t i = 0, n = 0;

  while (i + 3 <= len) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      if (n >= MAX_NALS)
        return -1;
      nals[n].pay = i + 3;
      nals[n].end = len;
      if (n)
        nals[n - 1].end = i;
      n++;
      i += 3;
    } else {
      i++;
    }
  }
  for (i = 0; i < n; i++)
    while (nals[i].end > nals[i].pay + 1 && d[nals[i].end - 1] == 0)
      nals[i].end--;
  return (int)n;
}

/* slice header ------------------------------------------------------- */

typedef struct {
  int ref_idc, nal_type;
  unsigned slice_type, frame_num;
  size_t p_fn;  int n_fn;
  size_t p_idr;                 /* where idr_pic_id gets inserted */
  size_t p_poc; int n_poc;      /* pic_order_cnt_lsb (poc type 0) */
  unsigned poc_lsb;
  size_t p_mark;                /* end of redundant_pic_cnt */
  size_t p_mark_end;
  size_t p_data;                /* start of slice_data() */
  const sps_t *sps;
  const pps_t *pps;
} slice_t;

/* the part common to all slice types: up to redundant_pic_cnt */
static int
parse_slice_head(h264_idr_t *st, const uint8_t *rbsp, size_t n, int nal_hdr,
                 br_t *b, slice_t *s)
{
  unsigned pps_id;

  memset(s, 0, sizeof(*s));
  s->ref_idc = (nal_hdr >> 5) & 3;
  s->nal_type = nal_hdr & 31;
  b->d = rbsp;
  b->nbits = n * 8;
  b->pos = 0;
  b->err = 0;

  br_ue(b);                              /* first_mb_in_slice */
  s->slice_type = br_ue(b);
  pps_id = br_ue(b);
  if (b->err || s->slice_type > 9 || pps_id > 255)
    return -1;
  s->pps = &st->pps[pps_id];
  if (!s->pps->valid || s->pps->slice_groups)
    return -1;
  s->sps = &st->sps[s->pps->sps_id];
  if (!s->sps->valid)
    return -1;
  if (s->sps->separate_planes)
    br_bits(b, 2);                       /* colour_plane_id */
  s->n_fn = s->sps->log2_max_fn;
  s->p_fn = b->pos;
  s->frame_num = br_bits(b, s->n_fn);
  if (!s->sps->frame_mbs_only) {
    if (br_bit(b))                       /* field_pic_flag */
      return -1;                         /* PAFF not supported */
  }
  s->p_idr = b->pos;
  if (s->nal_type == 5)
    br_ue(b);                            /* idr_pic_id */
  if (s->sps->poc_type == 0) {
    s->n_poc = s->sps->log2_max_lsb;
    s->p_poc = b->pos;
    s->poc_lsb = br_bits(b, s->n_poc);
    if (s->pps->bottom_poc)
      br_se(b);                          /* delta_pic_order_cnt_bottom */
  } else if (s->sps->poc_type == 1 && !s->sps->delta_always_zero) {
    br_se(b);                            /* delta_pic_order_cnt[0] */
    if (s->pps->bottom_poc)
      br_se(b);                          /* delta_pic_order_cnt[1] */
  }
  if (s->pps->redundant)
    br_ue(b);
  s->p_mark = b->pos;
  return b->err ? -1 : 0;
}

static int
slice_is_i(const slice_t *s)
{
  return s->slice_type % 5 == 2 || s->slice_type % 5 == 4;
}

/* I/SI slices: the rest of the header up to slice_data() */
static int
parse_slice_tail(br_t *b, slice_t *s)
{
  if (s->nal_type == 5)
    return -1;
  if (s->ref_idc) {
    /* dec_ref_pic_marking, non-IDR form */
    if (br_bit(b)) {
      unsigned op, cnt = 0;
      for (;;) {
        op = br_ue(b);
        if (b->err || ++cnt > 100)
          return -1;
        if (op == 0)
          break;
        if (op == 3) {
          br_ue(b);
          br_ue(b);
        } else if (op >= 1 && op <= 6 && op != 5) {
          br_ue(b);
        } else if (op != 5) {
          return -1;
        }
      }
    }
  }
  s->p_mark_end = b->pos;
  /* no cabac_init_idc for I/SI */
  br_se(b);                              /* slice_qp_delta */
  if (s->slice_type % 5 == 4)
    br_se(b);                            /* slice_qs_delta (SI) */
  if (s->pps->deblock_ctl) {
    if (br_ue(b) != 1) {                 /* disable_deblocking_filter_idc */
      br_se(b);
      br_se(b);
    }
  }
  s->p_data = b->pos;
  return b->err ? -1 : 0;
}

/* rewriting ---------------------------------------------------------- */

/*
 * Builds the escaped NAL (header + payload) in a new buffer.
 * mode 0: set frame_num/POC lsb in place; mode 1: convert to IDR.
 */
static uint8_t *
rewrite_slice(const uint8_t *nal, size_t nlen, const slice_t *s,
              const uint8_t *rbsp, size_t rlen, int mode,
              unsigned new_fn, unsigned new_lsb, unsigned idr_id,
              size_t *outlen)
{
  uint8_t *tmp, *res;
  size_t n;
  uint8_t hdr = nal[0];

  (void)nlen;
  if (mode == 0) {
    tmp = malloc(rlen + 1);
    if (!tmp)
      return NULL;
    memcpy(tmp, rbsp, rlen);
    put_bits_at(tmp, s->p_fn, s->n_fn, new_fn);
    if (s->n_poc)
      put_bits_at(tmp, s->p_poc, s->n_poc, new_lsb);
    n = rlen;
  } else {
    bw_t w;
    size_t stop = 0, i;

    tmp = malloc(rlen + 16);
    if (!tmp)
      return NULL;
    w.d = tmp;
    w.cap = rlen + 16;
    w.pos = 0;
    w.err = 0;

    bw_copy(&w, rbsp, 0, s->p_fn);
    bw_bits(&w, s->n_fn, 0);                         /* frame_num */
    bw_copy(&w, rbsp, s->p_fn + s->n_fn, s->p_idr);
    bw_ue(&w, idr_id);                               /* idr_pic_id */
    if (s->n_poc) {
      bw_copy(&w, rbsp, s->p_idr, s->p_poc);
      bw_bits(&w, s->n_poc, new_lsb);
      bw_copy(&w, rbsp, s->p_poc + s->n_poc, s->p_mark);
    } else {
      bw_copy(&w, rbsp, s->p_idr, s->p_mark);
    }
    bw_bit(&w, 0);                                   /* no_output_of_prior_pics */
    bw_bit(&w, 0);                                   /* long_term_reference_flag */
    bw_copy(&w, rbsp, s->p_mark_end, s->p_data);
    if (s->pps->cabac) {
      while (w.pos & 7)
        bw_bit(&w, 1);                               /* cabac_alignment_one_bit */
      i = (s->p_data + 7) >> 3;
      if (i > rlen) {
        free(tmp);
        return NULL;
      }
      if ((w.pos >> 3) + (rlen - i) > w.cap) {
        free(tmp);
        return NULL;
      }
      memcpy(w.d + (w.pos >> 3), rbsp + i, rlen - i);
      w.pos += (rlen - i) << 3;
    } else {
      /* CAVLC: copy up to the rbsp_stop_one_bit, then terminate */
      for (i = rlen; i > 0 && rbsp[i - 1] == 0; i--)
        ;
      if (i == 0) {
        free(tmp);
        return NULL;
      }
      for (stop = i * 8 - 1; !((rbsp[stop >> 3] >> (7 - (stop & 7))) & 1); stop--)
        ;
      if (stop < s->p_data) {
        free(tmp);
        return NULL;
      }
      bw_copy(&w, rbsp, s->p_data, stop);
      bw_bit(&w, 1);
      while (w.pos & 7)
        bw_bit(&w, 0);
    }
    if (w.err) {
      free(tmp);
      return NULL;
    }
    n = w.pos >> 3;
  }
  res = malloc(1 + n + n / 2 + 4);
  if (res) {
    if (mode == 1)
      hdr = (hdr & 0xe0) | 5;
    res[0] = hdr;
    *outlen = 1 + escape(res + 1, tmp, n);
  }
  free(tmp);
  return res;
}

/* public API --------------------------------------------------------- */

h264_idr_t *
h264_idr_create(void)
{
  return calloc(1, sizeof(h264_idr_t));
}

void
h264_idr_destroy(h264_idr_t *st)
{
  free(st);
}

void
h264_idr_reset(h264_idr_t *st)
{
  st->active = st->leading = 0;
  st->fn_offset = st->poc_offset = 0;
}

static void
scan_params(h264_idr_t *st, const uint8_t *d, const nal_t *nals, int n)
{
  int i;

  for (i = 0; i < n; i++) {
    int type = d[nals[i].pay] & 31;
    size_t len = nals[i].end - nals[i].pay - 1;
    uint8_t *rbsp;

    if ((type != 7 && type != 8) || len == 0)
      continue;
    rbsp = malloc(len);
    if (!rbsp)
      continue;
    len = unescape(rbsp, d + nals[i].pay + 1, len);
    if (type == 7) {
      sps_t sp;
      int id = parse_sps(rbsp, len, &sp);
      if (id >= 0)
        st->sps[id] = sp;
    } else
      parse_pps(st, rbsp, len);
    free(rbsp);
  }
}

void
h264_idr_headers(h264_idr_t *st, const uint8_t *data, size_t len)
{
  nal_t nals[MAX_NALS];
  int n = split_nals(data, len, nals);

  if (n > 0)
    scan_params(st, data, nals, n);
}

unsigned h264_idr_converted(const h264_idr_t *st) { return st->n_converted; }
unsigned h264_idr_dropped(const h264_idr_t *st) { return st->n_dropped; }
unsigned h264_idr_failed(const h264_idr_t *st) { return st->n_failed; }
int h264_idr_active(const h264_idr_t *st) { return st->active; }

int
h264_au_slice_type(const uint8_t *in, size_t len)
{
  nal_t nals[MAX_NALS];
  uint8_t rbsp[32];
  br_t b;
  size_t pl;
  unsigned st;
  int n, i, type;

  n = split_nals(in, len, nals);
  for (i = 0; i < n; i++) {
    type = in[nals[i].pay] & 31;
    if (type != 1 && type != 5)
      continue;
    pl = nals[i].end - nals[i].pay - 1;
    if (pl > 24)
      pl = 24;
    b.d = rbsp;
    b.nbits = unescape(rbsp, in + nals[i].pay + 1, pl) * 8;
    b.pos = 0;
    b.err = 0;
    br_ue(&b);                              /* first_mb_in_slice */
    st = br_ue(&b);
    if (b.err || st > 9)
      return -1;
    return (int)(st % 5);
  }
  return -1;
}

typedef struct {
  uint8_t *nal;     /* replacement (header + escaped payload) or NULL */
  size_t len;
} repl_t;

int
h264_idr_process(h264_idr_t *st, const uint8_t *in, size_t len, int want_key,
                 uint8_t **out, size_t *outlen)
{
  nal_t nals[MAX_NALS];
  repl_t repl[MAX_NALS];
  int sl[MAX_NALS], ns = 0;                 /* slice NAL indices */
  slice_t sh[MAX_NALS];
  uint8_t *rb[MAX_NALS];
  size_t rl[MAX_NALS];
  int n, i, ret = H264_IDR_NONE, real_idr = 0, all_i = 1, all_b = 1, fail = 0;
  int convert = 0;
  unsigned idr_id = 0, new_fn, new_lsb;

  *out = NULL;
  *outlen = 0;
  n = split_nals(in, len, nals);
  if (n < 0) {
    st->n_failed++;
    return H264_IDR_ERROR;
  }
  if (n == 0)
    return H264_IDR_NONE;
  scan_params(st, in, nals, n);

  for (i = 0; i < n; i++) {
    int type = in[nals[i].pay] & 31;
    if (type == 5)
      real_idr = 1;
    else if (type == 1)
      sl[ns++] = i;
    else if (type >= 2 && type <= 4)
      fail = 1;                               /* data partitioning */
  }
  if (real_idr) {
    st->active = st->leading = 0;
    st->fn_offset = st->poc_offset = 0;
    return H264_IDR_KEY_PASS;
  }
  if (ns == 0)
    return H264_IDR_NONE;
  if (!want_key && !st->active)
    return H264_IDR_NONE;                     /* nothing to do, nothing parsed */

  memset(repl, 0, sizeof(repl));
  memset(rb, 0, sizeof(rb));
  for (i = 0; i < ns && !fail; i++) {
    br_t b;
    size_t pl = nals[sl[i]].end - nals[sl[i]].pay - 1;
    const uint8_t *pay = in + nals[sl[i]].pay;

    rb[i] = malloc(pl + 1);
    if (!rb[i]) {
      fail = 1;
      break;
    }
    rl[i] = unescape(rb[i], pay + 1, pl);
    if (parse_slice_head(st, rb[i], rl[i], pay[0], &b, &sh[i]) < 0) {
      fail = 1;
      break;
    }
    if (slice_is_i(&sh[i])) {
      all_b = 0;
    } else {
      all_i = 0;
      if (sh[i].slice_type % 5 != 1)
        all_b = 0;
    }
    if (sh[i].slice_type % 5 == 3)
      fail = 1;                               /* SP */
    if (sh[i].frame_num != sh[0].frame_num)
      fail = 1;
  }

  if (!fail) {
    convert = want_key && all_i && sh[0].ref_idc != 0;
    if (convert) {
      for (i = 0; i < ns && !fail; i++) {
        br_t b;
        slice_t *s = &sh[i];
        if (parse_slice_head(st, rb[i], rl[i], in[nals[sl[i]].pay], &b, s) < 0 ||
            parse_slice_tail(&b, s) < 0)
          fail = 1;
      }
    }
  }

  if (!fail && convert) {
    unsigned lsb = sh[0].n_poc ? sh[0].poc_lsb : 0;
    idr_id = st->idr_pic_id++ & 0xffff;
    for (i = 0; i < ns && !fail; i++) {
      repl[sl[i]].nal = rewrite_slice(in + nals[sl[i]].pay,
                                      nals[sl[i]].end - nals[sl[i]].pay,
                                      &sh[i], rb[i], rl[i], 1, 0, 0, idr_id,
                                      &repl[sl[i]].len);
      if (!repl[sl[i]].nal)
        fail = 1;
    }
    if (!fail) {
      st->active = 1;
      st->leading = 1;
      st->fn_offset = sh[0].frame_num;
      st->poc_offset = lsb;
      st->n_converted++;
      ret = H264_IDR_CONVERTED;
    }
  } else if (!fail && st->active) {
    const slice_t *s = &sh[0];
    unsigned maxfn = 1u << s->n_fn;
    int drop = 0;

    if (st->leading) {
      if (s->sps->poc_type == 0) {
        unsigned maxl = 1u << s->sps->log2_max_lsb;
        unsigned d = (s->poc_lsb - st->poc_offset) & (maxl - 1);
        if (d >= maxl / 2)
          drop = 1;
        else
          st->leading = 0;
      } else if (all_b) {
        drop = 1;
      } else {
        st->leading = 0;
      }
    }
    if (drop) {
      /* dropped reference pictures leave a frame_num gap, see the SPS below */
      st->n_dropped++;
      ret = H264_IDR_DROP;
    } else {
      new_fn = (s->frame_num - st->fn_offset) & (maxfn - 1);
      for (i = 0; i < ns && !fail; i++) {
        if (sh[i].n_poc) {
          unsigned maxl = 1u << sh[i].sps->log2_max_lsb;
          new_lsb = (sh[i].poc_lsb - st->poc_offset) & (maxl - 1);
        } else {
          new_lsb = 0;
        }
        if (new_fn == sh[i].frame_num &&
            (!sh[i].n_poc || new_lsb == sh[i].poc_lsb))
          continue;
        repl[sl[i]].nal = rewrite_slice(in + nals[sl[i]].pay,
                                        nals[sl[i]].end - nals[sl[i]].pay,
                                        &sh[i], rb[i], rl[i], 0, new_fn,
                                        new_lsb, 0, &repl[sl[i]].len);
        if (!repl[sl[i]].nal)
          fail = 1;
        else
          ret = H264_IDR_MODIFIED;
      }
    }
  } else if (!fail) {
    ret = H264_IDR_NONE;
  }

  if (fail) {
    st->n_failed++;
    st->active = st->leading = 0;
    ret = H264_IDR_ERROR;
  }

  /*
   * The frame_num gaps left by the dropped leading reference pictures need
   * gaps_in_frame_num_value_allowed_flag; the decoder then inserts
   * "non-existing" frames which the original MMCO/reordering commands can
   * still refer to.
   */
  if (st->active && ret != H264_IDR_DROP && ret != H264_IDR_ERROR) {
    for (i = 0; i < n; i++) {
      size_t pl;
      uint8_t *r, *e;
      sps_t sp;
      int id;

      if ((in[nals[i].pay] & 31) != 7 || nals[i].end - nals[i].pay < 2)
        continue;
      pl = nals[i].end - nals[i].pay - 1;
      r = malloc(pl + 1);
      if (!r)
        continue;
      pl = unescape(r, in + nals[i].pay + 1, pl);
      id = parse_sps(r, pl, &sp);
      if (id >= 0 && !sp.gaps) {
        put_bits_at(r, sp.gaps_pos, 1, 1);
        e = malloc(2 + pl + pl / 2 + 2);
        if (e) {
          e[0] = in[nals[i].pay];
          repl[i].len = 1 + escape(e + 1, r, pl);
          repl[i].nal = e;
          if (ret == H264_IDR_NONE)
            ret = H264_IDR_MODIFIED;
        }
      }
      free(r);
    }
  }

  if (ret == H264_IDR_CONVERTED || ret == H264_IDR_MODIFIED) {
    size_t total = len + 16, o = 0, prev = 0;
    uint8_t *res;

    for (i = 0; i < n; i++)
      if (repl[i].nal)
        total += repl[i].len;
    res = malloc(total);
    if (!res) {
      ret = H264_IDR_ERROR;
      st->n_failed++;
      st->active = st->leading = 0;
    } else {
      for (i = 0; i < n; i++) {
        if (repl[i].nal) {
          memcpy(res + o, in + prev, nals[i].pay - prev);
          o += nals[i].pay - prev;
          memcpy(res + o, repl[i].nal, repl[i].len);
          o += repl[i].len;
        } else {
          memcpy(res + o, in + prev, nals[i].end - prev);
          o += nals[i].end - prev;
        }
        prev = nals[i].end;
      }
      memcpy(res + o, in + prev, len - prev);
      o += len - prev;
      *out = res;
      *outlen = o;
    }
  } else if (ret == H264_IDR_NONE && st->active) {
    /* unchanged picture while rewriting (offsets happen to be zero) */
    ret = H264_IDR_NONE;
  }

  for (i = 0; i < n; i++)
    free(repl[i].nal);
  for (i = 0; i < ns; i++)
    free(rb[i]);
  return ret;
}
