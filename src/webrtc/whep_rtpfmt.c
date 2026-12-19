/*
 *  tvheadend, WHEP: RTP payload formats of MPEG-1/2 video (RFC 2250 3) and
 *  of MPEG-2 transport streams (RFC 2250 2)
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

#include "tvheadend.h"
#include "esstream.h"
#include "webrtc/whep_rtpfmt.h"

/* ------------------------------------------------------------------ */
/* MPV                                                                 */
/* ------------------------------------------------------------------ */

/* offset of the next start code (00 00 01) at or after p, -1 if none */
static ssize_t
mpv_next_sc(const uint8_t *d, size_t len, size_t p)
{
  while (p + 3 <= len) {
    if (d[p + 2] > 1) {
      p += 3;
    } else if (d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 1) {
      return p;
    } else {
      p++;
    }
  }
  return -1;
}

int
whep_mpv_packetize(const uint8_t *data, size_t len, size_t maxpl,
                   whep_rtp_fn fn, void *arg)
{
  size_t starts[2048], ns = 0, cur = 0, end, i;
  ssize_t p = 0;
  int tr = 0, pic = 0, mv = 0, r = 0;

  if (maxpl <= 4 || len < 4)
    return -1;
  /* start codes of the picture: headers and slices */
  while ((p = mpv_next_sc(data, len, p)) >= 0 && ns < ARRAY_SIZE(starts)) {
    if (p + 4 > (ssize_t)len)
      break;
    if (data[p + 3] == 0x00 && p + 6 <= (ssize_t)len && pic == 0) {
      tr = (data[p + 4] << 2) | (data[p + 5] >> 6);
      pic = (data[p + 5] >> 3) & 7;
      if ((pic == 2 || pic == 3) && p + 9 <= (ssize_t)len) {
        /* forward vector fields of P and B, backward ones of B */
        mv = ((data[p + 7] >> 2) & 1) << 3 | (((data[p + 7] & 3) << 1) | (data[p + 8] >> 7));
        if (pic == 3)
          mv |= ((data[p + 8] >> 6) & 1) << 7 | ((data[p + 8] >> 3) & 7) << 4;
      }
    }
    starts[ns++] = p;
    p += 3;
  }
  if (ns == 0 || pic == 0)
    return -1;
  if (starts[0] != 0) {
    /* garbage before the first start code: drop it */
    cur = starts[0];
  }
  while (cur < len) {
    uint8_t h[4], code = 0;
    size_t room = maxpl - 4;
    int seq, beg = 0, e_flag = 0, on_start = 0;

    for (i = 0; i < ns; i++)
      if (starts[i] == cur) {
        on_start = 1;
        code = data[cur + 3];
      }
    seq = on_start && code == 0xb3;
    beg = on_start && code >= 0x01 && code <= 0xaf;
    if (len - cur <= room) {
      end = len;
    } else {
      /* the last start code boundary in (cur, cur + room] */
      end = 0;
      for (i = 0; i < ns; i++)
        if (starts[i] > cur && starts[i] <= cur + room)
          end = starts[i];
      if (end == 0)
        end = cur + room;      /* a slice longer than the packet */
    }
    e_flag = end == len;
    for (i = 0; i < ns && !e_flag; i++)
      if (starts[i] == end)
        e_flag = 1;
    /* MBZ(5) T(1)=0 TR(10) | AN(1) N(1) S B E P(3) | FBV BFC(3) FFV FFC(3) */
    h[0] = (tr >> 8) & 3;
    h[1] = tr & 0xff;
    h[2] = (seq ? 0x20 : 0) | (beg ? 0x10 : 0) | (e_flag ? 0x08 : 0) | pic;
    h[3] = mv;
    r = fn(arg, end == len, h, 4, data + cur, end - cur);
    if (r < 0)
      return r;
    cur = end;
  }
  return r;
}

/* ------------------------------------------------------------------ */
/* MP2T                                                                */
/* ------------------------------------------------------------------ */

static void
ts_header(uint8_t *p, int pid, int pusi, int afc, uint8_t *cc)
{
  p[0] = 0x47;
  p[1] = (pusi ? 0x40 : 0) | ((pid >> 8) & 0x1f);
  p[2] = pid & 0xff;
  p[3] = (afc << 4) | (*cc & 15);
  if (afc & 1)
    *cc = (*cc + 1) & 15;
}

/* a section into one TS packet (pointer field 0, 0xff padding) */
static void
ts_section(uint8_t *p, int pid, uint8_t *cc, const uint8_t *sec, size_t slen)
{
  memset(p, 0xff, WHEP_TS_PACKET);
  ts_header(p, pid, 1, 1, cc);
  p[4] = 0;
  memcpy(p + 5, sec, slen);
}

