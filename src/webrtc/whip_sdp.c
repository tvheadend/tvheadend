/*
 *  tvheadend, WHIP: reduction of the publisher's SDP offer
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

/* Standalone on purpose (no tvheadend headers): it is unit tested, see
 * support/test/whip_sdp_test.c */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "webrtc/whip.h"

#define WHIP_MAX_LINES        4000
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

/* SDP ------------------------------------------------------------------ */

typedef struct {
  const char *p;
  size_t      n;
} whip_line_t;

static int
whip_line_is(const whip_line_t *l, const char *prefix)
{
  size_t pl = strlen(prefix);
  return l->n >= pl && strncmp(l->p, prefix, pl) == 0;
}

/* the payload type number following the prefix (a=rtpmap: ...), -1 none */
static int
whip_line_pt(const whip_line_t *l, size_t off)
{
  size_t i = off;
  int v = 0, any = 0;

  while (i < l->n && l->p[i] >= '0' && l->p[i] <= '9') {
    v = v * 10 + (l->p[i] - '0');
    i++;
    any = 1;
  }
  return any ? v : -1;
}

static int
whip_codec_match(const whip_line_t *l, const char *name)
{
  /* a=rtpmap:<pt> <name>/<rate> */
  size_t i = 9, nl = strlen(name);

  while (i < l->n && l->p[i] != ' ')
    i++;
  i++;
  return i + nl < l->n && strncasecmp(l->p + i, name, nl) == 0 && l->p[i + nl] == '/';
}

/* is pt in the format list of the m= line (m=<media> <port> <proto> <fmt> ...)? */
static int
whip_mline_has_pt(const whip_line_t *l, int pt)
{
  size_t i = 0;
  int sp = 0;

  while (i < l->n && sp < 3) {
    if (l->p[i] == ' ')
      sp++;
    i++;
  }
  while (i < l->n) {
    int v = 0, digits = 1;
    size_t k = i;

    for (; k < l->n && l->p[k] != ' '; k++) {
      if (l->p[k] < '0' || l->p[k] > '9' || v > 1000)
        digits = 0;
      else
        v = v * 10 + (l->p[k] - '0');
    }
    if (k > i && digits && v == pt)
      return 1;
    i = k + 1;
  }
  return 0;
}

/* does the section (lines first..last) have an a=rtpmap for pt? */
static int
whip_has_rtpmap(const whip_line_t *ln, int first, int last, int pt)
{
  int i;

  for (i = first + 1; i <= last; i++)
    if (whip_line_is(&ln[i], "a=rtpmap:") && whip_line_pt(&ln[i], 9) == pt)
      return 1;
  return 0;
}

/* the port of the m= line (m=<media> <port> ...) is 0 */
static int
whip_mline_port0(const whip_line_t *l)
{
  size_t i = 0;

  while (i < l->n && l->p[i] != ' ')
    i++;
  return i + 2 <= l->n && l->p[i + 1] == '0' &&
         (i + 2 == l->n || l->p[i + 2] == ' ' || l->p[i + 2] == '/');
}

/*
 * the publisher sends in this section: not a=inactive / a=recvonly (sdir: the
 * session level default), and not disabled (port 0 without a=bundle-only).
 */
static int
whip_sec_sends(const whip_line_t *ln, int first, int last, int sdir)
{
  int i, send = sdir, bonly = 0;

  for (i = first + 1; i <= last; i++) {
    if (whip_line_is(&ln[i], "a=inactive") || whip_line_is(&ln[i], "a=recvonly"))
      send = 0;
    else if (whip_line_is(&ln[i], "a=sendonly") || whip_line_is(&ln[i], "a=sendrecv"))
      send = 1;
    else if (whip_line_is(&ln[i], "a=bundle-only"))
      bonly = 1;
  }
  if (whip_mline_port0(&ln[first]) && !bonly)
    send = 0;
  return send;
}

