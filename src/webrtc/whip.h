/*
 *  tvheadend, WHIP (WebRTC-HTTP Ingestion Protocol, RFC 9725) server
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

#ifndef WHIP_H_
#define WHIP_H_

#include <stdint.h>
#include <stddef.h>

struct http_connection;

/*
 * Registers POST /whip/<name>, PATCH/DELETE /whip/<name>/<id> when a
 * consumer exists (whip_sink_available() was called before)
 */
void whip_init(void);

/* Tears down all publishers; must not be called with global_lock held */
void whip_done(void);

/* OPTIONS on /whip/...: the ICE servers as Link headers (RFC 9725) */
int whip_http_options(struct http_connection *hc);

/* ------------------------------------------------------------------ */
/* consumer side: the IPTV input "whip://<name>"                      */

#define WHIP_V_NONE   0
#define WHIP_V_H264   1
#define WHIP_V_H265   2

#define WHIP_A_NONE   0
#define WHIP_A_OPUS   1
#define WHIP_A_PCMU   2
#define WHIP_A_PCMA   3

#define WHIP_VPARAM_MAX 1024

typedef struct whip_stream_info {
  int vcodec;                 /* WHIP_V_* */
  int acodec;                 /* WHIP_A_* */
  int arate;                  /* RTP clock rate of the audio (48000 Opus, 8000 G.711) */
  int achannels;
  char vmid[32], amid[32];    /* MID of the ingested video/audio section, empty if it has none */
  /* the parameter sets of the video a=fmtp (H.264 sprop-parameter-sets, H.265 sprop-vps/-sps/-pps)
     as Annex B NAL units, for key frames which do not carry them */
  uint8_t vparam[WHIP_VPARAM_MAX];
  size_t vparam_len;
} whip_stream_info_t;

/*
 * Reduces every audio/video section of an offer to one payload type (CRLF
 * line ends in the result). Returns the new SDP (malloc'd) or NULL with the
 * reason in err (empty err: out of memory).
 */
char *whip_sdp_filter(const char *offer, whip_stream_info_t *info, char *mid0, size_t mid0size,
                      char *err, size_t errsize);

/* the parameter set types of an Annex B access unit: bit 0 H.264 SPS / H.265 VPS, bit 1 PPS / SPS,
   bit 2 - / PPS */
unsigned whip_vparam_types(int vcodec, const uint8_t *au, size_t n);
#define WHIP_VPARAM_ALL(vcodec) ((vcodec) == WHIP_V_H264 ? 3U : 7U)

/*
 * The parameter sets of cur, those of a type au has replaced by those of au, into out (Annex B,
 * 4 byte start codes, VPS/SPS/PPS in that order); its length, 0 if they do not fit.
 */
size_t whip_vparam_merge(int vcodec, const uint8_t *cur, size_t curlen, const uint8_t *au, size_t n,
                         uint8_t *out, size_t cap);

/*
 * Callbacks of the consumer. They are called from libdatachannel threads, one at a
 * time per name, and never with global_lock held; they must not take global_lock.
 * pts is in microseconds on a clock common to video and audio (monotonic, starts
 * somewhere near 0 for each publisher). Video is Annex B (start code separated NAL
 * units of one access unit), audio is one RTP payload (Opus packet / G.711 samples).
 * A video frame is only delivered from the first key frame on.
 */
typedef struct whip_sink_ops {
  int  (*start)(void *opaque, const whip_stream_info_t *info);  /* 0 ok */
  void (*video)(void *opaque, const uint8_t *data, size_t len, int64_t pts, int key);
  void (*audio)(void *opaque, const uint8_t *data, size_t len, int64_t pts);
  void (*stop) (void *opaque);
} whip_sink_ops_t;

#define WHIP_ATTACH_BUSY     -1     /* the name already has a consumer */
#define WHIP_ATTACH_BADNAME  -2     /* not a valid name */

/* the consumer is built in: called by its init, before whip_init() */
void whip_sink_available(void);

/* 0 or one of the WHIP_ATTACH_ errors */
int  whip_sink_attach(const char *name, const whip_sink_ops_t *ops, void *opaque);
/* blocks until running callbacks have returned */
void whip_sink_detach(const char *name, void *opaque);

#endif /* WHIP_H_ */