/* the PMT section must fit one TS packet: 183 bytes with the pointer field */
#define WHEP_TS_PMT_FIXED  16     /* header, program info, CRC */

/* the bytes of a stream in the PMT: stream entry (5) and its descriptor */
static int
ts_pmt_size(const whep_ts_stream_t *s)
{
  if (s->sct == SCT_HBBTV)
    return 5 + 2 + 3;
  if (s->sct == SCT_DVBSUB)
    return 5 + 2 + 8;
  return 5 + 2 + 5 * s->ntt;
}

/* how many of the streams (in order) fit the PMT */
int
whep_ts_pmt_fit(const whep_tsmux_t *m)
{
  int i, used = WHEP_TS_PMT_FIXED;

  for (i = 0; i < m->n; i++) {
    used += ts_pmt_size(&m->s[i]);
    if (used > 183)
      break;
  }
  return i;
}

void
whep_ts_psi(whep_tsmux_t *m, uint8_t *out)
{
  uint8_t sec[183], *q;
  int i, dl;
  uint32_t crc;
  size_t n;

  /* PAT: program 1 -> PMT PID */
  q = sec;
  *q++ = 0x00;
  *q++ = 0xb0; *q++ = 13;           /* section_length: 5 + 4 + 4 */
  *q++ = 0x00; *q++ = 0x01;          /* transport_stream_id */
  *q++ = 0xc1 | ((m->version & 31) << 1);
  *q++ = 0; *q++ = 0;
  *q++ = 0x00; *q++ = 0x01;
  *q++ = 0xe0 | (WHEP_TS_PMT_PID >> 8); *q++ = WHEP_TS_PMT_PID & 0xff;
  crc = tvh_crc32(sec, q - sec, 0xffffffff);
  *q++ = crc >> 24; *q++ = crc >> 16; *q++ = crc >> 8; *q++ = crc;
  ts_section(out, 0, &m->cc_pat, sec, q - sec);

  /* PMT */
  q = sec;
  *q++ = 0x02;
  *q++ = 0xb0; *q++ = 0;            /* section_length below */
  *q++ = 0x00; *q++ = 0x01;          /* program_number */
  *q++ = 0xc1 | ((m->version & 31) << 1);
  *q++ = 0; *q++ = 0;
  *q++ = 0xe0 | (WHEP_TS_PCR_PID >> 8); *q++ = WHEP_TS_PCR_PID & 0xff;
  *q++ = 0xf0; *q++ = 0;             /* program_info_length 0 */
  for (i = 0; i < m->n; i++) {
    const whep_ts_stream_t *s = &m->s[i];
    uint8_t *d;

    /* streams which do not fit are left out (the list of the session is cut to the same number) */
    if (q - sec + ts_pmt_size(s) + 4 > (ptrdiff_t)sizeof(sec))
      break;
    *q++ = s->sct == SCT_HBBTV ? 0x05 : 0x06;   /* private sections (AIT) / PES private data */
    *q++ = 0xe0 | (s->pid >> 8); *q++ = s->pid & 0xff;
    d = q;
    *q++ = 0xf0; *q++ = 0;           /* ES_info_length below */
    if (s->sct == SCT_HBBTV) {
      /* application_signalling_descriptor (ETSI TS 102 809 5.3.4.2): application_type, AIT_version_number */
      *q++ = 0x6f; *q++ = 3;
      *q++ = 0x80 | (s->ait_type >> 8); *q++ = s->ait_type & 0xff;
      *q++ = 0xe0 | (s->ait_ver & 31);
    } else if (s->sct == SCT_DVBSUB) {
      *q++ = 0x59; *q++ = 8;         /* subtitling_descriptor (EN 300 468) */
      memcpy(q, s->lang[0] ? s->lang : "und", 3); q += 3;
      *q++ = s->stype ? s->stype : 0x10;
      *q++ = s->comp_id >> 8; *q++ = s->comp_id & 0xff;
      *q++ = s->anc_id >> 8; *q++ = s->anc_id & 0xff;
    } else {
      int k;

      *q++ = 0x56; *q++ = 5 * s->ntt; /* teletext_descriptor (EN 300 468) */
      for (k = 0; k < s->ntt; k++) {
        int mag = (s->tt[k].page / 100) & 7, pg = s->tt[k].page % 100;

        memcpy(q, s->tt[k].lang[0] ? s->tt[k].lang : "und", 3); q += 3;
        *q++ = (s->tt[k].type << 3) | mag;
        *q++ = ((pg / 10) << 4) | (pg % 10);
      }
    }
    dl = q - d - 2;
    d[0] = 0xf0 | (dl >> 8);
    d[1] = dl & 0xff;
  }
  n = q - sec + 4 - 3;
  sec[1] = 0xb0 | (n >> 8);
  sec[2] = n & 0xff;
  crc = tvh_crc32(sec, q - sec, 0xffffffff);
  *q++ = crc >> 24; *q++ = crc >> 16; *q++ = crc >> 8; *q++ = crc;
  ts_section(out + WHEP_TS_PACKET, WHEP_TS_PMT_PID, &m->cc_pmt, sec, q - sec);
}