/* the a=mid of the section (lines first..last) into mid, empty if it has none (or a too long one) */
static void
whip_sec_mid(const whip_line_t *ln, int first, int last, char *mid, size_t size)
{
  int i;

  mid[0] = '\0';
  for (i = first + 1; i <= last; i++)
    if (whip_line_is(&ln[i], "a=mid:") && ln[i].n - 6 < size) {
      memcpy(mid, ln[i].p + 6, ln[i].n - 6);
      mid[ln[i].n - 6] = '\0';
      return;
    }
}

/* the value of the parameter name of the a=fmtp line (<pt> a=b;c=d), *vl its length; NULL if none */
static const char *
whip_fmtp_param(const whip_line_t *l, const char *name, size_t *vl)
{
  size_t i = 7, s, nl = strlen(name);

  while (i < l->n && l->p[i] != ' ')
    i++;
  while (i < l->n) {
    while (i < l->n && (l->p[i] == ' ' || l->p[i] == ';'))
      i++;
    s = i;
    while (i < l->n && l->p[i] != ';')
      i++;
    if (i - s > nl && strncasecmp(l->p + s, name, nl) == 0 && l->p[s + nl] == '=') {
      *vl = i - s - nl - 1;
      while (*vl && l->p[s + nl + *vl] == ' ')
        (*vl)--;
      return l->p + s + nl + 1;
    }
  }
  return NULL;
}

static int
whip_b64(char c)
{
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;
  if (c == '/' || c == '_') return 63;
  return -1;
}

/*
 * The NAL units of a comma separated base64 list (RFC 6184 / RFC 7798 sprop-*) are appended
 * to info->vparam, each after a start code. A NAL unit which is not valid base64 or does not
 * fit is left out.
 */
static void
whip_vparam_add(whip_stream_info_t *info, const char *v, size_t vl)
{
  size_t i = 0, k, o, start;
  unsigned int acc;
  int bits, d;

  while (i < vl) {
    k = i;
    while (i < vl && v[i] != ',')
      i++;
    start = info->vparam_len;
    o = start + 4;
    acc = 0;
    bits = 0;
    for (; k < i; k++) {
      if (v[k] == '=')
        break;
      if ((d = whip_b64(v[k])) < 0) {
        o = 0;
        break;
      }
      acc = ((acc << 6) | (unsigned int)d) & 0xffffff;
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        if (o >= sizeof(info->vparam)) {
          o = 0;
          break;
        }
        info->vparam[o++] = (acc >> bits) & 0xff;
      }
    }
    if (o > start + 4) {
      info->vparam[start] = info->vparam[start + 1] = info->vparam[start + 2] = 0;
      info->vparam[start + 3] = 1;
      info->vparam_len = o;
    }
    i++;                              /* the comma */
  }
}

/*
 * The next NAL unit of an Annex B buffer from *pos on: its first byte in *st, its end (without
 * trailing zeros) in *en; 0 at the end of the buffer.
 */
static int
whip_nal_next(const uint8_t *d, size_t n, size_t *pos, size_t *st, size_t *en)
{
  size_t i = *pos, e;

  for (;;) {
    while (i + 3 <= n && (d[i] || d[i + 1] || d[i + 2] != 1))
      i++;
    if (i + 3 > n) {
      *pos = n;
      return 0;
    }
    *st = i + 3;
    for (e = *st; e + 3 <= n && (d[e] || d[e + 1] || d[e + 2] != 1); e++)
      ;
    if (e + 3 > n)
      e = n;
    i = e;
    while (e > *st && d[e - 1] == 0)   /* trailing zeros, the first byte of a 4 byte start code */
      e--;
    if (e > *st) {
      *en = e;
      *pos = i;
      return 1;
    }
  }
}

/* the bit of a parameter set NAL unit (see whip_vparam_types()), -1 for other ones */
static int
whip_vparam_index(int vcodec, uint8_t h)
{
  int t;

  if (vcodec == WHIP_V_H264) {
    t = h & 0x1f;
    return t == 7 || t == 8 ? t - 7 : -1;
  }
  t = (h >> 1) & 0x3f;
  return t >= 32 && t <= 34 ? t - 32 : -1;
}

