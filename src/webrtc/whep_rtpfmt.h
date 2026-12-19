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

#ifndef WHEP_RTPFMT_H
#define WHEP_RTPFMT_H

#include <stdint.h>
#include <stddef.h>

/* one RTP packet: header bytes, payload, marker bit */
typedef int (*whep_rtp_fn)(void *arg, int mark, const uint8_t *hdr, size_t hlen,
                           const uint8_t *pl, size_t plen);

/*
 * RFC 2250 section 3 (MPV): one MPEG-1/2 elementary stream picture (sequence
 * header .. slices) is split at start codes (slice / header boundaries) into
 * packets of at most "maxpl" payload bytes each with the 4 byte MPEG video
 * specific header (T=0). The marker bit is set on the last packet.
 * Returns the result of the last fn call, or -1 if data is not a picture.
 */
int whep_mpv_packetize(const uint8_t *data, size_t len, size_t maxpl,
                       whep_rtp_fn fn, void *arg);

/* ------------------------------------------------------------------ */

#define WHEP_TS_MAX_STREAMS   8
#define WHEP_TS_PMT_PID       0x100
#define WHEP_TS_PCR_PID       0x101
#define WHEP_TS_PACKET        188

typedef struct whep_ts_stream {
  int      es_index;
  int      sct;                /* SCT_DVBSUB, SCT_TELETEXT, SCT_HBBTV (AIT sections) */
  int      pid;                /* PID in the mini transport stream */
  char     lang[4];
  uint8_t  stype;              /* subtitling_type (DVBSUB) */
  uint16_t comp_id, anc_id;    /* DVBSUB */
  int      ntt;                /* TELETEXT: entries of the teletext descriptor */
  struct {
    char     lang[4];
    uint8_t  type;             /* teletext_type: 1 initial page, 2 subtitle page, 5 subtitle for the hearing impaired */
    uint16_t page;             /* e.g. 888 */
  }        tt[4];
  uint16_t ait_type;           /* HBBTV: application_type of the AIT (0x0010 until the first section is seen) */
  uint8_t  ait_ver;            /* HBBTV: AIT version_number of the last section */
  uint8_t  cc;
} whep_ts_stream_t;

typedef struct whep_tsmux {
  int              n;
  whep_ts_stream_t s[WHEP_TS_MAX_STREAMS];
  uint8_t          cc_pat, cc_pmt, cc_pcr;
  uint8_t          version;
  int64_t          psi_last;   /* monotonic us of the last PAT/PMT, 0 none */
} whep_tsmux_t;

/* PAT + PMT (2 TS packets) into out[376] */
int whep_ts_pmt_fit(const whep_tsmux_t *m);   /* the streams which fit the PMT */
void whep_ts_psi(whep_tsmux_t *m, uint8_t *out);
/* PCR only packet (27 MHz value) into out[188] */
void whep_ts_pcr(whep_tsmux_t *m, int64_t pcr27, uint8_t *out);
/*
 * One PES packet (stream_id 0xbd, PTS) of stream s, as TS packets into out;
 * returns the bytes written (a multiple of 188), 0 if out is too small.
 * outsize must be at least ((len + 19) / 184 + 1) * 188.
 */
size_t whep_ts_pes(whep_ts_stream_t *s, int64_t pts, const uint8_t *data, size_t len,
                   uint8_t *out, size_t outsize);

/*
 * One private section (AIT, ETSI TS 102 809, table_id 0x74) of stream s as TS packets
 * (ISO 13818-1 2.4.4: pointer_field 0, 0xff padding after the section) into out;
 * returns the bytes written (a multiple of 188), 0 if the section is not a complete
 * section or out is too small (((len + 1) / 184 + 1) * 188 is enough).
 */
size_t whep_ts_section(whep_ts_stream_t *s, const uint8_t *sec, size_t len,
                       uint8_t *out, size_t outsize);

#endif