void
whep_ts_pcr(whep_tsmux_t *m, int64_t pcr27, uint8_t *out)
{
  int64_t base = (pcr27 / 300) & 0x1ffffffffLL, ext = pcr27 % 300;

  memset(out, 0xff, WHEP_TS_PACKET);
  out[0] = 0x47;
  out[1] = (WHEP_TS_PCR_PID >> 8) & 0x1f;
  out[2] = WHEP_TS_PCR_PID & 0xff;
  out[3] = 0x20 | (m->cc_pcr & 15);  /* adaptation field only: the CC does not advance */
  out[4] = 183;
  out[5] = 0x10;                     /* PCR flag */
  out[6] = base >> 25;
  out[7] = base >> 17;
  out[8] = base >> 9;
  out[9] = base >> 1;
  out[10] = ((base & 1) << 7) | 0x7e | ((ext >> 8) & 1);
  out[11] = ext & 0xff;
}

static void
pes_pts(uint8_t *p, int64_t pts)
{
  pts &= 0x1ffffffffLL;
  p[0] = 0x21 | ((pts >> 29) & 0x0e);
  p[1] = pts >> 22;
  p[2] = 0x01 | ((pts >> 14) & 0xfe);
  p[3] = pts >> 7;
  p[4] = 0x01 | ((pts << 1) & 0xfe);
}

size_t
whep_ts_pes(whep_ts_stream_t *s, int64_t pts, const uint8_t *data, size_t len,
            uint8_t *out, size_t outsize)
{
  size_t plen = len + 8, off = 0, w = 0, n;
  uint8_t pes[14];
  int first = 1;

  if (len > 65535 - 8 || outsize < ((len + 19) / 184 + 1) * WHEP_TS_PACKET)
    return 0;
  pes[0] = pes[1] = 0; pes[2] = 1; pes[3] = 0xbd;
  pes[4] = plen >> 8; pes[5] = plen & 0xff;
  pes[6] = 0x84;                       /* data alignment */
  pes[7] = 0x80;                       /* PTS only */
  pes[8] = 5;
  pes_pts(pes + 9, pts);
  /* the PES header and the data as one byte stream of 14 + len bytes */
  {
    size_t total = 14 + len, pos = 0;

    while (pos < total) {
      uint8_t *p = out + w;
      size_t room = 184, c;

      c = MIN(total - pos, room);
      if (c < room) {
        /* last packet: adaptation field stuffing */
        size_t stuff = room - c;

        ts_header(p, s->pid, first, 3, &s->cc);
        if (stuff == 1) {
          p[4] = 0;
        } else {
          p[4] = stuff - 1;
          p[5] = 0;
          memset(p + 6, 0xff, stuff - 2);
        }
        n = 4 + stuff;
      } else {
        ts_header(p, s->pid, first, 1, &s->cc);
        n = 4;
      }
      {
        size_t k;

        for (k = 0; k < c; k++, pos++)
          p[n + k] = pos < 14 ? pes[pos] : data[pos - 14];
      }
      w += WHEP_TS_PACKET;
      first = 0;
    }
  }
  (void)off;
  return w;
}

size_t
whep_ts_section(whep_ts_stream_t *s, const uint8_t *sec, size_t len, uint8_t *out, size_t outsize)
{
  size_t total = len + 1, pos = 0, w = 0, c;     /* pointer_field + section */
  uint8_t *p;

  if (len < 3 || len != (size_t)(3 + (((sec[1] & 0x0f) << 8) | sec[2])) ||
      outsize < ((len + 1) / 184 + 1) * WHEP_TS_PACKET)
    return 0;
  while (pos < total) {
    p = out + w;
    c = MIN(total - pos, 184);
    memset(p, 0xff, WHEP_TS_PACKET);
    ts_header(p, s->pid, pos == 0, 1, &s->cc);
    if (pos == 0) {
      p[4] = 0;                                 /* pointer_field */
      memcpy(p + 5, sec, c - 1);
      pos += c;
    } else {
      memcpy(p + 4, sec + pos - 1, c);
      pos += c;
    }
    w += WHEP_TS_PACKET;
  }
  return w;
}