unsigned
whip_vparam_types(int vcodec, const uint8_t *au, size_t n)
{
  size_t pos = 0, st, en;
  unsigned m = 0;
  int k;

  while (whip_nal_next(au, n, &pos, &st, &en))
    if ((k = whip_vparam_index(vcodec, au[st])) >= 0)
      m |= 1U << k;
  return m;
}

size_t
whip_vparam_merge(int vcodec, const uint8_t *cur, size_t curlen, const uint8_t *au, size_t n,
                  uint8_t *out, size_t cap)
{
  unsigned upd = whip_vparam_types(vcodec, au, n);
  size_t pos, st, en, len = 0, sn;
  const uint8_t *src;
  int k;

  for (k = 0; k < (vcodec == WHIP_V_H264 ? 2 : 3); k++) {
    src = (upd >> k) & 1 ? au : cur;
    sn = (upd >> k) & 1 ? n : curlen;
    pos = 0;
    while (whip_nal_next(src, sn, &pos, &st, &en)) {
      if (whip_vparam_index(vcodec, src[st]) != k)
        continue;
      if (en - st + 4 > cap - len)
        return 0;
      memcpy(out + len, "\0\0\0\1", 4);
      memcpy(out + len + 4, src + st, en - st);
      len += en - st + 4;
    }
  }
  return len;
}

/* the parameter sets of the a=fmtp of pt in the section (lines first..last) */
static void
whip_sec_vparams(const whip_line_t *ln, int first, int last, int pt, whip_stream_info_t *info)
{
  static const char *h264[] = { "sprop-parameter-sets", NULL };
  static const char *h265[] = { "sprop-vps", "sprop-sps", "sprop-pps", NULL };
  const char **names = info->vcodec == WHIP_V_H265 ? h265 : h264;
  const char *v;
  size_t vl;
  int i, n;

  info->vparam_len = 0;
  for (i = first + 1; i <= last; i++) {
    if (!whip_line_is(&ln[i], "a=fmtp:") || whip_line_pt(&ln[i], 7) != pt)
      continue;
    for (n = 0; names[n]; n++)
      if ((v = whip_fmtp_param(&ln[i], names[n], &vl)) != NULL)
        whip_vparam_add(info, v, vl);
    return;
  }
}

/*
 * Reduces every audio/video section to one payload type. Returns the new SDP
 * (malloc'd) or NULL with the reason in err.
 */
char *
whip_sdp_filter(const char *offer, whip_stream_info_t *info, char *mid0, size_t mid0size,
                char *err, size_t errsize)
{
  whip_line_t *ln;
  int nl = 0, i, j, sec = -1, nsec = 0, sdir = 1;
  struct { int first, last, kind, pt; const char *map; } secs[16] = { { 0 } };
  const char *p = offer, *e;
  char *out = NULL;
  size_t olen = 0, ocap;
  int drop_ssrc_group;

  ln = malloc(sizeof(*ln) * WHIP_MAX_LINES);
  if (ln == NULL)
    return NULL;
  while (*p) {
    if (nl >= WHIP_MAX_LINES) {
      snprintf(err, errsize, "offer too long");
      goto fail;
    }
    e = strchr(p, '\n');
    if (e == NULL)
      e = p + strlen(p);
    ln[nl].p = p;
    ln[nl].n = e - p;
    if (ln[nl].n && p[ln[nl].n - 1] == '\r')
      ln[nl].n--;
    if (ln[nl].n)
      nl++;
    p = *e ? e + 1 : e;
  }
  memset(info, 0, sizeof(*info));
  mid0[0] = '\0';
  secs[0].first = -1;

  for (i = 0; i < nl; i++) {
    if (whip_line_is(&ln[i], "m=")) {
      if (nsec >= 16) {
        snprintf(err, errsize, "too many media sections");
        goto fail;
      }
      sec = nsec++;
      secs[sec].first = i;
      secs[sec].kind = whip_line_is(&ln[i], "m=video ") ? 1 :
                       whip_line_is(&ln[i], "m=audio ") ? 2 : 0;
      secs[sec].pt = -1;
    }
    if (sec >= 0)
      secs[sec].last = i;
    else if (whip_line_is(&ln[i], "a=inactive") || whip_line_is(&ln[i], "a=recvonly"))
      sdir = 0;                       /* session level: the default of the sections */
  }

  /* the choice per section */
  for (j = 0; j < nsec; j++) {
    int best = -1, bestscore = 0, bestcodec = 0;

    if (secs[j].kind == 0)
      continue;
    /* static G.711 payload types need no a=rtpmap: the mapping is added to the answer */
    if (secs[j].kind == 2) {
      if (whip_mline_has_pt(&ln[secs[j].first], 0) && !whip_has_rtpmap(ln, secs[j].first, secs[j].last, 0)) {
        best = 0; bestscore = 5; bestcodec = WHIP_A_PCMU;
        secs[j].map = "a=rtpmap:0 PCMU/8000";
      } else if (whip_mline_has_pt(&ln[secs[j].first], 8) &&
                 !whip_has_rtpmap(ln, secs[j].first, secs[j].last, 8)) {
        best = 8; bestscore = 4; bestcodec = WHIP_A_PCMA;
        secs[j].map = "a=rtpmap:8 PCMA/8000";
      }
    }
    for (i = secs[j].first + 1; i <= secs[j].last; i++) {
      int pt, score = 0, codec = 0;

      if (!whip_line_is(&ln[i], "a=rtpmap:"))
        continue;
      pt = whip_line_pt(&ln[i], 9);
      if (pt < 0)
        continue;
      if (secs[j].kind == 1) {
        if (whip_codec_match(&ln[i], "H264")) {
          codec = WHIP_V_H264; score = 10;
          for (int k = secs[j].first + 1; k <= secs[j].last; k++)
            if (whip_line_is(&ln[k], "a=fmtp:") && whip_line_pt(&ln[k], 7) == pt) {
              char s[512];
              size_t sl = MIN(ln[k].n, sizeof(s) - 1);

              memcpy(s, ln[k].p, sl);
              s[sl] = '\0';
              if (strstr(s, "packetization-mode=1"))
                score += 5;
            }
        } else if (whip_codec_match(&ln[i], "H265")) {
          codec = WHIP_V_H265; score = 4;
        }
      } else {
        if (whip_codec_match(&ln[i], "opus")) {
          codec = WHIP_A_OPUS; score = 10;
        } else if (whip_codec_match(&ln[i], "PCMU")) {
          codec = WHIP_A_PCMU; score = 5;
        } else if (whip_codec_match(&ln[i], "PCMA")) {
          codec = WHIP_A_PCMA; score = 4;
        }
      }
      if (codec && score > bestscore) {
        bestscore = score;
        best = pt;
        bestcodec = codec;
        secs[j].map = NULL;
      }
    }
    /*
     * a section without media from the publisher (inactive, recvonly) is answered but not ingested,
     * as are further sending ones of the kind: the first one is, by its MID (whip_cb_track())
     */
    if (best >= 0 && whip_sec_sends(ln, secs[j].first, secs[j].last, sdir)) {
      if (secs[j].kind == 1 && info->vcodec == WHIP_V_NONE) {
        info->vcodec = bestcodec;
        whip_sec_mid(ln, secs[j].first, secs[j].last, info->vmid, sizeof(info->vmid));
        whip_sec_vparams(ln, secs[j].first, secs[j].last, best, info);
      } else if (secs[j].kind == 2 && info->acodec == WHIP_A_NONE) {
        info->acodec = bestcodec;
        whip_sec_mid(ln, secs[j].first, secs[j].last, info->amid, sizeof(info->amid));
      }
    }
    if (best < 0) {
      snprintf(err, errsize, "no supported %s codec (H.264/H.265 and Opus/PCMU/PCMA are)",
               secs[j].kind == 1 ? "video" : "audio");
      goto fail;
    }
    secs[j].pt = best;
  }
  if (info->vcodec == WHIP_V_NONE && info->acodec == WHIP_A_NONE) {
    snprintf(err, errsize, "no audio or video in the offer");
    goto fail;
  }
  info->arate = info->acodec == WHIP_A_OPUS ? 48000 : 8000;
  info->achannels = info->acodec == WHIP_A_OPUS ? 2 : 1;

  /* output */
  /*
   * Every kept line is written as <text>CRLF. A line of the offer is at
   * least its text plus a terminator, except the last one: text + 2 is at
   * most (offer bytes of the line) + 2 for each of the nl lines. The m=
   * rewrite can add up to 11 digits to a line with fewer than three blanks.
   * A section may get an a=rtpmap line of a static payload type (< 24
   * bytes). ocap is the exact upper bound; each write is checked against it
   * anyway.
   */
  ocap = strlen(offer) + (size_t)nl * (2 + 12) + 64 + (size_t)nsec * 24;
  out = malloc(ocap);
  if (out == NULL) {
    snprintf(err, errsize, "out of memory");
    goto fail;
  }
  sec = -1;
  for (i = 0; i < nl; i++) {
    int skip = 0, mline = 0;

    if (whip_line_is(&ln[i], "m=") && sec + 1 < nsec)    /* always: the same m= lines as above */
      sec++;
    if (sec >= 0 && secs[sec].kind && secs[sec].pt >= 0) {
      if (whip_line_is(&ln[i], "m=")) {
        /* m=<media> <port> <proto> <pt> ...: keep the first three fields */
        size_t k = 0;
        int sp = 0, n;

        while (k < ln[i].n && sp < 3) {
          if (ln[i].p[k] == ' ')
            sp++;
          k++;
        }
        if (olen + k + 16 > ocap)
          goto toolong;
        memcpy(out + olen, ln[i].p, k);
        olen += k;
        n = snprintf(out + olen, ocap - olen, "%d\r\n", secs[sec].pt);
        if (n < 0 || (size_t)n >= ocap - olen)
          goto toolong;
        olen += n;
        mline = 1;
      }
      if (whip_line_is(&ln[i], "a=rtpmap:") || whip_line_is(&ln[i], "a=fmtp:") ||
          whip_line_is(&ln[i], "a=rtcp-fb:")) {
        size_t off = whip_line_is(&ln[i], "a=rtpmap:") ? 9 : whip_line_is(&ln[i], "a=fmtp:") ? 7 : 10;
        int pt = whip_line_pt(&ln[i], off);

        if (pt >= 0 && pt != secs[sec].pt)
          skip = 1;
      }
    }
    drop_ssrc_group = whip_line_is(&ln[i], "a=ssrc-group:");
    if (sec >= 0 && mid0[0] == '\0' && whip_line_is(&ln[i], "a=mid:") && ln[i].n - 6 < mid0size) {
      memcpy(mid0, ln[i].p + 6, ln[i].n - 6);
      mid0[ln[i].n - 6] = '\0';
    }
    if (!mline && !skip && !drop_ssrc_group) {
      if (olen + ln[i].n + 3 > ocap)
        goto toolong;
      memcpy(out + olen, ln[i].p, ln[i].n);
      olen += ln[i].n;
      out[olen++] = '\r';
      out[olen++] = '\n';
    }
    if (sec >= 0 && i == secs[sec].last && secs[sec].map && secs[sec].pt >= 0) {
      /* the static payload type chosen without a=rtpmap in the offer: its mapping ends the section */
      size_t ml = strlen(secs[sec].map);

      if (olen + ml + 3 > ocap)
        goto toolong;
      memcpy(out + olen, secs[sec].map, ml);
      olen += ml;
      out[olen++] = '\r';
      out[olen++] = '\n';
    }
  }
  out[olen] = '\0';
  free(ln);
  return out;

toolong:
  snprintf(err, errsize, "internal error: SDP buffer");
fail:
  free(out);
  free(ln);
  return NULL;
}

