/*
 *  tvheadend, WHEP (WebRTC-HTTP Egress Protocol) server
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
 * WHEP endpoints:
 *
 *   POST   /whep/channel/<uuid|number|id-<htsp channelId>>[?profile=<name>] SDP offer -> 201 + SDP answer
 *   POST   /whep/session                                   same, no subscription yet
 *   POST   /whep/recording/<dvr entry id|uuid>             same, plays a recording
 *   DELETE /whep/session/<id>                              tear the session down
 *   PATCH  /whep/session/<id>                              405 (no trickle ICE)
 *
 * The session owns the PeerConnection and (at most) one channel subscription.
 * H.264/H.265 video packets are handed to libdatachannel packetizers as
 * they arrive. Audio is sent unchanged when the offer lists its codec (MPA,
 * ac3, eac3, mpeg4-generic, MP4A-LATM, opus): the payloads are built by
 * whep_apacketize() and sent through one pass-through packetizer chain
 * (SRTP, SR, NACK) with the payload type and the marker bit set per packet;
 * otherwise the audio is transcoded to Opus (to AAC if the offer has no Opus). Channel changes do not
 * renegotiate: the client creates a DataChannel "tvh-control" (JSON text
 * messages with request ids, see whep_ctl_*) and sends "tune" / "stop".
 * Tracks, SSRCs, sequence numbers and RTP timestamps continue across tunes.
 *
 * Audio tracks (SDP renegotiation): a client which announces the "renegotiation"
 * capability in its hello message gets one sendonly audio m-line per audio
 * stream of the channel by a standard SDP offer/answer exchange over the
 * control DataChannel (server -> client {"type":"offer","sdp":...}, client ->
 * server {"type":"answer","sdp":...}); the server is the only party which
 * makes offers (the offer of a client is refused). The offer is made after
 * the connection is up, after every tune and whenever the audio stream set of
 * the channel changes (PMT update). The client chooses by its answer: an
 * m-line it takes (recvonly, port != 0) is fed with its stream (the payload
 * type list of the answer says which format), the others are not sent. The
 * m-lines carry a=lang and the title (i=). Until the first answer (and for
 * clients which do not take part, e.g. browsers) the best audio stream is sent
 * on the first audio m-line of the initial answer. See whep_reneg_* and
 * whep_audio_assign().
 *
 * Further RTP payload formats (RFC 2250), each on an m-line of its own in the
 * client's offer (the server answers it sendonly, no renegotiation needed):
 *  - MPV (static PT 32, 90 kHz): MPEG-1/2 video is passed through unchanged
 *    (whep_mpv_packetize(): 4 byte video header, fragmentation at slice
 *    boundaries, marker bit at the end of the picture, B pictures included,
 *    RTP time in decoding order with the PTS - DTS header extension as for
 *    H.264) when the offer has an m-line with MPV and no H.264/H.265;
 *    otherwise MPEG-2 is transcoded.
 *  - MP2T (static PT 33, 90 kHz): a mini transport stream (PAT, PMT, PCR,
 *    one PES per DVB subtitle / teletext packet, whep_ts_*()) for the
 *    streams which have no RTP payload format of their own. Listed in the
 *    "mp2t" member of the start event.
 *
 * Video codec: the answer lists H.264 and H.265 (every offered video codec we
 * can send) in the one video m-line, the codec of the first tune first
 * (RFC 3264 / RFC 8829: the sender may switch between the payload types of an
 * m-line at any time). Each tune sends the source codec as it is, on the
 * payload type of that codec (the packetizer is exchanged, SSRC, sequence
 * numbers and the RTP timeline go on); only a source codec which is not in the
 * answer (MPEG-2, or H.265 for a client offering only H.264) is transcoded.
 * The "start" event names the codec and payload type of its video.
 *
 * Control event "status" (client capability "status" in hello): the progress
 * of the subscription of a tune, like the HTSP subscriptionStatus /
 * subscriptionGrace messages: tuning, grace, noDescrambler, scrambled, noInput,
 * retrying (another adapter / service instance), packets. "progress" is true
 * while the server keeps working on it, the client keeps waiting for the media
 * then. See whep_dc_event_status().
 *
 * Control event "descramble": the fields of the HTSP descrambleInfo message
 * (pid, caid, provid, ecmtime in ms, hops, cardsystem, reader, from, protocol)
 * from the same SMT_DESCRAMBLE_INFO message, on start and on change;
 * ecmtime-only changes at most every WHEP_SIGNAL_INTERVAL.
 *
 * Threads:
 *  - HTTP threads create sessions and serve DELETE
 *  - tvheadend streaming threads call whep_input() (never takes global_lock)
 *  - libdatachannel threads call the state/gathering callbacks (flags only)
 *  - libdatachannel DataChannel callbacks only queue the message
 *  - one housekeeping thread processes the queued control messages (takes
 *    global_lock) and tears down sessions that ended on their own (ICE
 *    failure/timeouts, idle); teardown is never done from within a
 *    libdatachannel or streaming callback.
 *
 * Lock order: whep_mutex -> ws_mutex. global_lock is never taken with
 * either of them held, and neither is held while calling blocking
 * libdatachannel functions (rtcDeleteTrack/rtcDeletePeerConnection).
 */

#include "tvheadend.h"
#include "http.h"
#include "tcp.h"
#include "channels.h"
#include "access.h"
#include "profile.h"
#include "subscriptions.h"
#include "streaming.h"
#include "packet.h"
#include "uuid.h"
#include "htsmsg_json.h"
#include "plumbing/globalheaders.h"
#include "timeshift.h"
#include "config.h"
#if ENABLE_TIMESHIFT
#define whep_prch_timeshift(prch)        ((prch)->prch_timeshift)
#else
#define whep_prch_timeshift(prch)        ((streaming_target_t *)NULL)
#define timeshift_flushing(st)           0
#define timeshift_set_play_buf(st, us)   do { } while (0)
#endif
#include "webrtc/whep.h"
#include "webrtc/whep_rec.h"
#include "dvr/dvr.h"
#include "webrtc/h264_idr.h"
#include "webrtc/whep_rtpfmt.h"
#include "webrtc/whep_bwe.h"
#include <ifaddrs.h>
#include <net/if.h>
#include <arpa/inet.h>
#include "webrtc/whep_ice.h"
#include "lang_codes.h"
#if ENABLE_LIBAV
#include "transcoding/codec.h"
#include "transcoding/transcode.h"
#include "transcoding/codec/vainfo.h"
#endif
#include <unistd.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <alloca.h>

#include <rtc/rtc.h>

/* RTP header extension: PTS - DTS of the frame, signed 24 bit, 90 kHz */
#define WHEP_PTS_URN             "urn:tvheadend:rtp-hdrext:pts-offset"
#define WHEP_GATHER_TIMEOUT_MS   3000
#define WHEP_DISCONNECT_TIMEOUT  sec2mono(10)
#define WHEP_CONNECT_TIMEOUT     sec2mono(30)
#define WHEP_MAX_MEDIA           16
#define WHEP_MAX_CODECS          48
#define WHEP_ID_SIZE             UUID_HEX_SIZE
#define WHEP_IDLE_TIMEOUT        sec2mono(600)  /* no subscription */
#define WHEP_CTL_MAX_QUEUE       32
#define WHEP_CTL_MAX_SIZE        65536
#define WHEP_SIGNAL_INTERVAL     sec2mono(2)
#define WHEP_CTL_LABEL           "tvh-control"
#define WHEP_OPUS_PROFILE_NAME   "webrtc-opus"
#define WHEP_AAC_PROFILE_NAME    "webrtc-aac"
#define WHEP_VAAPI_PROFILE_NAME  "webrtc-vaapi"
#define WHEP_VAAPI_ACOPY_NAME    "webrtc-vaapi-acopy"
#define WHEP_SW_PROFILE_NAME     "webrtc-sw"
#define WHEP_SW_ACOPY_NAME       "webrtc-sw-acopy"
#define WHEP_HEVC_VAAPI_NAME     "webrtc-hevc-vaapi"
#define WHEP_HEVC_VAAPI_ACOPY    "webrtc-hevc-vaapi-acopy"
#define WHEP_HEVC_SW_NAME        "webrtc-hevc-sw"
#define WHEP_HEVC_SW_ACOPY       "webrtc-hevc-sw-acopy"
#define WHEP_VAAPI_DEVICE        "/dev/dri/renderD128"
#define WHEP_BCACHE_SIZE         64
#define WHEP_BCACHE_TTL          sec2mono(24 * 3600)
#define WHEP_PLI_MIN_INTERVAL    ms2mono(500)
#define WHEP_MAX_EQ_DELAY        ms2mono(300)  /* A/V lag equalization limit (passed through) */
#define WHEP_PACE_MAX            ms2mono(120)  /* largest arrival burst which is paced out by the lag/jitter estimate */
#define WHEP_PACE_DEEP_MAX       sec2mono(10)
#define WHEP_SPREAD_WIN          sec2mono(3)   /* window of the arrival spread of a chunked source */  /* longest arrival burst (queue depth) which is paced by its timestamps */
#define WHEP_NEXT_SETTLE         1300000       /* us: a new transcoder delivers steadily from then on (make before break) */
#define WHEP_GATE_MAX            ms2mono(3000) /* the first track waits this long for the other (lag unknown until then) */
#define WHEP_MAX_EQ_DELAY_TC     ms2mono(4000) /* the same for transcoded sessions: the tracks arrive
                                                * seconds apart (DVB sends the video up to ~2 s before the audio,
                                                * the encoders add their own delays) */
#define WHEP_PREP_WEIGHT         25            /* prepared subscriptions: below normal viewers (100) and recordings (>=100) */
#define WHEP_PREP_MAX            2             /* channels of the prepare list */
#define WHEP_PREP_TOTAL          3             /* prepare list + the zap-back subscription */
#define WHEP_ZAPBACK_TIME        sec2mono(30)
#define WHEP_GOP_MAX_PKTS        400
#define WHEP_GOP_MAX_BYTES       (6 * 1024 * 1024)
#define WHEP_TL_HOLD             15000  /* us the first packets of a segment are held back after its timeline event */
#define WHEP_EV_HOLD             15000000 /* us the media waits at most for the control channel of its start / timeline events
                                           * (after the start and the connection, like the start of a recording) */
#define WHEP_REPLAY_AHOLD_MIN    27000         /* audio of the cached GOP behind its video by more than this (300 ms): wait for it */
#define WHEP_REPLAY_AHOLD_MAX    ms2mono(3000)
#define WHEP_REPLAY_STEP         90           /* timeline (90 kHz) between replayed frames: 1 ms */
#define WHEP_TS_PLAY_BUF         50000         /* us the timeshift reader delivers ahead of the play time */
#define WHEP_TS_PEND_MAX         4             /* control requests waiting for the answer of the timeshift reader */
#define WHEP_TS_PEND_TIMEOUT     sec2mono(5)
#define WHEP_TS_EVENT_INTERVAL   sec2mono(1)
#define WHEP_TS_SPEED_MAX        3200
#define WHEP_PEND_SPEED          1
#define WHEP_PEND_SKIP           2             /* seek */
#define WHEP_PEND_LIVE           3
#define WHEP_PEND_ANY            INT_MIN       /* a speed request whose answer is any speed */
#define WHEP_AGOP_MAX            160           /* cached audio packets of a prepared subscription */
#define WHEP_MAX_ATR             8             /* audio m-lines of a session (ws_audio + ws_aux) */
#define WHEP_RENEG_TIMEOUT       sec2mono(3)   /* no answer to the offer: fast start behaviour continues */
#define WHEP_RENEG_RETRY         sec2mono(5)   /* offer again after an unanswered one */
#define WHEP_AREPLAY_BACK        3600          /* replayed audio reaches this far back from the last replayed picture (40 ms) */

/* ------------------------------------------------------------------ */
/* SDP offer parsing                                                   */
/* ------------------------------------------------------------------ */

typedef struct whep_codec {
  int  pt;
  char name[16];
  int  clock;
  int  chans;                /* rtpmap channels, 0 if not given */
  char fmtp[256];
} whep_codec_t;

typedef struct whep_media {
  char         kind[16];
  int          port;         /* 9 for a bundle-only m-line of the BUNDLE group (RFC 8843: port 0, not rejected) */
  int          bundle_only;  /* a=bundle-only */
  char         mid[64];
  int          playout_id;   /* extmap id of the playout-delay extension, 0 if none */
  int          pts_id;       /* extmap id of the PTS offset extension, 0 if none */
  int          twcc_id;      /* extmap id of the transport-wide sequence number extension, 0 if none */
  int          fb_twcc;      /* a=rtcp-fb transport-cc */
  int          fb_remb;      /* a=rtcp-fb goog-remb */
  int          dir;          /* 0 sendrecv/unspecified, 1 sendonly, 2 recvonly, 3 inactive */
  int          sctp;         /* a data channel m-line (SCTP, not RTP) */
  int          ncodecs;
  whep_codec_t codecs[WHEP_MAX_CODECS];
} whep_media_t;

typedef struct whep_offer {
  int          nmedia;
  char         bundle[256];  /* the mids of a=group:BUNDLE, each with a blank in front */
  whep_media_t media[WHEP_MAX_MEDIA];
} whep_offer_t;

/*
 * Audio formats the server can send. The client offers any number of them
 * in its audio m-line; the source codec decides which one is used.
 */
enum { WA_MPA, WA_AC3, WA_EAC3, WA_AAC, WA_LATM, WA_OPUS, WA_NUM };

typedef struct whep_acodec {
  int  offered;
  int  pt;
  char name[16];             /* encoding name as offered */
  int  clock;
  int  chans;                /* as offered, 0 if none */
  char fmtp[256];            /* fmtp of the answer */
} whep_acodec_t;

static const char *const whep_akind_name[WA_NUM] = {
  "MPA", "AC3", "EAC3", "AAC", "LATM", "OPUS"
};
static const char *const whep_akind_sdp[WA_NUM] = {
  "MPA", "ac3", "eac3", "mpeg4-generic", "MP4A-LATM", "opus"
};

#define WHEP_AAC_FMTP  "streamtype=5;profile-level-id=1;mode=AAC-hbr;sizelength=13;" \
                       "indexlength=3;indexdeltalength=3;config="
#define WHEP_AAC_DEFAULT_CONFIG "1190"           /* AAC-LC 48 kHz stereo */
#define WHEP_LATM_FMTP "profile-level-id=1;object=2;cpresent=0;config="
#define WHEP_MPV_PT    32                        /* RFC 3551 static payload type MPV */
#define WHEP_MP2T_PT   33                        /* RFC 3551 static payload type MP2T */
#define WHEP_AMTU      1180                      /* RTP payload bytes of an audio packet */

static void   whep_hex(char *out, const uint8_t *d, size_t n);
static size_t whep_latm_config(const uint8_t *asc, int ascbits, uint8_t out[16]);

typedef struct whep_choice {
  int  found;
  int  pt;
  char kind[16];             /* m= media type of the offered m-line */
  char mid[64];
  char fmtp[256];
  int  playout_id;
  int  pts_id;
  int  twcc_id;              /* video: transport-wide-cc extension id when the offer has it and transport-cc feedback */
  int  remb;                 /* video: the offer has goog-remb */
  int  vcodec;               /* video: SCT_H264 or SCT_HEVC (the codec the session starts with) */
  int  pt264, pt265;         /* video: payload types of the answer (0: codec not offered) */
  char fmtp264[256], fmtp265[256];
  whep_acodec_t ac[WA_NUM];  /* audio: the formats of the offer we can send */
} whep_choice_t;

static whep_codec_t *
whep_codec_find(whep_media_t *m, int pt, int create)
{
  int i;

  for (i = 0; i < m->ncodecs; i++)
    if (m->codecs[i].pt == pt)
      return &m->codecs[i];
  if (!create || m->ncodecs >= WHEP_MAX_CODECS)
    return NULL;
  memset(&m->codecs[m->ncodecs], 0, sizeof(whep_codec_t));
  m->codecs[m->ncodecs].pt = pt;
  return &m->codecs[m->ncodecs++];
}

/* is mid in the mid list of a=group:BUNDLE (" mid1 mid2 ...")? */
static int
whep_bundle_has(const char *group, const char *mid)
{
  size_t l = strlen(mid);
  const char *p = group;

  while ((p = strstr(p, mid)) != NULL) {
    if (p > group && p[-1] == ' ' && (p[l] == ' ' || p[l] == '\0'))
      return 1;
    p += l;
  }
  return 0;
}

/*
 * Returns 0 on success. Only the bits needed to select tracks are parsed.
 */
static int
whep_parse_offer(const char *sdp, whep_offer_t *o)
{
  char *copy, *line, *save = NULL;
  whep_media_t *m = NULL;
  whep_codec_t *c;
  int pt, clock, chans, i, sdir = 0;
  char name[16];

  memset(o, 0, sizeof(*o));
  copy = tvh_strdup(sdp);
  for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    size_t l = strlen(line);
    while (l > 0 && (line[l-1] == '\r' || line[l-1] == ' '))
      line[--l] = '\0';
    if (strncmp(line, "m=", 2) == 0) {
      if (o->nmedia >= WHEP_MAX_MEDIA) {
        m = NULL;
        continue;
      }
      m = &o->media[o->nmedia++];
      memset(m, 0, sizeof(*m));
      m->dir = sdir;            /* the session-level direction until the m-line has its own */
      if (sscanf(line + 2, "%15s %d", m->kind, &m->port) != 2) {
        free(copy);
        return -1;
      }
      m->sctp = strstr(line + 2, "SCTP") != NULL;
      /* static payload type 14 (MPA) may come without an rtpmap line */
      {
        const char *pl = strstr(line + 2, "RTP/");
        const char *sp = pl ? strchr(pl, ' ') : NULL;

        while (sp) {
          while (*sp == ' ')
            sp++;
          int spt = atoi(sp);

          if ((spt == 14 || spt == WHEP_MPV_PT || spt == WHEP_MP2T_PT) &&
              (c = whep_codec_find(m, spt, 1)) != NULL && c->name[0] == '\0') {
            strlcpy(c->name, spt == 14 ? "MPA" : (spt == WHEP_MPV_PT ? "MPV" : "MP2T"),
                    sizeof(c->name));
            c->clock = 90000;
          }
          sp = strchr(sp, ' ');
        }
      }
    } else if (m == NULL) {
      if (strncmp(line, "a=group:BUNDLE", 14) == 0 && o->bundle[0] == '\0')
        strlcpy(o->bundle, line + 14, sizeof(o->bundle));
      else if (strcmp(line, "a=sendonly") == 0)
        sdir = 1;
      else if (strcmp(line, "a=recvonly") == 0)
        sdir = 2;
      else if (strcmp(line, "a=inactive") == 0)
        sdir = 3;
      else if (strcmp(line, "a=sendrecv") == 0)
        sdir = 0;
      continue;
    } else if (strcmp(line, "a=bundle-only") == 0) {
      m->bundle_only = 1;
    } else if (strncmp(line, "a=mid:", 6) == 0) {
      strlcpy(m->mid, line + 6, sizeof(m->mid));
    } else if (strcmp(line, "a=sendonly") == 0) {
      m->dir = 1;
    } else if (strcmp(line, "a=recvonly") == 0) {
      m->dir = 2;
    } else if (strcmp(line, "a=inactive") == 0) {
      m->dir = 3;
    } else if (strcmp(line, "a=sendrecv") == 0) {
      m->dir = 0;
    } else if (strncmp(line, "a=extmap:", 9) == 0) {
      int id = atoi(line + 9);
      const char *uri = strchr(line + 9, ' ');

      if (uri && strstr(uri, "rtp-hdrext/playout-delay") && id >= 1 && id <= 255)
        m->playout_id = id;
      else if (uri && strstr(uri, WHEP_PTS_URN) && id >= 1 && id <= 255)
        m->pts_id = id;
      else if (uri && strstr(uri, "transport-wide-cc-extensions") && id >= 1 && id <= 255)
        m->twcc_id = id;
    } else if (strncmp(line, "a=rtcp-fb:", 10) == 0) {
      if (strstr(line, " transport-cc"))
        m->fb_twcc = 1;
      else if (strstr(line, " goog-remb"))
        m->fb_remb = 1;
    } else if (strncmp(line, "a=rtpmap:", 9) == 0) {
      chans = 0;
      if (sscanf(line + 9, "%d %15[^/]/%d/%d", &pt, name, &clock, &chans) >= 3 &&
          (c = whep_codec_find(m, pt, 1)) != NULL) {
        strlcpy(c->name, name, sizeof(c->name));
        c->clock = clock;
        c->chans = chans;
      }
    } else if (strncmp(line, "a=fmtp:", 7) == 0) {
      const char *p = line + 7;
      pt = atoi(p);
      p = strchr(p, ' ');
      if (p && (c = whep_codec_find(m, pt, 1)) != NULL)
        strlcpy(c->fmtp, p + 1, sizeof(c->fmtp));
    }
  }
  free(copy);
  /*
   * RFC 8843 7.: with port 0 and a=bundle-only an m-line of the BUNDLE group shares the transport
   * of the group, it is not rejected; without the attribute or outside of the group it is.
   */
  for (i = 0; i < o->nmedia; i++) {
    m = &o->media[i];
    if (m->port == 0 && m->bundle_only && m->mid[0] && whep_bundle_has(o->bundle, m->mid))
      m->port = 9;
  }
  return o->nmedia ? 0 : -1;
}

/*
 * The H.264 format of the offer to answer with. The video sent is Main or High profile: that of the
 * DVB / IPTV source (passthrough) or of the encoders (Main, see whep_create_profiles()). RFC 6184
 * 8.2.2: the answer keeps the profile of the offered payload type, so the highest profile offered
 * comes first (High covers Main and Constrained Baseline, Main covers Constrained Baseline). A
 * client which offers Constrained Baseline only gets that one as before (the browser decoders
 * take Main and High under it).
 */
static int
whep_h264_score(const whep_codec_t *c)
{
  const char *p = strstr(c->fmtp, "profile-level-id=");
  unsigned int plid = 0x420010;          /* RFC 6184 8.1: the default is Baseline level 1 */
  int score = 0;

  /* the packetizer fragments large NAL units (FU-A), which packetization-mode 0 (the default)
   * does not allow (RFC 6184 5.4, 8.1): mode 1 only, -1 for any other */
  if (!strstr(c->fmtp, "packetization-mode=1"))
    return -1;
  if (p && sscanf(p + 17, "%6x", &plid) != 1)
    plid = 0x420010;
  switch (plid >> 16) {
  case 0x64:                             /* High */
    score += 3;
    break;
  case 0x4d:                             /* Main */
    score += 2;
    break;
  case 0x42:                             /* (Constrained) Baseline */
    score += (plid & 0x4000) ? 1 : 0;
    break;
  default:
    break;
  }
  return score;
}

/* the offer has a data channel m-line which is not rejected (the control channel can open) */
static int
whep_offer_has_dc(const whep_offer_t *o)
{
  int i;

  for (i = 0; i < o->nmedia; i++)
    if (o->media[i].sctp && o->media[i].port != 0 && !strcmp(o->media[i].kind, "application"))
      return 1;
  return 0;
}

/*
 * src_video: codec of the source video (SCT_NONE if not known). H265 is
 * chosen when the source is HEVC and the offer has it (or has no H264),
 * H264 otherwise (HEVC and MPEG-2 sources are transcoded then).
 */
static void
whep_choose(const whep_offer_t *o, int src_video,
            whep_choice_t *video, whep_choice_t *audio,
            whep_choice_t *mpv, whep_choice_t *mp2t)
{
  int i, j, best, score, h265 = -1;

  memset(video, 0, sizeof(*video));
  memset(audio, 0, sizeof(*audio));
  memset(mpv, 0, sizeof(*mpv));
  memset(mp2t, 0, sizeof(*mp2t));
  for (i = 0; i < o->nmedia; i++) {
    const whep_media_t *m = &o->media[i];
    /* an m-line the client does not receive on (sendonly, inactive) gets no track */
    if (m->port == 0 || m->mid[0] == '\0' || m->dir == 1 || m->dir == 3)
      continue;
    if (strcmp(m->kind, "video") == 0 || strcmp(m->kind, "application") == 0) {
      /*
       * An m-line with MPV (MPEG-1/2 video, RFC 2250) or MP2T (MPEG-2
       * transport stream, RFC 2250) and no H.264/H.265 is a track of its own.
       */
      int hv = 0, pm = -1, pt2 = -1;

      for (j = 0; j < m->ncodecs; j++) {
        if (!strcasecmp(m->codecs[j].name, "H264") || !strcasecmp(m->codecs[j].name, "H265"))
          hv = 1;
        else if (!strcasecmp(m->codecs[j].name, "MPV") && m->codecs[j].clock == 90000 && pm < 0)
          pm = j;
        else if (!strcasecmp(m->codecs[j].name, "MP2T") && m->codecs[j].clock == 90000 && pt2 < 0)
          pt2 = j;
      }
      if (!hv && (pm >= 0 || pt2 >= 0)) {
        whep_choice_t *c = pm >= 0 ? mpv : mp2t;

        if (!c->found) {
          c->found = 1;
          c->pt = m->codecs[pm >= 0 ? pm : pt2].pt;
          strlcpy(c->kind, m->kind, sizeof(c->kind));
          strlcpy(c->mid, m->mid, sizeof(c->mid));
          c->pts_id = m->pts_id;
        }
        continue;
      }
    }
    if (!video->found && strcmp(m->kind, "video") == 0) {
      best = -1;
      h265 = -1;
      for (j = 0; j < m->ncodecs; j++) {
        if (strcasecmp(m->codecs[j].name, "H265") == 0 && h265 < 0)
          h265 = j;
        if (strcasecmp(m->codecs[j].name, "H264"))
          continue;
        score = whep_h264_score(&m->codecs[j]);
        if (score > best) {
          best = score;
          video->found = 1;
          video->vcodec = SCT_H264;
          video->pt = m->codecs[j].pt;
          strlcpy(video->fmtp, m->codecs[j].fmtp, sizeof(video->fmtp));
        }
      }
      /*
       * RFC 3264 / RFC 8829: the answer lists every offered codec we can send
       * (H.264 and H.265) in the one m-line; the sender may switch between
       * the payload types at any time. The first one is the codec the session
       * starts with: that of the source when it is known and offered.
       */
      if (video->found) {
        video->pt264 = video->pt;
        strlcpy(video->fmtp264, video->fmtp, sizeof(video->fmtp264));
      }
      if (h265 >= 0) {
        video->pt265 = m->codecs[h265].pt;
        strlcpy(video->fmtp265, m->codecs[h265].fmtp, sizeof(video->fmtp265));
      }
      if (h265 >= 0 && (!video->found || src_video == SCT_HEVC)) {
        video->found = 1;
        video->vcodec = SCT_HEVC;
        video->pt = m->codecs[h265].pt;
        strlcpy(video->fmtp, m->codecs[h265].fmtp, sizeof(video->fmtp));
      }
      if (video->found) {
        strlcpy(video->mid, m->mid, sizeof(video->mid));
        video->playout_id = m->playout_id;
        video->pts_id = m->pts_id;
        video->twcc_id = m->fb_twcc ? m->twcc_id : 0;
        video->remb = m->fb_remb;
      }
    } else if (!audio->found && strcmp(m->kind, "audio") == 0) {
      for (j = 0; j < m->ncodecs; j++) {
        const whep_codec_t *c = &m->codecs[j];
        int k;

        for (k = 0; k < WA_NUM; k++) {
          whep_acodec_t *a = &audio->ac[k];

          if (a->offered || strcasecmp(c->name, whep_akind_sdp[k]))
            continue;
          if ((k == WA_OPUS && c->clock != 48000) || c->clock <= 0)
            continue;
          a->offered = 1;
          a->pt = c->pt;
          strlcpy(a->name, c->name, sizeof(a->name));
          a->clock = c->clock;
          a->chans = c->chans;
          switch (k) {
          case WA_OPUS:
            strlcpy(a->fmtp, "minptime=10;useinbandfec=1", sizeof(a->fmtp));
            break;
          case WA_AAC:
            strlcpy(a->fmtp, WHEP_AAC_FMTP WHEP_AAC_DEFAULT_CONFIG, sizeof(a->fmtp));
            break;
          case WA_LATM: {
            static const uint8_t asc[2] = { 0x11, 0x90 };    /* AAC-LC 48 kHz stereo */
            uint8_t smc[16];
            char hex[40];

            whep_hex(hex, smc, whep_latm_config(asc, 16, smc));
            snprintf(a->fmtp, sizeof(a->fmtp), WHEP_LATM_FMTP "%s", hex);
            break;
          }
          default:
            break;
          }
          if (!audio->found) {
            audio->found = 1;
            audio->pt = c->pt;
            strlcpy(audio->mid, m->mid, sizeof(audio->mid));
            audio->playout_id = m->playout_id;
          }
        }
      }
    }
  }
}

/* the codec of the first video stream of the channel's services (SCT_NONE: unknown) */
static int
whep_source_video(channel_t *ch)
{
  idnode_list_mapping_t *ilm;
  service_t *t;
  elementary_stream_t *es;

  LIST_FOREACH(ilm, &ch->ch_services, ilm_in2_link) {
    t = (service_t *)ilm->ilm_in1;
    if (!t->s_enabled)
      continue;
    TAILQ_FOREACH(es, &t->s_components.set_all, es_link)
      if (SCT_ISVIDEO(es->es_type))
        return es->es_type;
  }
  return SCT_NONE;
}

static int whep_novaapi_warned; /* warned once: adaptive sessions without a working VAAPI encoder stay in passthrough */
static int whep_vaapi_ok;     /* the vaapi video codec profile exists */
static int whep_sw_ok;        /* the libx264 video codec profile exists */
static int whep_hevc_vaapi_ok; /* the hevc_vaapi video codec profile exists */
static int whep_hevc_sw_ok;   /* the libx265 video codec profile exists */

#if ENABLE_LIBAV

#define WHEP_OPUS_PROFILE "webrtc-opus"
#define WHEP_VAAPI_CODEC  "webrtc-h264-vaapi"
#define WHEP_SW_CODEC     "webrtc-h264-sw"
#define WHEP_HEVC_VAAPI_CODEC "webrtc-hevc-vaapi"
#define WHEP_HEVC_SW_CODEC    "webrtc-hevc-sw"

/*
 * Created by WHEP: the libopus codec profile and the transcode stream
 * profile (video copy, audio -> Opus) used when the client cannot decode
 * the source audio. Both are saved like profiles created in the web UI.
 */

static void
whep_create_stream_profile(const char *name, const char *comment,
                           const char *vcodec, const char *acodec, int src_list)
{
  /* Opus is copied to an Opus target, converted to an AAC one (the offer has no Opus) */
  static const char *srcs[] = { "MPEG2AUDIO", "AC3", "EAC3", "AAC-LATM", "AAC",
                                 "VORBIS", "FLAC", "AC-4", "OPUS", NULL };
  profile_t *pro = profile_find_by_name(name, NULL);
  htsmsg_t *c, *l;
  int i, aac = !strcmp(acodec, WHEP_AAC_PROFILE_NAME);

  /* an existing profile is left as the administrator saved it */
  if (pro && !strcmp(profile_get_name(pro), name))
    return;
  c = htsmsg_create_map();
  htsmsg_add_str(c, "class", "profile-transcode");
  htsmsg_add_str(c, "name", name);
  htsmsg_add_str(c, "comment", comment);
  htsmsg_add_bool(c, "enabled", 1);
  htsmsg_add_s32(c, "priority", PROFILE_SPRIO_NORMAL);
  htsmsg_add_str(c, "pro_vcodec", vcodec);
  htsmsg_add_str(c, "pro_acodec", acodec);
  if (src_list) {
    /* only these source codecs are re-encoded, anything else is copied */
    l = htsmsg_create_list();
    for (i = 0; srcs[i]; i++)
      if (aac || strcmp(srcs[i], "OPUS"))
        htsmsg_add_str(l, NULL, srcs[i]);
    htsmsg_add_msg(c, "src_acodec", l);
  }
  /* video passthrough: the DVB subtitles go along for the MP2T track (not with video transcoding) */
  if (!strcmp(vcodec, "copy"))
    htsmsg_add_str(c, "pro_scodec", "copy");
  if (profile_create(NULL, c, 1) == NULL)
    tvherror(LS_WEBRTC, "whep: unable to create the '%s' stream profile", name);
  htsmsg_destroy(c);
}

/*
 * Created by WHEP: the libopus codec profile and the transcode stream
 * profiles. All are saved like profiles created in the web UI.
 *   webrtc-opus          video copy, audio -> Opus
 *   webrtc-vaapi         video h264_vaapi (no B frames, closed 1 s GOP), audio -> Opus
 *   webrtc-vaapi-acopy   video h264_vaapi, audio copy
 *   webrtc-sw[-acopy]    the same with libx264 (no usable VAAPI device)
 *   webrtc-hevc-vaapi[-acopy], webrtc-hevc-sw[-acopy]: the same with H.265
 *                        (hevc_vaapi, libx265) for sessions with an H265 track
 */
static void
whep_create_profiles(void)
{
  htsmsg_t *c;
  int lp = 0;

  if (codec_find_profile(WHEP_OPUS_PROFILE) == NULL) {
    c = htsmsg_create_map();
    htsmsg_add_str(c, "name", WHEP_OPUS_PROFILE);
    htsmsg_add_str(c, "description", "Created by WHEP: Opus 48kHz stereo for WebRTC");
    htsmsg_add_str(c, "codec_name", "libopus");
    htsmsg_add_dbl(c, "bit_rate", 128);
    htsmsg_add_s32(c, "vbr", 1);
    htsmsg_add_s32(c, "complexity", 8);
    htsmsg_add_s32(c, "application", 2051);  /* OPUS_APPLICATION_RESTRICTED_LOWDELAY */
    htsmsg_add_s32(c, "sample_rate", 48000);
    htsmsg_add_s64(c, "channel_layout", 3);  /* AV_CH_LAYOUT_STEREO */
    htsmsg_add_s32(c, "tracks", 3);          /* the client can switch the audio stream */
    if (tvh_codec_profile_create(c, NULL, 1))
      tvhwarn(LS_WEBRTC, "whep: unable to create the '%s' codec profile "
              "(libopus not available?)", WHEP_OPUS_PROFILE);
    htsmsg_destroy(c);
  }
  /* for clients which offer AAC but not Opus */
  if (codec_find_profile(WHEP_AAC_PROFILE_NAME) == NULL) {
    c = htsmsg_create_map();
    htsmsg_add_str(c, "name", WHEP_AAC_PROFILE_NAME);
    htsmsg_add_str(c, "description", "Created by WHEP: AAC-LC 48kHz stereo for WebRTC");
    htsmsg_add_str(c, "codec_name", "aac");
    htsmsg_add_s32(c, "profile", 1);         /* AAC-LC (AV_PROFILE_AAC_LOW) */
    htsmsg_add_dbl(c, "bit_rate", 128);
    htsmsg_add_s32(c, "sample_rate", 48000);
    htsmsg_add_s64(c, "channel_layout", 3);  /* AV_CH_LAYOUT_STEREO */
    htsmsg_add_s32(c, "tracks", 3);
    if (tvh_codec_profile_create(c, NULL, 1))
      tvhwarn(LS_WEBRTC, "whep: unable to create the '%s' codec profile", WHEP_AAC_PROFILE_NAME);
    htsmsg_destroy(c);
  }
  whep_create_stream_profile(WHEP_AAC_PROFILE_NAME, "Created by WHEP: video passthrough, audio to AAC",
                             "copy", WHEP_AAC_PROFILE_NAME, 1);
  whep_create_stream_profile(WHEP_OPUS_PROFILE, "Created by WHEP: video passthrough, audio to Opus",
                             "copy", WHEP_OPUS_PROFILE, 1);

  /* video: H.264 without B frames, IDR every 50 frames, VBR ~5 Mbit/s */
  if (access(WHEP_VAAPI_DEVICE, R_OK | W_OK) == 0) {
    if (codec_find_profile(WHEP_VAAPI_CODEC) == NULL) {
#if ENABLE_VAAPI
      /* many Intel GPUs only have the low power (VDEnc) H.264 encoder */
      lp = vainfo_h264_low_power_only();
#endif
      c = htsmsg_create_map();
      htsmsg_add_str(c, "name", WHEP_VAAPI_CODEC);
      htsmsg_add_str(c, "description", "Created by WHEP: H.264 without B frames, low latency");
      htsmsg_add_str(c, "codec_name", "h264_vaapi");
      htsmsg_add_str(c, "device", WHEP_VAAPI_DEVICE);
      htsmsg_add_s32(c, "profile", 77);          /* Main */
      htsmsg_add_s32(c, "level", 42);
      htsmsg_add_s32(c, "low_power", lp);
      htsmsg_add_s32(c, "async_depth", 1);
      htsmsg_add_s32(c, "desired_b_depth", 0);
      htsmsg_add_s32(c, "b_reference", 0);
      htsmsg_add_s32(c, "gop_size", 50);
      htsmsg_add_s32(c, "rc_mode", 3);           /* VBR */
      htsmsg_add_dbl(c, "bit_rate", 5000);
      htsmsg_add_dbl(c, "max_bit_rate", 8000);
      htsmsg_add_dbl(c, "buff_factor", 0.3);     /* ~0.6 s of buffer */
      htsmsg_add_s32(c, "quality", -1);
      htsmsg_add_bool(c, "hwaccel", 1);
      htsmsg_add_bool(c, "deinterlace", 1);
      htsmsg_add_s32(c, "deinterlace_enable_auto", 1); /* progressive frames pass unchanged */
      htsmsg_add_s32(c, "deinterlace_field_rate", 0);
      htsmsg_add_s32(c, "hw_sharpness", 0);
      htsmsg_add_s32(c, "hw_denoise", 0);
      if (tvh_codec_profile_create(c, NULL, 1))
        tvhwarn(LS_WEBRTC, "whep: unable to create the '%s' codec profile "
                "(h264_vaapi not available?)", WHEP_VAAPI_CODEC);
      htsmsg_destroy(c);
    }
    whep_vaapi_ok = codec_find_profile(WHEP_VAAPI_CODEC) != NULL;
  }
  if (codec_find_profile(WHEP_SW_CODEC) == NULL) {
    c = htsmsg_create_map();
    htsmsg_add_str(c, "name", WHEP_SW_CODEC);
    htsmsg_add_str(c, "description", "Created by WHEP: software H.264 without B frames, low latency");
    htsmsg_add_str(c, "codec_name", "libx264");
    htsmsg_add_s32(c, "profile", 77);
    htsmsg_add_dbl(c, "bit_rate", 5000);
    htsmsg_add_s32(c, "gop_size", 50);
    htsmsg_add_str(c, "preset", "veryfast");
    htsmsg_add_str(c, "tune", "zerolatency");
    htsmsg_add_str(c, "params", "bframes=0:scenecut=0:vbv-maxrate=8000:vbv-bufsize=3000");
    htsmsg_add_bool(c, "deinterlace", 1);
    htsmsg_add_s32(c, "deinterlace_enable_auto", 1);
    htsmsg_add_s32(c, "deinterlace_field_rate", 0);
    if (tvh_codec_profile_create(c, NULL, 1))
      tvhwarn(LS_WEBRTC, "whep: unable to create the '%s' codec profile "
              "(libx264 not available?)", WHEP_SW_CODEC);
    htsmsg_destroy(c);
  }
  whep_sw_ok = codec_find_profile(WHEP_SW_CODEC) != NULL;

  /* video: H.265 without B frames, IRAP every 50 frames, VBR ~5 Mbit/s */
  if (access(WHEP_VAAPI_DEVICE, R_OK | W_OK) == 0) {
    if (codec_find_profile(WHEP_HEVC_VAAPI_CODEC) == NULL) {
#if ENABLE_VAAPI
      lp = vainfo_hevc_low_power_only();
#endif
      c = htsmsg_create_map();
      htsmsg_add_str(c, "name", WHEP_HEVC_VAAPI_CODEC);
      htsmsg_add_str(c, "description", "Created by WHEP: H.265 without B frames, low latency");
      htsmsg_add_str(c, "codec_name", "hevc_vaapi");
      htsmsg_add_str(c, "device", WHEP_VAAPI_DEVICE);
      htsmsg_add_s32(c, "profile", 1);           /* Main */
      htsmsg_add_s32(c, "level", 123);           /* 4.1 */
      htsmsg_add_s32(c, "low_power", lp);
      htsmsg_add_s32(c, "async_depth", 1);
      htsmsg_add_s32(c, "desired_b_depth", 0);
      htsmsg_add_s32(c, "b_reference", 0);
      htsmsg_add_s32(c, "gop_size", 50);
      htsmsg_add_s32(c, "rc_mode", 3);           /* VBR */
      htsmsg_add_dbl(c, "bit_rate", 5000);
      htsmsg_add_dbl(c, "max_bit_rate", 8000);
      htsmsg_add_dbl(c, "buff_factor", 0.3);
      htsmsg_add_s32(c, "quality", -1);
      htsmsg_add_bool(c, "hwaccel", 1);
      htsmsg_add_bool(c, "deinterlace", 1);
      htsmsg_add_s32(c, "deinterlace_enable_auto", 1);
      htsmsg_add_s32(c, "deinterlace_field_rate", 0);
      htsmsg_add_s32(c, "hw_sharpness", 0);
      htsmsg_add_s32(c, "hw_denoise", 0);
      if (tvh_codec_profile_create(c, NULL, 1))
        tvhwarn(LS_WEBRTC, "whep: unable to create the '%s' codec profile "
                "(hevc_vaapi not available?)", WHEP_HEVC_VAAPI_CODEC);
      htsmsg_destroy(c);
    }
    whep_hevc_vaapi_ok = codec_find_profile(WHEP_HEVC_VAAPI_CODEC) != NULL;
  }
  if (codec_find_profile(WHEP_HEVC_SW_CODEC) == NULL) {
    c = htsmsg_create_map();
    htsmsg_add_str(c, "name", WHEP_HEVC_SW_CODEC);
    htsmsg_add_str(c, "description", "Created by WHEP: software H.265 without B frames, low latency");
    htsmsg_add_str(c, "codec_name", "libx265");
    htsmsg_add_s32(c, "profile", 0);
    htsmsg_add_dbl(c, "bit_rate", 5000);
    htsmsg_add_s32(c, "gop_size", 50);
    htsmsg_add_str(c, "preset", "ultrafast");
    htsmsg_add_str(c, "tune", "zerolatency");
    htsmsg_add_str(c, "params", "bframes=0:scenecut=0:vbv-maxrate=8000:vbv-bufsize=3000");
    htsmsg_add_bool(c, "deinterlace", 1);
    htsmsg_add_s32(c, "deinterlace_enable_auto", 1);
    htsmsg_add_s32(c, "deinterlace_field_rate", 0);
    if (tvh_codec_profile_create(c, NULL, 1))
      tvhwarn(LS_WEBRTC, "whep: unable to create the '%s' codec profile "
              "(libx265 not available?)", WHEP_HEVC_SW_CODEC);
    htsmsg_destroy(c);
  }
  whep_hevc_sw_ok = codec_find_profile(WHEP_HEVC_SW_CODEC) != NULL;

  if (whep_vaapi_ok) {
    whep_create_stream_profile(WHEP_VAAPI_PROFILE_NAME,
                               "Created by WHEP: video H.264 without B frames (VAAPI), audio to Opus",
                               WHEP_VAAPI_CODEC, WHEP_OPUS_PROFILE, 1);
    {
      char an[64];
      snprintf(an, sizeof(an), "%s-aac", WHEP_VAAPI_PROFILE_NAME);
      whep_create_stream_profile(an, "Created by WHEP: video transcode, audio to AAC",
                                 WHEP_VAAPI_CODEC, WHEP_AAC_PROFILE_NAME, 1);
    }
    whep_create_stream_profile(WHEP_VAAPI_ACOPY_NAME,
                               "Created by WHEP: video H.264 without B frames (VAAPI), audio copy",
                               WHEP_VAAPI_CODEC, "copy", 0);
  }
  if (whep_sw_ok) {
    whep_create_stream_profile(WHEP_SW_PROFILE_NAME,
                               "Created by WHEP: video H.264 without B frames (x264), audio to Opus",
                               WHEP_SW_CODEC, WHEP_OPUS_PROFILE, 1);
    {
      char an[64];
      snprintf(an, sizeof(an), "%s-aac", WHEP_SW_PROFILE_NAME);
      whep_create_stream_profile(an, "Created by WHEP: video transcode, audio to AAC",
                                 WHEP_SW_CODEC, WHEP_AAC_PROFILE_NAME, 1);
    }
    whep_create_stream_profile(WHEP_SW_ACOPY_NAME,
                               "Created by WHEP: video H.264 without B frames (x264), audio copy",
                               WHEP_SW_CODEC, "copy", 0);
  }
  if (whep_hevc_vaapi_ok) {
    whep_create_stream_profile(WHEP_HEVC_VAAPI_NAME,
                               "Created by WHEP: video H.265 without B frames (VAAPI), audio to Opus",
                               WHEP_HEVC_VAAPI_CODEC, WHEP_OPUS_PROFILE, 1);
    {
      char an[64];
      snprintf(an, sizeof(an), "%s-aac", WHEP_HEVC_VAAPI_NAME);
      whep_create_stream_profile(an, "Created by WHEP: video transcode, audio to AAC",
                                 WHEP_HEVC_VAAPI_CODEC, WHEP_AAC_PROFILE_NAME, 1);
    }
    whep_create_stream_profile(WHEP_HEVC_VAAPI_ACOPY,
                               "Created by WHEP: video H.265 without B frames (VAAPI), audio copy",
                               WHEP_HEVC_VAAPI_CODEC, "copy", 0);
  }
  if (whep_hevc_sw_ok) {
    whep_create_stream_profile(WHEP_HEVC_SW_NAME,
                               "Created by WHEP: video H.265 without B frames (x265), audio to Opus",
                               WHEP_HEVC_SW_CODEC, WHEP_OPUS_PROFILE, 1);
    {
      char an[64];
      snprintf(an, sizeof(an), "%s-aac", WHEP_HEVC_SW_NAME);
      whep_create_stream_profile(an, "Created by WHEP: video transcode, audio to AAC",
                                 WHEP_HEVC_SW_CODEC, WHEP_AAC_PROFILE_NAME, 1);
    }
    whep_create_stream_profile(WHEP_HEVC_SW_ACOPY,
                               "Created by WHEP: video H.265 without B frames (x265), audio copy",
                               WHEP_HEVC_SW_CODEC, "copy", 0);
  }
  if (!whep_vaapi_ok && !whep_sw_ok)
    tvhwarn(LS_WEBRTC, "whep: no H.264 encoder, clients which cannot decode "
            "B frames get no video");
  if (!whep_hevc_vaapi_ok && !whep_hevc_sw_ok)
    tvhwarn(LS_WEBRTC, "whep: no H.265 encoder, H.265 clients get no video "
            "from sources which are not H.265");
}

#endif /* ENABLE_LIBAV */

/* ------------------------------------------------------------------ */
/* Audio RTP payload formats                                           */
/* ------------------------------------------------------------------ */

static void
whep_hex(char *out, const uint8_t *d, size_t n)
{
  static const char hx[] = "0123456789abcdef";
  size_t i;

  for (i = 0; i < n; i++) {
    out[2 * i]     = hx[d[i] >> 4];
    out[2 * i + 1] = hx[d[i] & 15];
  }
  out[2 * n] = '\0';
}

/* the AudioSpecificConfig of an AAC stream (the global header, or built from the stream info) */
static size_t
whep_asc(const streaming_start_component_t *ssc, uint8_t asc[8], int *bits)
{
  size_t n;

  if (ssc->ssc_gh && (n = pktbuf_len(ssc->ssc_gh)) >= 2 && n <= 8) {
    memcpy(asc, pktbuf_ptr(ssc->ssc_gh), n);
    /* 5 bytes: explicit SBR signalling (sbrPresentFlag, then the extension rate) */
    *bits = n == 5 ? ((asc[4] & 0x80) ? 37 : 33) : (int)n * 8;
    return n;
  }
  asc[0] = (2 << 3) | ((ssc->es_sri & 0xe) >> 1);
  asc[1] = ((ssc->es_sri & 1) << 7) | ((ssc->es_channels ?: 2) << 3);
  *bits = 16;
  return 2;
}

typedef struct whep_bits {
  uint8_t *d;
  int      n;
} whep_bits_t;

static void
whep_bits_put(whep_bits_t *b, unsigned v, int n)
{
  while (n-- > 0) {
    if ((b->n & 7) == 0)
      b->d[b->n >> 3] = 0;
    if ((v >> n) & 1)
      b->d[b->n >> 3] |= 0x80 >> (b->n & 7);
    b->n++;
  }
}

/* StreamMuxConfig (RFC 6416, cpresent=0) of one AAC program with an explicit AudioSpecificConfig */
static size_t
whep_latm_config(const uint8_t *asc, int ascbits, uint8_t out[16])
{
  whep_bits_t b = { out, 0 };
  int i;

  whep_bits_put(&b, 0, 1);      /* audioMuxVersion */
  whep_bits_put(&b, 1, 1);      /* allStreamsSameTimeFraming */
  whep_bits_put(&b, 0, 6);      /* numSubFrames */
  whep_bits_put(&b, 0, 4);      /* numProgram */
  whep_bits_put(&b, 0, 3);      /* numLayer */
  for (i = 0; i < ascbits; i++)
    whep_bits_put(&b, (asc[i >> 3] >> (7 - (i & 7))) & 1, 1);
  whep_bits_put(&b, 0, 3);      /* frameLengthType */
  whep_bits_put(&b, 0xff, 8);   /* latmBufferFullness: variable */
  whep_bits_put(&b, 0, 1);      /* otherDataPresent */
  whep_bits_put(&b, 0, 1);      /* crcCheckPresent */
  return (b.n + 7) / 8;
}

/* the raw AAC frame of an ADTS frame, NULL if it is no ADTS frame */
static const uint8_t *
whep_adts_raw(const uint8_t *d, size_t len, size_t *rawlen)
{
  size_t hl, fl;

  if (len < 7 || d[0] != 0xff || (d[1] & 0xf0) != 0xf0)
    return NULL;
  hl = (d[1] & 1) ? 7 : 9;
  fl = ((size_t)(d[3] & 3) << 11) | ((size_t)d[4] << 3) | (d[5] >> 5);
  if (fl > len || fl <= hl)
    fl = len;
  if (fl <= hl)
    return NULL;
  *rawlen = fl - hl;
  return d + hl;
}

static int whep_apkt(int tr, int mark, const uint8_t *hdr, size_t hlen, const uint8_t *pl, size_t plen);

static int
whep_mpv_send(void *arg, int mark, const uint8_t *hdr, size_t hlen, const uint8_t *pl, size_t plen)
{
  return whep_apkt((int)(intptr_t)arg, mark, hdr, hlen, pl, plen);
}

/* one RTP packet: header bytes, payload, marker bit (-1: packetizer default) */
static int
whep_apkt(int tr, int mark, const uint8_t *hdr, size_t hlen, const uint8_t *pl, size_t plen)
{
  uint8_t buf[WHEP_AMTU + 16];

  if (hlen + plen > sizeof(buf))
    return -1;
  if (hlen)
    memcpy(buf, hdr, hlen);
  memcpy(buf + hlen, pl, plen);
  rtcSetTrackRtpMarker(tr, mark);
  return rtcSendMessage(tr, (const char *)buf, (int)(hlen + plen));
}

/*
 * Payload formats of one audio frame (the timestamp is set by the caller
 * and is the same for all packets of the frame):
 *   MPA   RFC 2250/3551: 4 byte header (MBZ, fragment offset)
 *   AC3   RFC 4184: 2 byte header (MBZ, FT, NF)
 *   EAC3  RFC 4598: 2 byte header (MBZ, F, NF)
 *   AAC   RFC 3640 mpeg4-generic AAC-hbr: AU header section + raw AAC frame
 *   LATM  RFC 6416 MP4A-LATM cpresent=0: PayloadLengthInfo + raw AAC frame
 *   OPUS  RFC 7587: the packet
 * data is the elementary stream packet, with the ADTS header removed for
 * AAC/LATM already. first: first packet after a (re)start (MPA marker).
 */
static int
whep_apacketize(int tr, int kind, const uint8_t *data, size_t len, int first)
{
  uint8_t h[4];
  size_t off, n, cs, nfrag, i;
  int r = 0;

  switch (kind) {
  case WA_OPUS:
    rtcSetTrackRtpMarker(tr, -1);
    return rtcSendMessage(tr, (const char *)data, (int)len);
  case WA_MPA:
    for (off = 0; off < len && r >= 0; off += n) {
      n = MIN(len - off, WHEP_AMTU - 4);
      h[0] = h[1] = 0;
      h[2] = off >> 8;
      h[3] = off & 0xff;
      r = whep_apkt(tr, first && off == 0, h, 4, data + off, n);
    }
    return r;
  case WA_AC3:
  case WA_EAC3:
    cs = WHEP_AMTU - 2;
    nfrag = (len + cs - 1) / cs;
    if (nfrag > 255)
      return -1;
    for (i = 0, off = 0; i < nfrag && r >= 0; i++, off += n) {
      n = MIN(len - off, cs);
      if (nfrag == 1) {
        h[0] = 0;                              /* complete frame */
      } else if (kind == WA_EAC3) {
        h[0] = 1;                              /* fragment */
      } else if (i == 0) {
        h[0] = n * 8 >= len * 5 ? 1 : 2;       /* initial fragment: with / without the first 5/8 */
      } else {
        h[0] = 3;
      }
      h[1] = nfrag;
      r = whep_apkt(tr, i == nfrag - 1, h, 2, data + off, n);
    }
    return r;
  case WA_AAC:
    if (len > 0x1fff)
      return -1;
    cs = WHEP_AMTU - 4;
    for (off = 0; off < len && r >= 0; off += n) {
      n = MIN(len - off, cs);
      h[0] = 0;
      h[1] = 16;                               /* one AU header: 16 bits */
      h[2] = (len << 3) >> 8;                  /* AU-size (13 bits), AU-Index (3 bits, 0) */
      h[3] = (len << 3) & 0xff;
      r = whep_apkt(tr, off + n >= len, h, 4, data + off, n);
    }
    return r;
  case WA_LATM: {
    uint8_t *buf = alloca(len + len / 255 + 2);
    size_t bl = 0, l = len;

    while (l >= 255) {                         /* PayloadLengthInfo */
      buf[bl++] = 255;
      l -= 255;
    }
    buf[bl++] = l;
    memcpy(buf + bl, data, len);
    bl += len;
    for (off = 0; off < bl && r >= 0; off += n) {
      n = MIN(bl - off, WHEP_AMTU);
      r = whep_apkt(tr, off + n >= bl, NULL, 0, buf + off, n);
    }
    return r;
  }
  default:
    return -1;
  }
}

/* ------------------------------------------------------------------ */
/* Sessions                                                            */
/* ------------------------------------------------------------------ */

/* what an audio m-line of an offer stands for (an audio elementary stream) */
typedef struct whep_mdesc {
  int      valid;
  int      index;         /* es_index */
  int      sct;           /* SCT_* of the stream */
  int      atype;         /* es_audio_type */
  int      channels;
  char     lang[4];
  char     title[96];     /* i= line (UTF-8) */
} whep_mdesc_t;

/* a packet held back to equalize the delay of the audio and video track */
typedef struct whep_pend {
  struct whep_pend *pp_next;
  int64_t  pp_due;        /* send time (monotonic) */
  int64_t  pp_pts;
  int64_t  pp_tl;
  int32_t  pp_off;        /* PTS - DTS (video) */
  uint32_t pp_ts;
  size_t   pp_len;
  uint8_t  pp_data[];
} whep_pend_t;

typedef struct whep_track {
  int      tr;            /* libdatachannel track id, -1 if none */
  int      playout_id;    /* playout-delay extension id, 0 if not negotiated */
  int      pts_id;        /* PTS offset extension id, 0 if not negotiated */
  int      twcc_id;       /* transport-wide sequence number extension id, 0 if not negotiated */
  int      es_index;      /* selected elementary stream index, -1 if none */
  int      akind;         /* audio: WA_* format sent */
  uint32_t clock;         /* RTP clock rate */
  uint32_t rtp_off;       /* random offset of the RTP timestamps */
  uint32_t rtp_prev;      /* last RTP timestamp accepted */
  uint64_t frames;
  uint64_t bytes;
  uint64_t bwe_bytes;     /* bytes at the last whep_bwe_tick() */
  int64_t  bwe_bps;       /* audio: bitrate sent (smoothed, whep_bwe_tick()) */
  unsigned epoch_frames;  /* frames sent in the current epoch */
  int64_t  lag;           /* estimated arrival lag behind the timeline (us) */
  int      lag_valid;
  int64_t  jit;           /* arrival burstiness above the lag (us, decaying peak), smoothed out by pacing */
  int      pace;          /* arrivals ran ahead of real time by more than WHEP_PACE_MAX: the lag is held, packets leave at their media time */
  int64_t  lag_ref;       /* the lag 0.5 s ago (reference for the burst detection) */
  int64_t  lag_ref_t;
  int64_t  pace_t;        /* time of the last packet which arrived ahead while pacing */
  int64_t  spr_cur;       /* largest arrival behind the lag in the current window */
  int64_t  spr_prev;      /* the same in the previous window */
  int64_t  spr_t;         /* start of the current window */
  int      an_valid;      /* RTCP SR anchor set (see whep_anchor()) */
  uint32_t an_off, an_clock;
  int64_t  an_lat;
  int64_t  last_arrival;  /* monotonic time of the last packet */
  int64_t  last_tl;       /* timeline of the last packet accepted */
  int64_t  gap_max;
  whep_pend_t *q_head, *q_tail;
  int64_t  q_due_last;
  /* audio m-lines (SDP renegotiation, see whep_reneg_*) */
  char     mid[64];
  uint32_t ssrc;
  int      inactive;      /* the m-line is a=inactive in our last description */
  int      want;          /* the client's answer accepts it (recvonly, port != 0): send */
  unsigned ack_mask;      /* WA_* formats in the payload list of the answer (1 << WA_x) */
  whep_mdesc_t d;         /* what the committed (answered) description says about it */
  whep_mdesc_t p;         /* the same for the offer in flight */
} whep_track_t;

struct whep_session;

/*
 * One channel subscription with its profile chain. The active one feeds the
 * session; prepared ones (prepare list, zap-back) are kept running with a
 * low weight and keep the packets of the last GOP (video only, after the
 * profile chain), so that a tune can start from a cached keyframe.
 */
typedef struct whep_sub {
  TAILQ_ENTRY(whep_sub) su_link;           /* ws_preps */
  struct whep_session *su_ws;
  streaming_target_t   su_input;
  th_subscription_t   *su_sub;
  whep_rec_t          *su_rec;             /* recording playback (no channel subscription) */
  profile_chain_t      su_prch;
  int                  su_prch_open;
  char                 su_chuuid[UUID_HEX_SIZE];
  char                 su_chname[128];
  char                 su_profile[48];
  char                 su_want[48];        /* the profile asked for, su_fallback: replaced by the access rights */
  int                  su_fallback;
  char                 su_prouuid[UUID_HEX_SIZE];  /* recording: the profile resolved at the start */
  int                  su_asel;            /* recording: the audio stream the transcoder took first, + 1 */
  int                  su_src_audio;
  int                  su_transcode;
  int                  su_vtc;
  int                  su_vcodec;          /* codec of the video this subscription delivers */
  int                  su_vout;            /* recording: the video codec of the profile at the start */
  int                  su_bdet;            /* detect B frames when activated */
  int                  su_explicit;        /* the profile is the client's choice */
  int                  su_atc_ok;          /* the profile takes the audio bitrate (Opus 64 kbit/s) */
  int                  su_opus64;          /* its audio is re-encoded to Opus 64 kbit/s (bandwidth) */
  uint32_t             su_aconv;           /* the source audio codecs its profile converts, SCT_MASK() bits */
  int                  su_aout;            /* ... into this codec (SCT_UNKNOWN if not known) */
  int                  su_bwe_tc, su_bwe_atc, su_bwe_vkbps, su_bwe_qp, su_bwe_h;  /* the ws_bwe_* it was made with */
  int                  su_bwe_nom, su_bwe_vaapi, su_bwe_cqp, su_bwe_roi;  /* its video encoder: the session's when activated */
  descramble_info_t    su_di;              /* last SMT_DESCRAMBLE_INFO of this subscription */
  int                  su_di_set;
  int                  su_early;           /* early start: the start message lists one audio stream only */
  int                  su_dead;            /* released: ignore stream messages */
  int                  su_failed;          /* NOSTART/EXIT: release it */
  char                 su_fail_txt[64];
  int                  su_listed;          /* in the prepare list */
  int                  su_redo;            /* prepare it again (B frames found, now transcoded) */
  int64_t              su_expire;          /* zap-back: release at this time (0 = never) */
  int                  su_back;            /* zap-back: displaced by the latest tune (whep_zap_back) */
  int                  su_ts_used;         /* a pause or seek reached its timeshift (an on-demand buffer writes since) */
  streaming_start_t   *su_ss;              /* last start message */
  int                  su_vidx;            /* cached video component, -1 if none */
  int                  su_aidx;            /* cached audio component (Opus), -1 if none */
  struct th_pktref_queue su_agop;          /* the last audio packets */
  unsigned             su_agop_n;
  struct th_pktref_queue su_gop;           /* video packets since the last keyframe */
  unsigned             su_gop_n;
  size_t               su_gop_bytes;
  int                  su_gop_key;         /* su_gop starts with a keyframe */
  int64_t              su_key0;            /* when the first keyframe arrived (make before break: the pipeline settles) */
  int                  su_idr_seen;        /* IDR pictures in the stream */
  unsigned             su_i_noidr;         /* I pictures which are no IDR pictures */
} whep_sub_t;

typedef struct whep_ctl_msg {
  TAILQ_ENTRY(whep_ctl_msg) cm_link;
  char                     *cm_text;
} whep_ctl_msg_t;

typedef struct whep_session {
  TAILQ_ENTRY(whep_session) ws_link;
  char                 ws_id[WHEP_ID_SIZE];
  char                *ws_username;
  char                *ws_channel;      /* last tuned channel name (log) */
  char                *ws_peer;
  char                *ws_ua;
  access_t            *ws_access;       /* copy of the creator's access */
  char                *ws_ticket;       /* the ticket the session was created with, kept alive */
  int64_t              ws_ticket_ext;   /* its last extension (whep_thread) */
  int                  ws_pc;
  int                  ws_dc;           /* control DataChannel, -1 if none */
  int                  ws_dc_offered;   /* the offer has a data m-line (set before the peer runs) */
  htsmsg_t            *ws_start_pend;   /* the last start event (its audio, timeline events) for a control
                                           channel which is not there yet (ws_mutex) */
  int64_t              ws_start_pend_since; /* the media waits for them until WHEP_EV_HOLD after this (the
                                               start, or the connection if it comes later) */
  int64_t              ws_connected_at;  /* the first connection: an offered control channel which is not
                                            open WHEP_EV_HOLD after it is not waited for any more (ws_mutex) */
  int                  ws_in_list;

  tvh_mutex_t          ws_mutex;          /* protects everything below */
  tvh_cond_t           ws_cond;           /* gathering finished */
  int                  ws_closing;        /* teardown wanted */
  int                  ws_gathered;
  int                  ws_connected;      /* was connected once */
  rtcState             ws_state;
  int64_t              ws_created;
  int64_t              ws_disconnected;   /* since when, 0 if not */

  whep_track_t         ws_video;          /* the active video track: H.264/H.265, or MPV (swapped with ws_vother) */
  whep_track_t         ws_vother;         /* the video track of the other format (MPV or H.264/H.265) */
  int                  ws_vmpv;           /* ws_video is the MPV track */
  int                  ws_have_mpv;       /* the offer has an MPV m-line */
  int                  ws_mpv_pt;
  int                  ws_pick_mpv;       /* whep_pick_profile: the video is passed through as MPV */
  int                  ws_pick_explicit;  /* whep_pick_profile: the profile is the client's choice */
  int                  ws_pick_bwtc;      /* ... the video is transcoded for the bandwidth */
  int                  ws_pick_vneed;     /* whep_pick_profile: the client cannot take the source video as it is */
  int                  ws_pick_src_video; /* whep_pick_profile: the source video type */
  int                  ws_pick_novideo;   /* whep_pick_profile: the source is known to have no video (recording) */
  int                  ws_pick_atc_ok;    /* whep_pick_profile: the profile has an audio encoder */
  whep_track_t         ws_mp2t;           /* MP2T track (subtitles, teletext), tr -1 if not offered */
  int                  ws_have_mp2t;
  int                  ws_mp2t_pt;
  whep_tsmux_t         ws_tsm;            /* the contained streams of the mini transport stream */
  int64_t              ws_pcr_last;       /* 90 kHz timeline of the last PCR */
  whep_track_t         ws_audio;          /* audio m-line 0 (initial exchange) */
  whep_track_t         ws_aux[WHEP_MAX_ATR - 1];  /* audio m-lines added by renegotiation */
  int                  ws_naud;           /* audio m-lines (ws_audio first), 0 if none */
  int                  ws_cap_reneg;      /* client announced "renegotiation" in hello */
  int                  ws_reneg_req;      /* a new offer is wanted (audio stream set changed) */
  int                  ws_reneg_sent;     /* offer in flight (the answer is awaited) */
  int64_t              ws_reneg_when;     /* when the offer was sent / the last attempt was made */
  int                  ws_reneg_done;     /* an answer has been committed: m-lines map to streams by description */
  int                  ws_reneg_n;        /* offers sent */
  int                  ws_retune;         /* restart the active subscription (the early start limits the audio streams, timeshift opt-in) */
  char                 ws_aud_sig[320];   /* audio streams the last offer was made for */
  int                 *ws_oldh;           /* superseded libdatachannel handles of re-described tracks */
  int                  ws_noldh, ws_aoldh;
  int                  ws_have_video_pt;  /* offer contains H264/H265 */
  int                  ws_vcodec;         /* codec of the video track in this epoch: SCT_H264 or SCT_HEVC */
  int                  ws_vpt264, ws_vpt265; /* payload types of the answer's video m-line (0: not offered) */
  char                 ws_vfmtp264[256], ws_vfmtp265[256];
  int                  ws_pick_vcodec;    /* whep_pick_profile: the video codec of the pick */
  int                  ws_vpkt;           /* codec the video packetizer is set up for (0: none yet) */
  int                  ws_vremb;          /* video m-line: goog-remb offered */
  uint32_t             ws_vssrc;
  char                 ws_vcname[64];
  int                  ws_have_audio_pt;  /* offer contains Opus */
  int                  ws_video_key;      /* a keyframe has been sent */
  int                  ws_have_base;
  int64_t              ws_base_pts;
  int64_t              ws_vdelay;         /* video: pts - dts of the first frame */
  /* common media timeline (90 kHz ticks) of both tracks: tl = tl_base + (pts - base_pts) */
  int64_t              ws_tl_base;
  int64_t              ws_tl_last;        /* highest timeline value sent */
  int64_t              ws_mono0;          /* monotonic time of timeline 0 */
  int64_t              ws_lat;            /* passed through: common presentation latency of both tracks (us) */
  int                  ws_lat_valid;
  int                  ws_pace_q;         /* packets wait for their media time: whep_thread flushes them */
  int                  ws_pace_logged;
  int64_t              ws_pace_peak;      /* deepest queue of the burst in progress (us) */
  int                  ws_spread_logged;  /* chunked source logged */
  int64_t              ws_gate;           /* mono time of the first packet held until the other track has arrived (0: none) */
  uint8_t             *ws_vheader;        /* SPS/PPS from stream start */
  size_t               ws_vheader_len;

  /* H.264 sources without IDR pictures (non-IDR I pictures as random access
   * points): the I pictures are rewritten into IDR pictures, browsers do not
   * start decoding otherwise */
  int                  ws_idr_rewrite;    /* h264_idr_rewrite flag (default on) */
  h264_idr_t          *ws_idr;
  int                  ws_idr_need_key;   /* PLI/FIR received (atomic) */
  int                  ws_idr_logged;
  int                  ws_idr_off;        /* gave up, plain passthrough */
  unsigned             ws_idr_failed;
  unsigned             ws_idr_conv0;      /* conversions before the current channel */
  int                  ws_drop_b;         /* h264_drop_b: no B pictures (decoders without reordering) */

  /* video transcoding for clients which cannot decode B frames */
  int                  ws_bframes_ok;     /* the client decodes B frames */
  int                  ws_playout_max;    /* playout-delay maximum of the video (ms) */
  int                  ws_noanchor;       /* test: SRs of libdatachannel (last sent packet) */
  int                  ws_noeq;           /* test: no A/V delay equalization */
  int                  ws_seg_first_log;  /* trace the first video unit of the segment */
  int                  ws_noahold;        /* test: no wait for the audio of the cached GOP */
  int                  ws_early;          /* early start (globalheaders): first video + first audio only */
  int                  ws_audio_first;    /* audio may start before the first video keyframe */
  int                  ws_standby_ok;     /* subscribe before the connection is up, cache the GOP */
  int                  ws_vtc;            /* video is transcoded in this epoch */
  int                  ws_bdet;           /* 1: detecting B frames in passthrough */
  unsigned             ws_bdet_aus, ws_bdet_i;
  int64_t              ws_bdet_start;
  int                  ws_switch_tc;      /* B frames found: switch to the transcode profile */

  /* bandwidth estimation and adaptation (whep_bwe_tick()) */
  whep_bwe_t           ws_bwe;
  tvh_mutex_t          ws_bwe_mutex;      /* ws_bwe: the feedback arrives in a libdatachannel thread */
  int                  ws_bwe_on;         /* transport-wide feedback or REMB negotiated */
  int                  ws_twcc_tr;        /* the track with the transport-wide sequence numbers, -1 */
  int                  ws_remb_ok;
  int64_t              ws_bwe_tick;
  uint64_t             ws_bwe_vbytes;     /* video bytes at ws_bwe_vprev */
  int64_t              ws_bwe_vprev;
  int64_t              ws_bwe_vbps;       /* video bitrate sent in passthrough (smoothed) */
  int64_t              ws_bwe_src_bps;    /* the same of this subscription, 0 not measured yet */
  const whep_sub_t    *ws_bwe_ssub;       /* the subscription of ws_bwe_sbytes */
  uint64_t             ws_bwe_sbytes;     /* its bytes before the profile chain at ws_bwe_vprev */
  int64_t              ws_bwe_sin_bps;    /* its bitrate before the profile chain, all streams (smoothed) */
  int                  ws_bwe_sin_n;      /* samples of it */
  int64_t              ws_bwe_abps;       /* audio bitrate sent, all m-lines (smoothed) */
  int64_t              ws_bwe_asrc_bps;   /* the same, kept while only one audio stream is offered */
  int                  ws_bwe_aone;       /* only one audio stream is offered (bandwidth adaptation) */
  int64_t              ws_bwe_aoff;       /* since when the adaptation is off again (ws_bwe_aone still set) */
  int                  ws_bwe_tc;         /* video transcoded because of the bandwidth */
  int                  ws_bwe_atc;        /* audio converted to Opus 64k because of the bandwidth */
  int                  ws_bwe_askbps;     /* ... the source audio then (kbit/s, the stream which stays) */
  int                  ws_bwe_vkbps;      /* video encoder target (kbit/s), 0 profile's own */
  int                  ws_bwe_mem;        /* the modes are those of the client's last session (whep_bwe_mem_load()) */
  int                  ws_bwe_req;        /* resubscribe: the profile or its bitrate changed */
  int                  ws_force_new;      /* the next whep_do_tune() makes a new subscription */
  int                  ws_bwe_nom;        /* nominal (maximum) video bitrate of the encoder profile (kbit/s) */
  int                  ws_bwe_vaapi;      /* the encoder is VAAPI (else libx264/libx265); the bitrate changes with a new subscription */
  int                  ws_bwe_novaapi;    /* the VAAPI encoder does not open: passthrough only */
  int                  ws_bwe_cqp;        /* the device has constant QP only: our own rate control by QP and size */
  int                  ws_bwe_roi;        /* ... and the QP follows by a ROI QP offset (no new encoder) */
  int                  ws_bwe_qp;         /* constant QP target of the encoder (0: not set) */
  int                  ws_bwe_h;          /* height override of the encoder (0: the source's) */
  int                  ws_bwe_srch;       /* height of the video of this epoch */
  int                  ws_bwe_fullh;      /* height of the source video (not reduced) */
  int64_t              ws_bwe_cprev;      /* 1 s measurement window of the encoded bitrate */
  uint64_t             ws_bwe_cbytes;
  int                  ws_bwe_kmeas;      /* encoded video bitrate of the last window (kbit/s) */
  int                  ws_bwe_over;       /* windows over the target at the highest QP */
  int64_t              ws_bwe_lowqp;      /* since when the QP is low at a reduced size */
  int64_t              ws_bwe_low, ws_bwe_high, ws_bwe_alow, ws_bwe_ahigh;
  int64_t              ws_bwe_dlow;       /* since when the transcoded video wants a step down */
  int64_t              ws_bwe_reinit, ws_bwe_up, ws_bwe_uok, ws_bwe_evt;
  int64_t              ws_bwe_uhold;      /* the estimate carries a step up for that long before it is made */
  int64_t              ws_bwe_upt, ws_bwe_downt;  /* the last step up / down */
  int64_t              ws_bwe_cong;       /* whep_bwe_t.cong_us: the last overuse with congestion */
  int64_t              ws_bwe_lossy;      /* the last tick with a loss over 2 % */
  int                  ws_bwe_ovh[13];    /* whep_bwe_t.overuses of the last 13 ticks (3 s) */
  unsigned             ws_bwe_ovi;
  int64_t              ws_bwe_seek;       /* the last seek of the client (recording or timeshift) */
  int                  ws_bwe_ologged;    /* overuses logged */
  int64_t              ws_bwe_olog;
  int64_t              ws_bwe_est_min, ws_bwe_est_max, ws_bwe_est;
  unsigned             ws_bwe_switches, ws_bwe_reinits, ws_bwe_aswitches;
  int64_t              ws_pli_last;       /* last forced keyframe */
  char                 ws_profile[48];

  /* control channel */
  TAILQ_HEAD(, whep_ctl_msg) ws_ctlq;
  int                  ws_ctl_n;
  descramble_info_t    ws_di_sent;        /* last descramble event sent (epoch) */
  int                  ws_di_have;
  int64_t              ws_di_last;        /* mono time of it */
  int                  ws_ctl_busy;       /* processed by the housekeeping thread */
  whep_acodec_t        ws_ac[WA_NUM];     /* audio formats of the offer */
  int                  ws_xkind;          /* audio format to transcode to (WA_*), -1 none */
  char                 ws_alang[4];       /* preferred audio language ("" none) */
  int                  ws_aindex;         /* audio stream chosen by the client for this source, -1 none */
  int                  ws_apid;           /* its PID (another service of the channel has its own indices) */
  char                 ws_aclang[4];      /* its language (PIDs are local to a mux) */
  uint8_t              ws_aatype;         /* its audio type (es_audio_type) */
  char                 ws_pbuf[64];       /* name of a stream profile (whep_pick_profile) */
  char                *ws_tune_pro;       /* profile of the client's last channel tune, NULL automatic; global_lock */
  int                  ws_tune_ts;        /* its timeshift: 1 on, -1 off, 0 the session option; global_lock */

  /* current subscription (epoch) */
  int                  ws_active;         /* deliver streaming messages */
  int                  ws_sub_failed;     /* NOSTART/EXIT: release it */
  int                  ws_fail_back;      /* ... and activate the zap-back subscription (fallback without audio) */
  int                  ws_cap_status;     /* client announced "status" in hello: subscription status events */
  char                 ws_status_key[160];/* last status event (see whep_dc_event_status()) */
  int64_t              ws_status_last;
  uint32_t             ws_epoch;
  int                  ws_eof_pend;       /* recording: the end is sent when the packets queued are out */
  uint32_t             ws_eof_epoch;      /* ... in this epoch */
  int64_t              ws_eof_pos;
  int                  ws_eof_nomedia;
  char                 ws_chuuid[UUID_HEX_SIZE];
  int                  ws_src_audio;
  int                  ws_transcode;
  int64_t              ws_nosub_since;    /* 0 if subscribed */
  int64_t              ws_signal_last;

  whep_sub_t          *ws_cur;           /* active subscription (feeds the tracks) */
  whep_sub_t          *ws_standby;       /* subscribed before the connection is up: activated then */
  whep_sub_t          *ws_activating;    /* a prepared one taken by whep_do_tune(), no longer listed, not yet active */
  int                  ws_activate_req;  /* connection is up: activate ws_standby */
  whep_sub_t          *ws_next;          /* make before break: the new subscription runs next to ws_cur until its first keyframe */
  int64_t              ws_next_since;
  int                  ws_next_ready;    /* ws_next has a keyframe (and audio) cached: switch now */
  int                  ws_next_sw;       /* ws_next replaces the passthrough video (switch_tc) */
  TAILQ_HEAD(, whep_sub) ws_preps;       /* prepared subscriptions (not active) */
  int                  ws_replay_n;      /* GOP replay in progress: packets, 0 if not */
  int                  ws_replay_i;
  int64_t              ws_replay_tl;     /* timeline of the last replayed packet */
  int                  ws_mbb;           /* the subscription takes over from a running one (make before break) */
  int                  ws_mbb_feed;      /* the cached packets of the new subscription are fed: no lag samples */
  int                  ws_vdelay_set;

  /* timeshift of the active subscription: pause, seek and trick play */
  int                  ws_ts_on;          /* session option: subscriptions get a timeshift buffer */
  int                  ws_ts;             /* the active subscription has one */
  int                  ws_speed;          /* effective speed in percent: 0 paused, 100 normal, < 0 reverse */
  int                  ws_rate;           /* |speed| (100 when paused) */
  int                  ws_dir;            /* 1 forward, -1 reverse */
  int                  ws_trick;          /* only key frames arrive (reverse, > 400 %): each one starts the decoder */
  int                  ws_in_burst;       /* the buffer is flushed after the return to live */
  int                  ws_base_video;     /* the time base of the segment is a video frame */
  int                  ws_seg_video;      /* new time base: set by the video (not by the audio) */
  int64_t              ws_burst_tl;
  int                  ws_burst_ev;       /* the timeline event of the burst is sent */
  int64_t              ws_hold_until;     /* the packets of a new segment wait until then (timeline event first) */
  int64_t              ws_pos;            /* position of the last frame sent (ms, stream time), PTS_UNSET unknown */
  int64_t              ws_ts_start;       /* buffer start/end (ms, stream time), PTS_UNSET unknown */
  int64_t              ws_ts_end;
  int64_t              ws_ts_rshift;      /* shift as the reader sees it (ms) */
  int                  ws_ts_full;
  int64_t              ws_ts_event_last;
  struct {
    int64_t            id;
    int                kind;              /* WHEP_PEND_* */
    int                speed;             /* WHEP_PEND_SPEED: the speed asked for, or WHEP_PEND_ANY */
    int64_t            when;
  }                    ws_pend[WHEP_TS_PEND_MAX];
  int                  ws_npend;
} whep_session_t;

TAILQ_HEAD(whep_session_queue, whep_session);

static int   whep_reneg_due(const whep_session_t *ws);
static char *whep_local_description(int pc);

/* audio m-line i (0: the one of the initial exchange) */
static inline whep_track_t *
whep_atr(whep_session_t *ws, int i)
{
  return i == 0 ? &ws->ws_audio : &ws->ws_aux[i - 1];
}

static inline const whep_track_t *
whep_atr_c(const whep_session_t *ws, int i)
{
  return i == 0 ? &ws->ws_audio : &ws->ws_aux[i - 1];
}

#define WHEP_FOREACH_ATR(ws, t, i) \
  for (i = 0; i < (ws)->ws_naud && ((t = whep_atr(ws, i)) != NULL); i++)

/* no stream is assigned to any audio m-line */
static void
whep_audio_unassign(whep_session_t *ws)
{
  whep_track_t *t;
  int i;

  ws->ws_audio.es_index = -1;
  WHEP_FOREACH_ATR(ws, t, i)
    t->es_index = -1;
}

static void whep_queue_free(whep_track_t *t);

static void
whep_audio_queues_free(whep_session_t *ws)
{
  whep_track_t *t;
  int i;

  WHEP_FOREACH_ATR(ws, t, i)
    whep_queue_free(t);
  whep_queue_free(&ws->ws_mp2t);
}

/* the audio m-lines which are fed */
static int
whep_audio_active(whep_session_t *ws)
{
  whep_track_t *t;
  int i;

  WHEP_FOREACH_ATR(ws, t, i)
    if (t->es_index >= 0 && t->tr >= 0 && rtcIsOpen(t->tr))
      return 1;
  return 0;
}

/* the audio m-line the video is equalized against: the first fed one */
static whep_track_t *
whep_audio_ref(whep_session_t *ws)
{
  whep_track_t *t;
  int i;

  WHEP_FOREACH_ATR(ws, t, i)
    if (t->es_index >= 0 && t->tr >= 0 && t->lag_valid)
      return t;
  return &ws->ws_audio;
}

/* the first audio m-line which the client takes and which is fed (ws_audio first: the stream of the
 * "audio" command), NULL if none */
static const whep_track_t *
whep_audio_primary(const whep_session_t *ws)
{
  const whep_track_t *t;
  int i;

  for (i = 0; i < ws->ws_naud; i++) {
    t = whep_atr_c(ws, i);
    if (t->want && t->es_index >= 0 && t->tr >= 0)
      return t;
  }
  return NULL;
}

/* default of the per session h264_idr_rewrite flag; a client can override it
 * with the h264_idr_rewrite=0|1 query argument of the POST request */
static int                      whep_idr_rewrite_default = 1;
static tvh_mutex_t              whep_mutex;
static tvh_cond_t               whep_cond;
static struct whep_session_queue whep_sessions;
static pthread_t                whep_tid;
static int                      whep_running;
static int                      whep_exit;
static int                      whep_kick;

static const char *
whep_state2str(rtcState state)
{
  switch (state) {
  case RTC_NEW:          return "new";
  case RTC_CONNECTING:   return "connecting";
  case RTC_CONNECTED:    return "connected";
  case RTC_DISCONNECTED: return "disconnected";
  case RTC_FAILED:       return "failed";
  case RTC_CLOSED:       return "closed";
  }
  return "?";
}

/*
 * May be called with ws_mutex held, so it does not take whep_mutex (lock
 * order whep_mutex -> ws_mutex): a wakeup lost in the tiny window before the
 * housekeeping thread waits is caught by its 500 ms poll.
 */
static void
whep_wakeup(void)
{
  __atomic_store_n(&whep_kick, 1, __ATOMIC_RELEASE);
  tvh_cond_signal(&whep_cond, 0);
}

static void
whep_session_close_req(whep_session_t *ws, const char *reason)
{
  int first;

  tvh_mutex_lock(&ws->ws_mutex);
  first = !ws->ws_closing;
  ws->ws_closing = 1;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (first) {
    tvhtrace(LS_WEBRTC, "whep: session %s: close requested (%s)", ws->ws_id, reason);
    whep_wakeup();
  }
}

/* libdatachannel callbacks ------------------------------------------ */

static void
whep_cb_state(int pc, rtcState state, void *ptr)
{
  whep_session_t *ws = ptr;
  int close_req = 0, wake = 0;

  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_state = state;
  tvhtrace(LS_WEBRTC, "whep: session %s: state %s", ws->ws_id, whep_state2str(state));
  switch (state) {
  case RTC_CONNECTED:
    if (!ws->ws_connected)
      ws->ws_connected_at = getmonoclock();
    ws->ws_connected = 1;
    ws->ws_disconnected = 0;
    if (ws->ws_start_pend)
      ws->ws_start_pend_since = getmonoclock();   /* the control channel opens after the connection */
    if (ws->ws_standby) {
      /* the media of the standby subscription is cached: replay it */
      ws->ws_activate_req = 1;
      wake = 1;
    }
    break;
  case RTC_DISCONNECTED:
    ws->ws_disconnected = getmonoclock();
    break;
  case RTC_FAILED:
  case RTC_CLOSED:
    close_req = 1;
    break;
  default:
    break;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (wake)
    whep_wakeup();
  if (close_req)
    whep_session_close_req(ws, whep_state2str(state));
}

static void
whep_cb_gathering(int pc, rtcGatheringState state, void *ptr)
{
  whep_session_t *ws = ptr;

  if (state != RTC_GATHERING_COMPLETE)
    return;
  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_gathered = 1;
  tvh_cond_signal(&ws->ws_cond, 1);
  tvh_mutex_unlock(&ws->ws_mutex);
}

/* control channel: events and callbacks ------------------------------ */

/* ws_mutex must be held */
static void
whep_dc_send_str(whep_session_t *ws, const char *str)
{
  if (ws->ws_dc < 0)
    return;
  if (rtcSendMessage(ws->ws_dc, str, -1) < 0)
    tvhtrace(LS_WEBRTC, "whep: session %s: control send failed: %s", ws->ws_id, str);
  else
    tvhtrace(LS_WEBRTC, "whep: session %s: control tx: %s", ws->ws_id, str);
}

/*
 * ws_mutex must be held: the start event (first) and the audio, timeline, eof and stop events which
 * follow it. Before the offered control channel is there they wait for it (the start of a recording may
 * not wait that long), only the ones of the last start.
 */
static void
whep_dc_send_start(whep_session_t *ws, const char *str, int first)
{
  if (ws->ws_dc >= 0 || !ws->ws_dc_offered) {
    whep_dc_send_str(ws, str);
    return;
  }
  if (first) {
    htsmsg_destroy(ws->ws_start_pend);
    ws->ws_start_pend = htsmsg_create_list();
    ws->ws_start_pend_since = getmonoclock();
  }
  if (ws->ws_start_pend)
    htsmsg_add_str(ws->ws_start_pend, NULL, str);
}

static int whep_queued(whep_session_t *ws);

/* ws_mutex must be held: the offered control channel is not open WHEP_EV_HOLD after the connection,
   the client is taken as one which does not use it (its events stay queued for a late open) */
static int
whep_dc_given_up(const whep_session_t *ws, int64_t now)
{
  return ws->ws_connected && now - ws->ws_connected_at >= WHEP_EV_HOLD;
}

/* ws_mutex must be held: the media waits for the start / timeline events queued for the control channel */
static int
whep_ev_pending(const whep_session_t *ws, int64_t now)
{
  return ws->ws_start_pend && now - ws->ws_start_pend_since < WHEP_EV_HOLD &&
         !whep_dc_given_up(ws, now);
}

/* ws_mutex must be held */
static void
whep_dc_send_msg(whep_session_t *ws, htsmsg_t *m)
{
  char *str = htsmsg_json_serialize_to_str(m, 0);

  if (str) {
    whep_dc_send_str(ws, str);
    free(str);
  }
  htsmsg_destroy(m);
}

static htsmsg_t *whep_ctl_reply_new(int64_t id, int has_id, int ok, const char *error);

extern const char *_htsp_get_subscription_status(int smcode);

/*
 * Control event "status": progress of the subscription of the current tune, the
 * counterpart of the HTSP subscriptionStatus / subscriptionGrace messages
 * (status: the text of those, subscriptionError: the HTSP error name,
 * graceTimeout in seconds). progress is true while the server is still working
 * on it (tuning, grace period, descrambler / tuner / source retry: the client
 * keeps waiting), false when it gave up (a "stop" event with reason "error"
 * follows). Identical messages are sent once (grace: once a second).
 * ws_mutex must be held.
 */
static void
whep_dc_event_status(whep_session_t *ws, const char *status, int code, int grace, int progress)
{
  htsmsg_t *m;
  const char *err = code ? _htsp_get_subscription_status(code) : NULL;
  char key[160];
  int64_t now = getmonoclock();

  if (!ws->ws_cap_status)
    return;

  snprintf(key, sizeof(key), "%s|%d|%d|%u", status, code, progress, ws->ws_epoch);
  if (!strcmp(key, ws->ws_status_key) && (grace < 0 || now - ws->ws_status_last < 1000000))
    return;
  strlcpy(ws->ws_status_key, key, sizeof(ws->ws_status_key));
  ws->ws_status_last = now;
  m = htsmsg_create_map();
  htsmsg_add_str(m, "type", "status");
  htsmsg_add_u32(m, "epoch", ws->ws_epoch);
  htsmsg_add_str(m, "status", status);
  if (err)
    htsmsg_add_str(m, "subscriptionError", err);
  if (code)
    htsmsg_add_str(m, "text", streaming_code2txt(code));
  if (grace >= 0)
    htsmsg_add_u32(m, "graceTimeout", grace);
  htsmsg_add_bool(m, "progress", progress);
  tvhinfo(LS_WEBRTC, "whep: session %s: subscription status: %s%s%s%s", ws->ws_id, status,
          err ? " " : "", err ?: "", progress ? " (waiting)" : " (given up)");
  whep_dc_send_msg(ws, m);
}

/* the TSS_* flags of a service status message, progress as in whep_dc_event_status() */
static void
whep_dc_event_service_status(whep_session_t *ws, int tss)
{
  if (tss & TSS_PACKETS)
    whep_dc_event_status(ws, "packets", 0, -1, 1);
  else if (tss & TSS_NO_DESCRAMBLER)
    whep_dc_event_status(ws, "noDescrambler", SM_CODE_NO_DESCRAMBLER, -1, 1);
  else if (tss & TSS_NO_ACCESS)
    whep_dc_event_status(ws, "scrambled", SM_CODE_NO_ACCESS, -1, 1);
  else if (tss & TSS_TIMEOUT)
    whep_dc_event_status(ws, "noInput", SM_CODE_NO_INPUT, -1, 1);
  else if (tss & (TSS_TUNING | TSS_GRACEPERIOD))
    whep_dc_event_status(ws, (tss & TSS_TUNING) ? "tuning" : "grace", 0, -1, 1);
}

/*
 * The media of the session stopped. reason is a code: "client" (stop by the
 * client), "codec-change" (the server restarts the stream with another
 * video codec chain), "source-reconfigured" (the source changed its
 * streams, a new start follows), "source-stopped", "no-media", "error";
 * text is for humans.
 */
static void
whep_dc_event_stop(whep_session_t *ws, const char *reason, const char *text)
{
  htsmsg_t *m = htsmsg_create_map();
  char *str;

  htsmsg_add_str(m, "type", "stop");
  htsmsg_add_str(m, "reason", reason);
  htsmsg_add_str(m, "text", text ?: reason);
  str = htsmsg_json_serialize_to_str(m, 0);
  htsmsg_destroy(m);
  if (str)
    whep_dc_send_start(ws, str, 0);     /* a start waiting for the control channel is followed by it */
  free(str);
}

static void
whep_cb_dc_message(int dc, const char *message, int size, void *ptr)
{
  whep_session_t *ws = ptr;
  whep_ctl_msg_t *cm;
  size_t len = size < 0 ? strlen(message) : (size_t)size;
  int drop;

  if (len == 0 || len > WHEP_CTL_MAX_SIZE)
    return;
  tvh_mutex_lock(&ws->ws_mutex);
  drop = ws->ws_closing || ws->ws_ctl_n >= WHEP_CTL_MAX_QUEUE;
  if (!drop) {
    cm = tvh_malloc(sizeof(*cm));
    cm->cm_text = tvh_malloc(len + 1);
    memcpy(cm->cm_text, message, len);
    cm->cm_text[len] = '\0';
    TAILQ_INSERT_TAIL(&ws->ws_ctlq, cm, cm_link);
    ws->ws_ctl_n++;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (drop)
    tvhwarn(LS_WEBRTC, "whep: session %s: control message dropped (queue full)", ws->ws_id);
  else
    whep_wakeup();
}

static void
whep_cb_datachannel(int pc, int dc, void *ptr)
{
  whep_session_t *ws = ptr;
  char label[64];
  int ok = 0;

  if (rtcGetDataChannelLabel(dc, label, sizeof(label)) < 0 ||
      strcmp(label, WHEP_CTL_LABEL)) {
    tvhinfo(LS_WEBRTC, "whep: session %s: ignoring DataChannel '%s'", ws->ws_id, label);
    rtcDeleteDataChannel(dc);
    return;
  }
  tvh_mutex_lock(&ws->ws_mutex);
  if (ws->ws_dc < 0) {
    ws->ws_dc = dc;
    ok = 1;
    if (ws->ws_start_pend) {
      /* the start which came before the channel, before any later event */
      htsmsg_field_t *f;
      const char *str;

      HTSMSG_FOREACH(f, ws->ws_start_pend)
        if ((str = htsmsg_field_get_str(f)) != NULL)
          whep_dc_send_str(ws, str);
      htsmsg_destroy(ws->ws_start_pend);
      ws->ws_start_pend = NULL;
      if (whep_queued(ws)) {
        ws->ws_pace_q = 1;      /* the media held for them follows */
        whep_wakeup();
      }
    }
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (!ok) {
    rtcDeleteDataChannel(dc);
    return;
  }
  rtcSetUserPointer(dc, ws);
  rtcSetMessageCallback(dc, whep_cb_dc_message);
  tvhinfo(LS_WEBRTC, "whep: session %s: control DataChannel opened", ws->ws_id);
}

/* media ------------------------------------------------------------- */

static int
whep_h264_scan(const uint8_t *p, size_t len, int *sps, int *pps)
{
  size_t i;
  int nal;

  *sps = *pps = 0;
  for (i = 0; i + 3 < len; i++) {
    if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 1) {
      nal = p[i+3] & 0x1f;
      if (nal == 7)
        *sps = 1;
      else if (nal == 8)
        *pps = 1;
      else if (nal == 1 || nal == 5)
        break;
      i += 3;
    }
  }
  return *sps && *pps;
}

/* 1 if the access unit starts with an IDR slice (the first slice NAL decides) */
static int
whep_h264_is_idr(const uint8_t *p, size_t len)
{
  size_t i;
  int nal;

  for (i = 0; i + 3 < len; i++)
    if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 1) {
      nal = p[i+3] & 0x1f;
      if (nal == 5)
        return 1;
      if (nal == 1)
        return 0;
      i += 3;
    }
  return 0;
}

/* H.265: parameter sets (SPS and PPS) in the access unit */
static int
whep_hevc_scan(const uint8_t *p, size_t len)
{
  size_t i;
  int nal, sps = 0, pps = 0;

  for (i = 0; i + 4 < len; i++) {
    if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 1) {
      nal = (p[i+3] >> 1) & 0x3f;
      if (nal == 33)
        sps = 1;
      else if (nal == 34)
        pps = 1;
      else if (nal < 32)
        break;
      i += 3;
    }
  }
  return sps && pps;
}

/* 1 if the first slice of the access unit is a random access point (BLA, IDR, CRA) */
static int
whep_hevc_is_irap(const uint8_t *p, size_t len)
{
  size_t i;
  int nal;

  for (i = 0; i + 4 < len; i++)
    if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 1) {
      nal = (p[i+3] >> 1) & 0x3f;
      if (nal < 32)
        return nal >= 16 && nal <= 21;
      i += 3;
    }
  return 0;
}

/* B frame cache ------------------------------------------------------ */

typedef struct {
  char    uuid[UUID_HEX_SIZE];
  int     bframes;
  int64_t when;
} whep_bc_t;

static whep_bc_t   whep_bcache[WHEP_BCACHE_SIZE];
static tvh_mutex_t whep_bcache_mutex;

/* 1 B frames, 0 none, -1 unknown */
static int
whep_bcache_get(const char *uuid)
{
  int i, r = -1;

  tvh_mutex_lock(&whep_bcache_mutex);
  for (i = 0; i < WHEP_BCACHE_SIZE; i++)
    if (whep_bcache[i].when && !strcmp(whep_bcache[i].uuid, uuid)) {
      if (getmonoclock() - whep_bcache[i].when < WHEP_BCACHE_TTL)
        r = whep_bcache[i].bframes;
      break;
    }
  tvh_mutex_unlock(&whep_bcache_mutex);
  return r;
}

static void
whep_bcache_set(const char *uuid, int bframes)
{
  int i, slot = 0;
  int64_t oldest = INT64_MAX;

  tvh_mutex_lock(&whep_bcache_mutex);
  for (i = 0; i < WHEP_BCACHE_SIZE; i++) {
    if (whep_bcache[i].when && !strcmp(whep_bcache[i].uuid, uuid)) {
      slot = i;
      break;
    }
    if (whep_bcache[i].when < oldest) {
      oldest = whep_bcache[i].when;
      slot = i;
    }
  }
  strlcpy(whep_bcache[slot].uuid, uuid, sizeof(whep_bcache[slot].uuid));
  whep_bcache[slot].bframes = bframes;
  whep_bcache[slot].when = getmonoclock();
  tvh_mutex_unlock(&whep_bcache_mutex);
}

/*
 * B frame detection on the passthrough video: B slices in the first
 * seconds. Streams without B frames are cached as such as well.
 */
static void
whep_bdet_note(whep_session_t *ws, int st)
{
  int64_t now = getmonoclock();

  if (ws->ws_bframes_ok) {
    ws->ws_bdet = 0;           /* the hello with the bframes capability came meanwhile */
    return;
  }
  if (st < 0)
    return;
  if (ws->ws_bdet_aus++ == 0)
    ws->ws_bdet_start = now;
  if (st == 2)
    ws->ws_bdet_i++;
  if (st == 1) {
    ws->ws_bdet = 0;
    whep_bcache_set(ws->ws_chuuid, 1);
    tvhinfo(LS_WEBRTC, "whep: session %s: channel %s uses B frames (after %u pictures), "
            "client cannot decode them: switching to video transcoding",
            ws->ws_id, ws->ws_chuuid, ws->ws_bdet_aus);
    ws->ws_switch_tc = 1;
    whep_wakeup();
  } else if (ws->ws_bdet_aus >= 30 &&
             (ws->ws_bdet_i >= 2 || now - ws->ws_bdet_start >= 2000000)) {
    ws->ws_bdet = 0;
    whep_bcache_set(ws->ws_chuuid, 0);
    tvhinfo(LS_WEBRTC, "whep: session %s: channel %s has no B frames (%u pictures checked)",
            ws->ws_id, ws->ws_chuuid, ws->ws_bdet_aus);
  }
}

/* H.264: B slices in the access unit */
static void
whep_bdet(whep_session_t *ws, const uint8_t *data, size_t len)
{
  whep_bdet_note(ws, h264_au_slice_type(data, len));
}

/*
 * A reordered picture (needs a decoder which reorders): H.264 B slices,
 * for H.265 a presentation time after the decoding time (low delay B slices
 * of hevc encoders are no problem).
 */
static int
whep_pkt_is_b(int vcodec, const th_pkt_t *pkt)
{
  if (vcodec == SCT_HEVC)
    return pkt->pkt_pts != PTS_UNSET && pkt->pkt_dts != PTS_UNSET &&
           pkt->pkt_pts > pkt->pkt_dts;
  return pkt->v.pkt_frametype == PKT_B_FRAME;
}

/*
 * timeline event: from the timeline position "from_tl" (90 kHz) on, the timeline is
 * pts0 + ... : source time (90 kHz) = pts0 + timeline * rate/100 * dir (see the WHEP doc)
 */
static void
whep_timeline_event(whep_session_t *ws, int64_t from_tl)
{
  char ev[256];

  snprintf(ev, sizeof(ev), "{\"type\":\"timeline\",\"epoch\":%u,\"from_tl\":%"PRId64","
           "\"pts0\":%"PRId64",\"rate\":%d,\"dir\":%d}", ws->ws_epoch, from_tl,
           ws->ws_base_pts - ws->ws_dir * ws->ws_tl_base * ws->ws_rate / 100,
           ws->ws_rate, ws->ws_dir);
  whep_dc_send_start(ws, ev, 0);
}

/*
 * New time base for the first frame of a new subscription. One timeline for
 * both tracks (video 90 kHz, audio scaled from the same ticks). It
 * continues after the last timestamp sent: at least one frame (40 ms)
 * later, or as much later as wall clock time has passed, so that the RTP
 * time keeps tracking real time across the switch.
 */
static void
whep_rebase(whep_session_t *ws, int64_t headroom)
{
  int64_t now = getmonoclock(), tl;

  if (ws->ws_mono0 == 0) {
    ws->ws_mono0 = now;
    ws->ws_tl_base = 0;
  } else {
    tl = (now - ws->ws_mono0) * 9 / 100;
    ws->ws_tl_base = MAX(tl, ws->ws_tl_last + 3600 + headroom);
  }
  ws->ws_video.lag_valid = 0;
  ws->ws_video.epoch_frames = 0;
  {
    whep_track_t *at;
    int ai;

    WHEP_FOREACH_ATR(ws, at, ai) {
      at->lag_valid = 0;
      at->epoch_frames = 0;
    }
  }
  ws->ws_lat_valid = 0;
  ws->ws_gate = 0;
  whep_timeline_event(ws, ws->ws_tl_base);
  ws->ws_hold_until = getmonoclock() + WHEP_TL_HOLD;
}

static uint32_t
whep_track_ts(whep_session_t *ws, whep_track_t *t, int64_t pts, int64_t *tl)
{
  /* trick play: the media time runs faster (rate > 100) or backwards, the timeline always forward */
  *tl = ws->ws_tl_base + (ws->ws_rate == 100 ? (pts - ws->ws_base_pts) * ws->ws_dir :
                          (pts - ws->ws_base_pts) * ws->ws_dir * 100 / ws->ws_rate);
  return t->rtp_off + (uint32_t)(*tl * (int64_t)t->clock / 90000);
}

/*
 * RTCP sender reports of both tracks describe ONE mapping timeline <-> wall
 * clock: the timeline position tl is presented at ws_mono0 + tl (a constant
 * common latency changes nothing for the receiver's lip sync; a mapping which
 * follows the measured lags would jump while the lags settle after the start
 * and the receiver's SR history would be wrong for tens of seconds),
 * independent of when the packets of the track are actually sent
 * (libdatachannel would stamp the SR with the last sent packet, which is
 * wrong as soon as the tracks are sent at different offsets from the
 * presentation time, e.g. video running seconds ahead of audio in the mux).
 * The anchor is renewed when the RTP offset, clock or latency change.
 */
static void
whep_anchor(whep_session_t *ws, whep_track_t *t)
{
  int64_t tl = ws->ws_tl_base, lat;
  int tc = ws->ws_transcode || ws->ws_vtc;
  uint32_t rtp;

  lat = tc ? 0 : ws->ws_lat_valid ? ws->ws_lat : 0;
  if (ws->ws_noanchor)
    return;
  if (t->an_valid && t->an_off == t->rtp_off && t->an_clock == t->clock && t->an_lat == lat)
    return;
  rtp = t->rtp_off + (uint32_t)(tl * (int64_t)t->clock / 90000);
  if (rtcSetTrackSrAnchor(t->tr, rtp, ws->ws_mono0 + tl * 100 / 9 + lat, t->clock) < 0)
    return;
  tvhtrace(LS_WEBRTC, "whep: session %s: SR anchor %s rtp %u ntp(mono) %"PRId64" us clock %d lat %"PRId64" us (now %"PRId64")",
           ws->ws_id, t == &ws->ws_video ? "video" : "audio", rtp,
           ws->ws_mono0 + tl * 100 / 9 + lat, t->clock, lat, getmonoclock());
  t->an_valid = 1;
  t->an_off = t->rtp_off;
  t->an_clock = t->clock;
  t->an_lat = lat;
}

static void
whep_queue_free(whep_track_t *t)
{
  whep_pend_t *pp;

  while ((pp = t->q_head) != NULL) {
    t->q_head = pp->pp_next;
    free(pp);
  }
  t->q_tail = NULL;
}

static void
whep_send_now(whep_session_t *ws, whep_track_t *t, int64_t pts, int64_t tl,
              uint32_t ts, int32_t off, const uint8_t *data, size_t len)
{
  int r;

  whep_anchor(ws, t);
  if (t == &ws->ws_video && (ws->ws_vmpv || ws->ws_bframes_ok) && t->pts_id <= 0) {
    /*
     * RFC 2250 / 6184 / 7798: the presentation time, without the PTS
     * extension (on the timeline, scaled like it); only for receivers which
     * reorder (browsers drop pictures with older timestamps and get no B
     * pictures, their PTS - DTS stays ws_vdelay)
     */
    int64_t d = (int64_t)off - ws->ws_vdelay;

    if (ws->ws_rate > 0)
      d = d * ws->ws_dir * 100 / ws->ws_rate;
    ts += (uint32_t)d;
  }
  rtcSetTrackRtpTimestamp(t->tr, ts);
  if (t->pts_id > 0) {
    /* PTS - DTS of the frame: one byte header extension, 24 bit signed, big endian */
    uint8_t b[3];

    off = MINMAX(off, -0x800000, 0x7fffff);
    b[0] = (off >> 16) & 0xff;
    b[1] = (off >> 8) & 0xff;
    b[2] = off & 0xff;
    rtcSetTrackRtpExtension(t->tr, t->pts_id, b, 3);
    tvhtrace(LS_WEBRTC, "whep: session %s: video frame ts %u pts-dts %d", ws->ws_id, ts, off);
  }
  if (t == &ws->ws_mp2t) {
    /* RFC 2250 2: whole TS packets, up to 7 per RTP packet; the marker bit marks a discontinuity */
    size_t off, n;

    rtcSetTrackRtpPayloadType(t->tr, ws->ws_mp2t_pt);
    r = 0;
    for (off = 0; off < len && r >= 0; off += n) {
      n = MIN(len - off, 7 * WHEP_TS_PACKET);
      rtcSetTrackRtpMarker(t->tr, off == 0 && t->epoch_frames == 0);
      r = rtcSendMessage(t->tr, (const char *)data + off, (int)n);
    }
  } else if (t == &ws->ws_video && ws->ws_vmpv) {
    rtcSetTrackRtpPayloadType(t->tr, ws->ws_mpv_pt);
    r = whep_mpv_packetize(data, len, WHEP_AMTU, whep_mpv_send, (void *)(intptr_t)t->tr);
  } else if (t != &ws->ws_video && t->akind >= 0) {
    rtcSetTrackRtpPayloadType(t->tr, ws->ws_ac[t->akind].pt);
    r = whep_apacketize(t->tr, t->akind, data, len, t->epoch_frames == 0);
  } else {
    r = rtcSendMessage(t->tr, (const char *)data, (int)len);
  }
  if (r < 0) {
    tvhtrace(LS_WEBRTC, "whep: session %s: send failed on track %d (%d)",
             ws->ws_id, t->tr, r);
    return;
  }
  if (t->epoch_frames++ == 0)
    tvhinfo(LS_WEBRTC, "whep: session %s: first %s packet: pts %"PRId64" ts %u "
            "timeline %"PRId64" (pts+%"PRId64" ms) sent at mono %"PRId64" ms lag %"PRId64" ms",
            ws->ws_id, t == &ws->ws_video ? "video" : "audio", pts, ts, tl,
            (tl - pts) / 90, getmonoclock() / 1000, t->lag / 1000);
  if (tl > ws->ws_tl_last)
    ws->ws_tl_last = tl;
  if (t == &ws->ws_video || ws->ws_video.es_index < 0)
    ws->ws_pos = pts / 90;
  if ((t->frames & 127) == 0)
    tvhdebug(LS_WEBRTC, "whep: session %s: %s sent %"PRId64" ms behind the timeline "
             "(arrival lag %"PRId64" ms, max arrival gap %"PRId64" ms)", ws->ws_id,
             t == &ws->ws_video ? "video" : "audio",
             (getmonoclock() - (ws->ws_mono0 + tl * 100 / 9)) / 1000, t->lag / 1000,
             t->gap_max / 1000);
  if ((t->frames & 127) == 0)
    t->gap_max = 0;
  t->frames++;
  t->bytes += len;
}

/* ws_mutex held: packets wait in a queue (A/V pacing) */
static int
whep_queued(whep_session_t *ws)
{
  int i;

  if (ws->ws_video.q_head || ws->ws_mp2t.q_head)
    return 1;
  for (i = 0; i < ws->ws_naud; i++)
    if (whep_atr(ws, i)->q_head)
      return 1;
  return 0;
}

/* send the packets which are due; returns the number of tracks with packets still queued */
static int
whep_flush(whep_session_t *ws)
{
  whep_track_t *tt[WHEP_MAX_ATR + 2];
  int64_t now = getmonoclock();
  whep_pend_t *pp;
  int i, n = 0, left = 0;

  tt[n++] = &ws->ws_video;
  tt[n++] = &ws->ws_mp2t;
  for (i = 0; i < ws->ws_naud; i++)
    tt[n++] = whep_atr(ws, i);
  for (i = 0; i < n; i++)
    while ((pp = tt[i]->q_head) != NULL && pp->pp_due <= now && !whep_ev_pending(ws, now)) {
      tt[i]->q_head = pp->pp_next;
      if (tt[i]->q_head == NULL)
        tt[i]->q_tail = NULL;
      whep_send_now(ws, tt[i], pp->pp_pts, pp->pp_tl, pp->pp_ts, pp->pp_off,
                    pp->pp_data, pp->pp_len);
      free(pp);
    }
  for (i = 0; i < n; i++)
    if (tt[i]->q_head)
      left++;
  if (!left && ws->ws_pace_peak) {
    if (!ws->ws_pace_logged && ws->ws_pace_peak > 2 * WHEP_PACE_MAX) {
      ws->ws_pace_logged = 1;
      tvhinfo(LS_WEBRTC, "whep: session %s: the source delivers in bursts: paced a burst of %"PRId64" ms by its media time",
              ws->ws_id, ws->ws_pace_peak / 1000);
    }
    ws->ws_pace_peak = 0;
  }
  return left;
}

/* queue a packet to be sent at "due" (never before the packets queued already) */
static void
whep_enqueue(whep_session_t *ws, whep_track_t *t, int64_t due, int64_t pts, int64_t tl,
             uint32_t ts, int32_t off, const uint8_t *data, size_t len)
{
  whep_pend_t *pp;

  if (t->q_tail)
    due = MAX(due, t->q_due_last);   /* not behind the deadline of packets discarded already */
  t->q_due_last = due;
  if (tl > ws->ws_tl_last)
    ws->ws_tl_last = tl;     /* the burst and the next segment continue behind the queued packets */
  pp = tvh_malloc(sizeof(*pp) + len);
  pp->pp_next = NULL;
  pp->pp_due = due;
  pp->pp_pts = pts;
  pp->pp_tl = tl;
  pp->pp_ts = ts;
  pp->pp_off = off;
  pp->pp_len = len;
  memcpy(pp->pp_data, data, len);
  if (t->q_tail)
    t->q_tail->pp_next = pp;
  else
    t->q_head = pp;
  t->q_tail = pp;
}

/* replay / burst packet: sent now, or queued behind the hold of the timeline event */
static void
whep_send_or_hold(whep_session_t *ws, whep_track_t *t, int64_t pts, int64_t tl,
                  uint32_t ts, int32_t off, const uint8_t *data, size_t len)
{
  int64_t now = getmonoclock();

  if (ws->ws_hold_until > now || t->q_head || whep_ev_pending(ws, now)) {
    whep_enqueue(ws, t, ws->ws_hold_until, pts, tl, ts, off, data, len);
    ws->ws_pace_q = 1;
  } else
    whep_send_now(ws, t, pts, tl, ts, off, data, len);
}

/* the lag of the other track is known now: set the due times of the packets held for it */
static void
whep_regate(whep_session_t *ws, whep_track_t *g, whep_track_t *o)
{
  whep_pend_t *pp;
  int64_t due, prev = 0;

  ws->ws_gate = 0;
  for (pp = g->q_head; pp; pp = pp->pp_next) {
    due = ws->ws_mono0 + pp->pp_tl * 100 / 9 + MAX(g->lag + g->jit, o->lag + o->jit);
    due = MAX(MAX(due, prev), ws->ws_hold_until);
    pp->pp_due = prev = due;
  }
  if (prev)
    g->q_due_last = prev;
}

/*
 * Audio and video are sent with the same RTP time <-> wall clock relation
 * (libdatachannel stamps the RTCP sender reports with the time of sending),
 * but the transcoders delay the tracks differently. The lag of each track
 * behind the common timeline is measured (minimum filter) and the faster
 * track is held back by the difference.
 */
static void whep_drain(whep_session_t *ws);

static void
whep_send(whep_session_t *ws, whep_track_t *t, int64_t pts, int32_t off,
          const uint8_t *data, size_t len)
{
  whep_track_t *o = t == &ws->ws_video ? whep_audio_ref(ws) : &ws->ws_video;
  int64_t now = getmonoclock(), tl, sample, delay = 0;
  uint32_t ts = whep_track_ts(ws, t, pts, &tl);
  int tc = ws->ws_transcode || ws->ws_vtc;

  /*
   * Segment defined by the video: from_tl is the timeline position of its first
   * frame; audio units from before it (the audio of the same source is
   * earlier by up to ~100 ms) are not sent. The audio of the segment starts at
   * from_tl or later, so the timeline event describes all media of the segment.
   */
  if (t != &ws->ws_video && ws->ws_base_video && tl < ws->ws_tl_base)
    return;
  /*
   * A new transcoder starts with a burst of Opus silence frames (3 bytes) which run ahead of the real time:
   * sent at once, they fill the receiver's audio buffer with up to a second which it then takes seconds to
   * play out (audio late against the video, settling slowly). One frame is enough to set the lag; the
   * rest of the burst is dropped, the receiver conceals the gap.
   */
  if (t != &ws->ws_video && tc && len <= 3 && t->lag_valid && t->last_arrival && now - ws->ws_mono0 < 500000 &&
      now - t->last_arrival < 3000)
    return;
  if (t->lag_valid && (int32_t)(ts - t->rtp_prev) < 0)
    return; /* would go back in time (audio before the video key frame) */
  t->rtp_prev = ts;
  t->last_tl = tl;
  if (t->last_arrival && now - t->last_arrival > t->gap_max)
    t->gap_max = now - t->last_arrival;
  t->last_arrival = now;

  sample = now - (ws->ws_mono0 + tl * 100 / 9);
  if (t->lag_valid && now - t->lag_ref_t >= ms2mono(500)) {
    t->lag_ref = t->lag;
    t->lag_ref_t = now;
  }
  if (t->pace && !t->q_head && sample >= t->lag - WHEP_PACE_MAX)
    t->pace = 0;
  if (ws->ws_mbb_feed && t->lag_valid) {
    /* cached packet of the new subscription: it says nothing about the lag */
  } else if (!t->lag_valid) {
    t->lag = sample;
    t->lag_valid = 1;
    t->jit = 0;
    t->pace = 0;
    t->lag_ref = sample;
    t->lag_ref_t = now;
  } else if (sample < t->lag) {
    /*
     * Arrival ahead of real time by more than the jitter allowance: a burst of
     * a source which is not paced (an HLS segment at once). The lag stays, the
     * packets leave at their media time (see below) instead of at line rate.
     */
    if (sample < t->lag_ref - WHEP_PACE_MAX && !ws->ws_mbb_feed) {
      if (!t->pace)
        t->pace_t = now;
      t->pace = 1;
    }
    if (!t->pace) {
      t->lag = sample;
    } else {
      /* a source which stays ahead (not just in bursts) is caught up with: 6 % */
      t->lag = MAX(sample, t->lag - (now - t->pace_t) / 16);
      t->pace_t = now;
    }
  } else {
    t->lag += (sample - t->lag) / 64;
  }
  /*
   * Arrival spread: how far behind the lag (the earliest arrival) packets
   * come. A source delivering in chunks (ffmpeg remuxing an HLS stream
   * hands over a second at once) has a spread of the chunk length; its
   * packets would leave in bursts of the chunk at line rate, which routers
   * and Wi-Fi drop. They are held to lag + spread instead (below).
   */
  if (!ws->ws_mbb_feed) {
    if (now - t->spr_t >= WHEP_SPREAD_WIN) {
      t->spr_prev = t->spr_cur;
      t->spr_cur = 0;
      t->spr_t = now;
    }
    if (sample - t->lag > t->spr_cur)
      t->spr_cur = sample - t->lag;
  }
  /*
   * The transcoders deliver in bursts (audio 100 ms at once). The packets
   * are paced to their timeline position + lag + the recent burst size
   * instead of being sent in the burst: the receiver sees an even stream and
   * keeps its jitter buffer (and, through A/V sync, the other track's) small.
   */
  if (ws->ws_mbb_feed) {
    /* keep it */
  } else if (!tc)
    t->jit = 0;
  else if (sample - t->lag > t->jit)
    t->jit = MIN(sample - t->lag, WHEP_PACE_MAX);
  else
    t->jit -= t->jit / 128;
  /* passed through: the common presentation latency of the SRs is the larger of the two lags (> 20 ms hysteresis) */
  if (!tc) {
    int64_t lat = (o->tr >= 0 && o->es_index >= 0 && o->lag_valid &&
                   now - o->last_arrival < 1000000) ? MAX(t->lag, o->lag) : t->lag;
    if (!ws->ws_lat_valid || llabs(lat - ws->ws_lat) > 20000) {
      ws->ws_lat = lat;
      ws->ws_lat_valid = 1;
    }
  }
  /*
   * The first track waits for the first packet of the other one (up to 3 s):
   * sending it at once and delaying it by seconds when the other track shows up
   * would stall the picture, and the receiver would take the A/V sync from
   * the wrong start.
   */
  if (tc && !ws->ws_noeq && o->tr >= 0 && o->es_index >= 0) {
    if (!o->lag_valid && (ws->ws_gate == 0 || now - ws->ws_gate < WHEP_GATE_MAX)) {
      if (ws->ws_gate == 0)
        ws->ws_gate = now;
      whep_enqueue(ws, t, ws->ws_gate + WHEP_GATE_MAX, pts, tl, ts, off, data, len);
      return;
    }
    if (ws->ws_gate && o->q_head && t->lag_valid && o->lag_valid)
      whep_regate(ws, o, t);
  }
  /* both tracks are sent at timeline time + the larger of the two lags */
  if (!ws->ws_noeq && o->tr >= 0 && o->es_index >= 0 && o->lag_valid &&
      now - o->last_arrival < 1000000)
    delay = MIN(MAX(ws->ws_mono0 + tl * 100 / 9 + MAX(t->lag + t->jit, o->lag + o->jit) - now, 0),
                tc ? WHEP_MAX_EQ_DELAY_TC : WHEP_MAX_EQ_DELAY);

  /* a bursty source: held to the media time, up to WHEP_PACE_DEEP_MAX behind the arrival (the other track on the same clock) */
  if (t->pace) {
    int64_t lg = t->lag + t->jit, d;

    if (!ws->ws_noeq && o->tr >= 0 && o->es_index >= 0 && o->lag_valid &&
        now - o->last_arrival < WHEP_PACE_DEEP_MAX)
      lg = MAX(lg, o->lag + o->jit);
    d = ws->ws_mono0 + tl * 100 / 9 + lg - now;
    if (d > WHEP_PACE_DEEP_MAX) {
      /* longer than the limit: what is queued goes out, the lag follows the arrival */
      whep_drain(ws);
      t->lag = sample;
      if (o->lag_valid && o->lag > t->lag)
        o->lag = t->lag;
      d = 0;
    }
    if (d > 2000) {
      ws->ws_pace_q = 1;
      ws->ws_pace_peak = MAX(ws->ws_pace_peak, d);
    }
    delay = MAX(delay, d);
  }
  /* a chunked source (passed through): every packet at media time + lag + spread, both tracks on one clock */
  if (!tc && !ws->ws_mbb_feed) {
    int64_t spr = MAX(t->spr_cur, t->spr_prev), lg = t->lag, d;

    if (!ws->ws_noeq && o->tr >= 0 && o->es_index >= 0 && o->lag_valid &&
        now - o->last_arrival < 1000000) {
      spr = MAX(spr, MAX(o->spr_cur, o->spr_prev));
      lg = MAX(lg, o->lag);
    }
    if (spr > WHEP_PACE_MAX && spr < WHEP_PACE_DEEP_MAX) {
      d = ws->ws_mono0 + tl * 100 / 9 + lg + spr - now;
      if (d > 2000) {
        if (!ws->ws_spread_logged) {
          ws->ws_spread_logged = 1;
          tvhinfo(LS_WEBRTC, "whep: session %s: the source delivers in chunks of %"PRId64" ms: "
                  "packets held to their media time", ws->ws_id, spr / 1000);
        }
        delay = MAX(delay, MIN(d, WHEP_PACE_DEEP_MAX));
      }
    }
  }
  if (ws->ws_hold_until > now)
    delay = MAX(delay, ws->ws_hold_until - now);
  if (delay < 2000 && t->q_head == NULL && !whep_ev_pending(ws, now))
    whep_send_now(ws, t, pts, tl, ts, off, data, len);
  else {
    whep_enqueue(ws, t, now + delay, pts, tl, ts, off, data, len);
    ws->ws_pace_q = 1;           /* the housekeeping sends it when it is due */
  }
}

/*
 * Packet of a cached GOP: the frames before the last one get a timeline
 * 1 ms apart, ending at ws_replay_tl ("now"). The receiver decodes them
 * back to back and shows the last one at once instead of playing the cached
 * second in real time. No A/V equalization for these.
 */
static void
whep_send_replay(whep_session_t *ws, whep_track_t *t, int64_t pts, int32_t off,
                 const uint8_t *data, size_t len)
{
  int64_t tl = ws->ws_replay_tl -
               (int64_t)(ws->ws_replay_n - 1 - ws->ws_replay_i) * WHEP_REPLAY_STEP;
  uint32_t ts = t->rtp_off + (uint32_t)(tl * (int64_t)t->clock / 90000);

  t->rtp_prev = ts;
  t->last_arrival = getmonoclock();
  whep_send_or_hold(ws, t, pts, tl, ts, off, data, len);
}

/* ------------------------------------------------------------------ */
/* Timeshift: pause, seek, trick play                                  */
/* ------------------------------------------------------------------ */

/* requests waiting for the answer of the timeshift reader; ws_mutex must be held */
static int
whep_pend_add(whep_session_t *ws, int64_t id, int kind, int speed)
{
  if (ws->ws_npend >= WHEP_TS_PEND_MAX)
    return -1;
  ws->ws_pend[ws->ws_npend].id = id;
  ws->ws_pend[ws->ws_npend].kind = kind;
  ws->ws_pend[ws->ws_npend].speed = speed;
  ws->ws_pend[ws->ws_npend].when = getmonoclock();
  ws->ws_npend++;
  return 0;
}

static void
whep_pend_del(whep_session_t *ws, int i)
{
  memmove(&ws->ws_pend[i], &ws->ws_pend[i + 1], (ws->ws_npend - i - 1) * sizeof(ws->ws_pend[0]));
  ws->ws_npend--;
}

/*
 * Removes the oldest speed request if the speed can be the answer to it; returns 1 if so.
 * The timeshift reader answers each request with the speed asked for, with 100 for 1x and
 * above while live, with 0 for a reverse without a buffer. Its own changes at the end or the
 * start of the buffer are marked (TIMESHIFT_SPEED_AUTO) and never come here.
 */
static int
whep_pend_take_speed(whep_session_t *ws, int speed, int64_t *id)
{
  int i, asked;

  for (i = 0; i < ws->ws_npend; i++)
    if (ws->ws_pend[i].kind == WHEP_PEND_SPEED) {
      asked = ws->ws_pend[i].speed;
      if (asked != WHEP_PEND_ANY && speed != asked &&
          !(asked >= 100 && speed == 100) && !(asked < 0 && speed == 0))
        return 0;
      *id = ws->ws_pend[i].id;
      whep_pend_del(ws, i);
      return 1;
    }
  return 0;
}

/* removes the oldest seek or live request; returns its kind or 0 */
static int
whep_pend_take_skip(whep_session_t *ws, int64_t *id)
{
  int i, kind;

  for (i = 0; i < ws->ws_npend; i++)
    if (ws->ws_pend[i].kind == WHEP_PEND_SKIP || ws->ws_pend[i].kind == WHEP_PEND_LIVE) {
      *id = ws->ws_pend[i].id;
      kind = ws->ws_pend[i].kind;
      whep_pend_del(ws, i);
      return kind;
    }
  return 0;
}

/* answer all waiting requests with an error */
static void
whep_pend_fail(whep_session_t *ws, const char *err)
{
  while (ws->ws_npend > 0) {
    whep_dc_send_msg(ws, whep_ctl_reply_new(ws->ws_pend[0].id, 1, 0, err));
    whep_pend_del(ws, 0);
  }
}

static int
whep_pend_due(whep_session_t *ws, int64_t now)
{
  return ws->ws_npend > 0 && ws->ws_pend[0].when + WHEP_TS_PEND_TIMEOUT <= now;
}

static void
whep_pend_expire(whep_session_t *ws, int64_t now)
{
  while (whep_pend_due(ws, now)) {
    whep_dc_send_msg(ws, whep_ctl_reply_new(ws->ws_pend[0].id, 1, 0, "timeout"));
    whep_pend_del(ws, 0);
  }
}

static void
whep_ms_json(char *buf, size_t size, int64_t ms)
{
  if (ms == PTS_UNSET)
    strlcpy(buf, "null", size);
  else
    snprintf(buf, size, "%"PRId64, ms);
}

/*
 * The timeshift event: buffer start/end and the position of the frame being
 * sent (ms, stream time), the time behind live and the speed. At most once a
 * second unless forced.
 */
static int64_t
whep_ts_shift(whep_session_t *ws)
{
  return (ws->ws_ts_end != PTS_UNSET && ws->ws_pos != PTS_UNSET) ?
           MAX(ws->ws_ts_end - ws->ws_pos, 0) : ws->ws_ts_rshift;
}

/* the viewer is paused, in trick play or well behind live: no parallel subscription can take over */
static int
whep_ts_away(whep_session_t *ws)
{
  return ws->ws_trick || (ws->ws_ts && (ws->ws_speed != 100 || whep_ts_shift(ws) > 4000));
}

#define WHEP_BWE_SEEK_HOLD 5000000      /* us: no bandwidth switch after a seek */

/*
 * ws_mutex held: no bandwidth switch now, for live TV, timeshift and recordings alike: a request
 * of the client waits for its answer (it would be lost with the old subscription), paused or in
 * trick play, or seeks come (e.g. fast forward by seeks; each restarts the stream). Where the
 * mechanics differ: a recording restarts at its position once its reader has taken the commands;
 * a live subscription is replaced at live only, and a step up (up) not while its timeshift buffer
 * holds history (the replacement starts a buffer of its own: the viewer could not rewind past it).
 */
static int
whep_bwe_away(whep_session_t *ws, int up)
{
  const whep_sub_t *su = ws->ws_cur;

  if (ws->ws_npend > 0 || ws->ws_trick || (ws->ws_ts && ws->ws_speed != 100) ||
      (ws->ws_bwe_seek && getmonoclock() - ws->ws_bwe_seek < WHEP_BWE_SEEK_HOLD))
    return 1;
  if (su && su->su_rec)
    return whep_rec_cmd_busy(su->su_rec, 1, 0) || whep_rec_cmd_busy(su->su_rec, 0, 100);
  return ws->ws_ts && (whep_ts_shift(ws) > 4000 ||
                       (up && ws->ws_ts_start != PTS_UNSET && ws->ws_ts_end != PTS_UNSET &&
                        ws->ws_ts_end - ws->ws_ts_start > 4000));
}

static void
whep_ts_event(whep_session_t *ws, int force)
{
  int64_t now = getmonoclock(), shift;
  char st[24], en[24], po[24], out[256];

  if (!ws->ws_ts || ws->ws_dc < 0)
    return;
  if (!force && now - ws->ws_ts_event_last < WHEP_TS_EVENT_INTERVAL)
    return;
  ws->ws_ts_event_last = now;
  shift = whep_ts_shift(ws);
  whep_ms_json(st, sizeof(st), ws->ws_ts_start);
  whep_ms_json(en, sizeof(en), ws->ws_ts_end);
  whep_ms_json(po, sizeof(po), ws->ws_pos);
  snprintf(out, sizeof(out),
           "{\"type\":\"timeshift\",\"start\":%s,\"end\":%s,\"shift\":%"PRId64
           ",\"full\":%s,\"pos\":%s,\"speed\":%d}",
           st, en, shift, ws->ws_ts_full ? "true" : "false", po, ws->ws_speed);
  whep_dc_send_str(ws, out);
}

/* status of the timeshift reader (ms of 90 kHz ticks) */
static void
whep_ts_set_status(whep_session_t *ws, const timeshift_status_t *ts)
{
  ws->ws_ts_start = ts->pts_start == PTS_UNSET ? PTS_UNSET : ts->pts_start / 90;
  ws->ws_ts_end = ts->pts_end == PTS_UNSET ? PTS_UNSET : ts->pts_end / 90;
  ws->ws_ts_rshift = ts->shift / 90;
  ws->ws_ts_full = ts->full;
}

/* a new time base for the next frame (after a pause, speed change or seek) */
static void
whep_segment(whep_session_t *ws, int reset_key)
{
  ws->ws_have_base = 0;
  ws->ws_seg_video = ws->ws_video.es_index >= 0;
  ws->ws_seg_first_log = 1;
  if (reset_key) {
    ws->ws_video_key = 0;
    ws->ws_vdelay_set = 0;
    h264_idr_reset(ws->ws_idr);
    __atomic_store_n(&ws->ws_idr_need_key, 0, __ATOMIC_RELAXED);
  }
}

/* send everything which is held back for the A/V equalization */
static void
whep_drain(whep_session_t *ws)
{
  whep_track_t *tt[WHEP_MAX_ATR + 2];
  whep_pend_t *pp;
  int i, n = 0;

  tt[n++] = &ws->ws_video;
  tt[n++] = &ws->ws_mp2t;
  for (i = 0; i < ws->ws_naud; i++)
    tt[n++] = whep_atr(ws, i);
  for (i = 0; i < n; i++)
    while ((pp = tt[i]->q_head) != NULL) {
      tt[i]->q_head = pp->pp_next;
      if (tt[i]->q_head == NULL)
        tt[i]->q_tail = NULL;
      whep_send_now(ws, tt[i], pp->pp_pts, pp->pp_tl, pp->pp_ts, pp->pp_off,
                    pp->pp_data, pp->pp_len);
      free(pp);
    }
}

/*
 * Frames of the rest of the buffer after the return to live: 1 ms apart in
 * the timeline, so that the receiver shows the picture of the live edge at
 * once (like the replay of a cached GOP).
 */
static void
whep_send_burst(whep_session_t *ws, whep_track_t *t, int64_t pts, int32_t off,
                const uint8_t *data, size_t len, int dur)
{
  int64_t tl = ws->ws_burst_tl;
  uint32_t ts = t->rtp_off + (uint32_t)(tl * (int64_t)t->clock / 90000);

  if (!ws->ws_burst_ev) {
    /*
     * The frames are 1 ms apart on the timeline but a frame duration apart in
     * the source: a timeline segment which runs at the corresponding rate
     * (source time = pts0 + timeline * rate / 100) keeps the mapping exact.
     * The live frames after the burst start the next segment.
     */
    char ev[256];
    int rate;

    dur = dur > 0 ? dur : 3600;
    rate = (int)MAX(((int64_t)dur * 100 + WHEP_REPLAY_STEP / 2) / WHEP_REPLAY_STEP, 100);
    ws->ws_burst_ev = 1;
    snprintf(ev, sizeof(ev), "{\"type\":\"timeline\",\"epoch\":%u,\"from_tl\":%"PRId64","
             "\"pts0\":%"PRId64",\"rate\":%d,\"dir\":1}", ws->ws_epoch, tl,
             pts - tl * rate / 100, rate);
    whep_dc_send_start(ws, ev, 0);
    ws->ws_hold_until = getmonoclock() + WHEP_TL_HOLD;
  }

  ws->ws_burst_tl += WHEP_REPLAY_STEP;
  t->rtp_prev = ts;
  t->last_arrival = getmonoclock();
  whep_send_or_hold(ws, t, pts, tl, ts, off, data, len);
}

/*
 * Trick play (reverse, and forward above 4x) is decode free: the timeshift reader (or the recording
 * reader) delivers key frames only, one per step, paced by the speed, and each one restarts the
 * decoder (see ws_trick). Every key frame of the media time passed is sent, so the picture rate
 * is the key frame rate times the speed: speed / GOP duration pictures per second (GOP 2 s: 1 at
 * 2x, 2 at 4x, 4 at 8x, 8 at 16x; GOP 0.5 s: 8 at 4x). Measured on a 2 s GOP stream with B frames:
 * -4x 2.0/s, -8x 4.0/s, +8x 4.0/s (the first picture after the change within 1 s). More pictures
 * need decoding (P/B frames depend on the whole chain back to the key frame), which would be
 * transcoding and is not done. Up to 4x forward all frames are sent and the player runs at speed.
 * The first video unit of every segment after a seek, "live" or a speed change is a key frame
 * (traced: "first video unit after the segment change").
 */

/* the speed the timeshift reader plays at (it answers each request, and tells of its own changes) */
static void
whep_ts_speed(whep_session_t *ws, const streaming_message_t *sm)
{
  int64_t id;
  char out[96];
  htsmsg_t *r;
  int speed = sm->sm_code;
  /* a change of the recording reader's own (the end of a trick play) answers no request */
  int own = speed >= WHEP_REC_SPEED_AUTO / 2;

  if (own)
    speed -= WHEP_REC_SPEED_AUTO;
#if ENABLE_TIMESHIFT
  /* nor does one of the timeshift reader's own (the end or the start of the buffer) */
  else if (sm->sm_time == TIMESHIFT_SPEED_AUTO)
    own = 1;
#endif
  if (!own && whep_pend_take_speed(ws, speed, &id)) {
    r = whep_ctl_reply_new(id, 1, 1, NULL);
    htsmsg_add_s32(r, "speed", speed);
    whep_dc_send_msg(ws, r);
  }
  if (speed == ws->ws_speed)
    return;
  tvhinfo(LS_WEBRTC, "whep: session %s: timeshift speed %d -> %d", ws->ws_id, ws->ws_speed, speed);
  whep_drain(ws);
  ws->ws_speed = speed;
  ws->ws_dir = speed < 0 ? -1 : 1;
  ws->ws_rate = speed == 0 ? 100 : (speed < 0 ? -speed : speed);
  ws->ws_trick = speed < 0 || speed > 400;
  whep_segment(ws, 0);
  snprintf(out, sizeof(out), "{\"type\":\"speed\",\"speed\":%d}", speed);
  whep_dc_send_str(ws, out);
  whep_ts_event(ws, 1);
}

/* the timeshift reader moved the play position (seek or return to live) */
static void
whep_ts_skip(whep_session_t *ws, const streaming_skip_t *skip)
{
  int64_t id;
  char out[96];
  htsmsg_t *r;
  int kind = whep_pend_take_skip(ws, &id), has = kind != 0;

  if (skip->type == SMT_SKIP_ERROR) {
    /* no live request is refused unless the reader is live already; without a request (it timed
       out and was answered) nothing is sent */
    if (has)
      whep_dc_send_msg(ws, kind == WHEP_PEND_LIVE ? whep_ctl_reply_new(id, 1, 1, NULL) :
                                                     whep_ctl_reply_new(id, 1, 0, "seek failed"));
    return;
  }
  whep_queue_free(&ws->ws_video);
  whep_audio_queues_free(ws);
  /* an end of the recording at the old position (it may have come after the seek request) */
  ws->ws_eof_pend = 0;
  whep_segment(ws, 1);
  ws->ws_in_burst = 0;
  ws->ws_pos = skip->time / 90;
  whep_ts_set_status(ws, &skip->timeshift);
  tvhinfo(LS_WEBRTC, "whep: session %s: seeked to %"PRId64" ms (buffer %"PRId64"..%"PRId64")",
          ws->ws_id, ws->ws_pos, ws->ws_ts_start, ws->ws_ts_end);
  if (has) {
    r = whep_ctl_reply_new(id, 1, 1, NULL);
    htsmsg_add_s64(r, "pos", ws->ws_pos);
    whep_dc_send_msg(ws, r);
  }
  snprintf(out, sizeof(out), "{\"type\":\"seeked\",\"pos\":%"PRId64"}", ws->ws_pos);
  whep_dc_send_str(ws, out);
  whep_ts_event(ws, 1);
}

/* ------------------------------------------------------------------ */
/* Audio selection                                                     */
/* ------------------------------------------------------------------ */

/* the format which carries the audio stream type, -1 if the offer has none */
static int
whep_akind_for(const whep_session_t *ws, int sct)
{
  switch (sct) {
  case SCT_MPEG2AUDIO: return ws->ws_ac[WA_MPA].offered  ? WA_MPA  : -1;
  case SCT_AC3:        return ws->ws_ac[WA_AC3].offered  ? WA_AC3  : -1;
  case SCT_EAC3:       return ws->ws_ac[WA_EAC3].offered ? WA_EAC3 : -1;
  case SCT_AAC:
  case SCT_MP4A:       /* ADTS frames in both cases */
    return ws->ws_ac[WA_AAC].offered ? WA_AAC : (ws->ws_ac[WA_LATM].offered ? WA_LATM : -1);
  case SCT_OPUS:       return ws->ws_ac[WA_OPUS].offered ? WA_OPUS : -1;
  default:             return -1;
  }
}

/* the format for the stream type on an m-line which accepted the formats of mask (1 << WA_x) */
static int
whep_akind_acked(const whep_session_t *ws, int sct, unsigned mask)
{
  int k = whep_akind_for(ws, sct);

  /* AAC goes out as MPEG4-GENERIC or as MP4A-LATM: the one of the answer */
  if (k == WA_AAC && !(mask & (1U << WA_AAC)) &&
      ws->ws_ac[WA_LATM].offered && (mask & (1U << WA_LATM)))
    k = WA_LATM;
  return k;
}

/* the format of a transcoded audio stream: Opus if offered, AAC otherwise */
static int
whep_xcode_kind(const whep_session_t *ws)
{
  if (ws->ws_ac[WA_OPUS].offered)
    return WA_OPUS;
  if (ws->ws_ac[WA_AAC].offered)
    return WA_AAC;
  if (ws->ws_ac[WA_LATM].offered)
    return WA_LATM;
  return -1;
}

/* language codes: ISO 639-2 B or T ("ger" / "deu"), or 639-1 */
static int
whep_lang_eq(const char *a, const char *b)
{
  return a[0] && b[0] && !strcmp(lang_code_get(a), lang_code_get(b));
}

static const char *
whep_atype_txt(int t)
{
  switch (t) {
  case 1:  return "clean";
  case 2:  return "hearing-impaired";
  case 3:  return "visually-impaired";
  default: return "normal";
  }
}

/* preference rank of a language: the client's language first, then the configured ones */
static int
whep_lang_rank(const whep_session_t *ws, const char *lang)
{
  const char *l = config_get_language(), *e;
  char tok[8];
  int n = 0;

  if (!lang || !lang[0])
    return 0;
  if (whep_lang_eq(ws->ws_alang, lang))
    return 100;
  while (l && *l) {
    e = strchr(l, ',');
    snprintf(tok, sizeof(tok), "%.*s", (int)(e ? MIN(e - l, 7) : MIN(strlen(l), 7)), l);
    if (whep_lang_eq(tok, lang))
      return 50 - n;
    n++;
    l = e ? e + 1 : NULL;
  }
  return 1;
}

/* codec quality of an audio stream type (as a source, native or transcoded) */
static int
whep_audio_rank(int sct)
{
  switch (sct) {
  case SCT_EAC3:       return 6;
  case SCT_AC3:        return 5;
  case SCT_AAC:
  case SCT_MP4A:       return 4;
  case SCT_MPEG2AUDIO: return 3;
  default:             return 1;
  }
}

/* the audio stream the client chose (ws_aindex) when uuid is the playing source, else -1 */
static int
whep_aindex_for(const whep_session_t *ws, const char *uuid)
{
  return ws->ws_cur && !strcmp(ws->ws_chuuid, uuid) ? ws->ws_aindex : -1;
}

/* aindex when the stream has the PID, language and audio type of the chosen one, else -1 */
static int
whep_achosen(const whep_session_t *ws, int aindex, int pid, const char *lang, int atype)
{
  return pid == ws->ws_apid && !strcmp(lang, ws->ws_aclang) && atype == ws->ws_aatype ? aindex : -1;
}

/*
 * Score of an audio stream: the stream the client chose (aindex, the audio
 * command; -1 none), the language (client's, then the configured ones), the
 * type (normal before clean/hearing/visually impaired), a codec the offer
 * carries natively, the codec quality (E-AC-3 > AC-3 > AAC > MP2), the
 * channel count.
 */
static int64_t
whep_audio_score(const whep_session_t *ws, int sct, const char *lang, int atype,
                 int channels, int index, int aindex)
{
  int64_t sc = 0;

  if (aindex >= 0 && index == aindex)
    sc += (int64_t)1 << 40;
  sc += (int64_t)whep_lang_rank(ws, lang) << 24;
  if (atype == 0)
    sc += (int64_t)1 << 20;
  if (whep_akind_for(ws, sct) >= 0)
    sc += (int64_t)1 << 16;
  sc += (int64_t)whep_audio_rank(sct) << 8;
  sc += MINMAX(channels, 0, 8);
  return sc;
}

/* the best audio stream of the source (nothing is disabled, no native check): its codec */
static int
whep_best_audio_type(const whep_session_t *ws, channel_t *ch)
{
  idnode_list_mapping_t *ilm;
  service_t *t;
  elementary_stream_t *es;
  int64_t sc, bsc = -1;
  int type = SCT_NONE, aindex;
  char chuuid[UUID_HEX_SIZE];

  aindex = whep_aindex_for(ws, idnode_uuid_as_str(&ch->ch_id, chuuid));
  LIST_FOREACH(ilm, &ch->ch_services, ilm_in2_link) {
    t = (service_t *)ilm->ilm_in1;
    if (!t->s_enabled)
      continue;
    TAILQ_FOREACH(es, &t->s_components.set_all, es_link)
      if (SCT_ISAUDIO(es->es_type) && !es->es_receiver_mix) {
        sc = whep_audio_score(ws, es->es_type, es->es_lang, es->es_audio_type,
                              es->es_channels, es->es_index,
                              whep_achosen(ws, aindex, es->es_pid, es->es_lang, es->es_audio_type));
        if (sc > bsc) {
          bsc = sc;
          type = es->es_type;
        }
      }
    if (type != SCT_NONE)
      break;      /* the first service with audio, like the profile pick */
  }
  return type;
}

/*
 * The codecs of the audio streams of the enabled services of the channel, SCT_MASK() bits; a
 * service without known streams (not scanned yet) does not count. 0 when one of them has no
 * audio or none has known streams (the scheduler may run that one: whep_start() checks).
 */
static uint32_t
whep_audio_types(channel_t *ch)
{
  idnode_list_mapping_t *ilm;
  service_t *t;
  elementary_stream_t *es;
  uint32_t mask = 0, m;

  LIST_FOREACH(ilm, &ch->ch_services, ilm_in2_link) {
    t = (service_t *)ilm->ilm_in1;
    if (!t->s_enabled || TAILQ_EMPTY(&t->s_components.set_all))
      continue;
    m = 0;
    TAILQ_FOREACH(es, &t->s_components.set_all, es_link)
      if (SCT_ISAUDIO(es->es_type) && !es->es_receiver_mix && es->es_type <= SCT_LAST)
        m |= SCT_MASK(es->es_type);
    if (m == 0)
      return 0;
    mask |= m;
  }
  return mask;
}

/* the codecs of the audio streams of a start message (a recording), SCT_MASK() bits */
static uint32_t
whep_ss_audio_types(const streaming_start_t *ss)
{
  uint32_t mask = 0;
  int i;

  for (i = 0; i < ss->ss_num_components; i++)
    if (SCT_ISAUDIO(ss->ss_components[i].es_type) && !ss->ss_components[i].es_receiver_mix &&
        ss->ss_components[i].es_type <= SCT_LAST)
      mask |= SCT_MASK(ss->ss_components[i].es_type);
  return mask;
}

/*
 * The audio stream to send: the best one by whep_audio_score() among the
 * streams of the (possibly transcoded) source. *kind: its format, -1 when
 * the offer cannot carry it. With log set the candidates are logged.
 */
static const streaming_start_component_t *
whep_audio_pick2(const whep_session_t *ws, const streaming_start_t *ss, int *kind, int log)
{
  const streaming_start_component_t *ssc, *best = NULL;
  int i, k;
  int64_t score, bscore = -1;
  char cand[512] = "";
  size_t n = 0;

  *kind = -1;
  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (ssc->ssc_disabled || !SCT_ISAUDIO(ssc->es_type) || ssc->es_receiver_mix)
      continue;
    k = whep_akind_for(ws, ssc->es_type);
    score = whep_audio_score(ws, ssc->es_type, ssc->es_lang, ssc->es_audio_type,
                             ssc->es_channels, ssc->es_index,
                             whep_achosen(ws, ws->ws_aindex, ssc->es_pid, ssc->es_lang, ssc->es_audio_type));
    if (n < sizeof(cand) - 80)
      tvh_strlcatf(cand, sizeof(cand), n, "%s#%d %s %s %s %dch%s", n ? ", " : "",
                   ssc->es_index, streaming_component_type2txt(ssc->es_type),
                   ssc->es_lang[0] ? ssc->es_lang : "-", whep_atype_txt(ssc->es_audio_type),
                   ssc->es_channels, k < 0 ? " (not in the offer)" : "");
    if (k < 0)
      continue;     /* transcoding happens before: only what the offer carries is left */
    if (score > bscore) {
      bscore = score;
      best = ssc;
      *kind = k;
    }
  }
  if (log)
    tvhinfo(LS_WEBRTC, "whep: session %s: audio candidates: %s", ws->ws_id,
            cand[0] ? cand : "none");
  if (log && best)
    tvhinfo(LS_WEBRTC, "whep: session %s: audio chosen: #%d %s %s %s (language preference '%s')",
            ws->ws_id, best->es_index, streaming_component_type2txt(best->es_type),
            best->es_lang, whep_atype_txt(best->es_audio_type), ws->ws_alang);
  return best;
}

static const streaming_start_component_t *
whep_audio_pick(const whep_session_t *ws, const streaming_start_t *ss, int *kind)
{
  return whep_audio_pick2(ws, ss, kind, 0);
}

/*
 * The best audio stream by score or -1. With su the streams are those of the source of its
 * transcoder: a stream which comes out of the profile (copied or converted, su_aconv / su_aout)
 * in a codec of the offer goes first, the chosen stream and the language preference apply among those.
 */
static int
whep_audio_select_best(const whep_session_t *ws, const whep_sub_t *su, const streaming_start_t *ss)
{
  const streaming_start_component_t *ssc, *best = NULL;
  int64_t sc, bsc = -1;
  int i, out;

  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (ssc->ssc_disabled || !SCT_ISAUDIO(ssc->es_type) || ssc->es_receiver_mix)
      continue;
    sc = whep_audio_score(ws, ssc->es_type, ssc->es_lang, ssc->es_audio_type,
                          ssc->es_channels, ssc->es_index,
                          whep_achosen(ws, ws->ws_aindex, ssc->es_pid, ssc->es_lang, ssc->es_audio_type));
    if (su) {
      out = ssc->es_type <= SCT_LAST && (su->su_aconv & SCT_MASK(ssc->es_type)) ? su->su_aout : ssc->es_type;
      if (whep_akind_for(ws, out) >= 0)
        sc += (int64_t)1 << 41;     /* above the chosen stream: a new profile may convert that one */
    }
    if (sc > bsc) {
      bsc = sc;
      best = ssc;
    }
  }
  return best ? best->es_index : -1;
}

/* transcoder thread (opaque: the whep_sub_t): the audio stream to take first or -1 */
static int
whep_xcode_audio_select(void *opaque, const streaming_start_t *ss)
{
  whep_sub_t *su = opaque;
  int i;

  /* recording: a seek rebuilds the chain, it must deliver the audio streams of the first start */
  if (su->su_rec && su->su_asel)
    return su->su_asel - 1;
  tvh_mutex_lock(&su->su_ws->ws_mutex);   /* hello / audio change the preference */
  i = whep_audio_select_best(su->su_ws, su, ss);
  tvh_mutex_unlock(&su->su_ws->ws_mutex);
  if (su->su_rec)
    su->su_asel = i + 1;
  return i;
}

/*
 * globalheaders thread (early start, after the transcoder): the best audio stream among those the
 * offer carries (the preferred language first among them), the best one when none is
 */
static int
whep_early_audio_select(void *opaque, const streaming_start_t *ss)
{
  whep_session_t *ws = opaque;
  const streaming_start_component_t *ssc;
  int kind, i;

  tvh_mutex_lock(&ws->ws_mutex);
  ssc = whep_audio_pick(ws, ss, &kind);
  i = ssc ? ssc->es_index : whep_audio_select_best(ws, NULL, ss);
  tvh_mutex_unlock(&ws->ws_mutex);
  return i;
}

/* the audio of the start event / the audio event as JSON */
static void
whep_audio_json(const whep_session_t *ws, const whep_track_t *t,
                const streaming_start_component_t *ssc, int kind,
                char *buf, size_t size)
{
  const whep_acodec_t *a = &ws->ws_ac[kind];
  char src[48], cfg[96] = "", hex[40];
  uint8_t asc[8], smc[16];
  int bits, tc;
  size_t n;

  if (ws->ws_src_audio != SCT_NONE &&
      (ws->ws_transcode || ws->ws_src_audio == ssc->es_type))
    snprintf(src, sizeof(src), "\"%s\"", streaming_component_type2txt(ws->ws_src_audio));
  else if (!ws->ws_transcode)
    snprintf(src, sizeof(src), "\"%s\"", streaming_component_type2txt(ssc->es_type));
  else
    strlcpy(src, "null", sizeof(src));
  tc = ws->ws_transcode && (ws->ws_src_audio == SCT_NONE ? 1 : ws->ws_src_audio != ssc->es_type);
  if (kind == WA_AAC || kind == WA_LATM) {
    n = whep_asc(ssc, asc, &bits);
    if (kind == WA_AAC) {
      whep_hex(hex, asc, n);
    } else {
      whep_hex(hex, smc, whep_latm_config(asc, bits, smc));
    }
    snprintf(cfg, sizeof(cfg), ",\"config\":\"%s\"", hex);
  }
  snprintf(buf, size, "{\"mid\":\"%s\",\"codec\":\"%s\",\"payload\":\"%s\",\"source\":%s,\"transcoded\":%s,"
           "\"pt\":%d,\"rate\":%d,\"channels\":%d,\"index\":%d,\"lang\":\"%s\",\"type\":\"%s\",\"ts0\":%u,\"clock\":%u%s}",
           t->mid, whep_akind_name[kind], a->name, src, tc ? "true" : "false", a->pt,
           a->clock, ssc->es_channels ?: (a->chans ?: 2), ssc->es_index, ssc->es_lang,
           whep_atype_txt(ssc->es_audio_type), t->rtp_off, a->clock, cfg);
}

/*
 * Make the stream the audio of the track. The RTP timestamps continue
 * when the clock rate changes with the format.
 */
static void
whep_audio_apply(whep_session_t *ws, whep_track_t *t,
                 const streaming_start_component_t *ssc, int kind)
{
  const whep_acodec_t *a = &ws->ws_ac[kind];

  if (t->frames && (t->akind != kind || t->clock != (uint32_t)a->clock))
    t->rtp_off = t->rtp_prev - (uint32_t)(ws->ws_tl_last * (int64_t)a->clock / 90000);
  t->akind = kind;
  t->clock = a->clock;
  t->es_index = ssc->es_index;
}

/*
 * Audio m-lines and streams
 *
 * Before the first SDP renegotiation (or for a client which does not take
 * part in it) the best stream (whep_audio_pick2) goes to the first audio
 * m-line. The server then offers one sendonly audio m-line per stream; the
 * client accepts the m-lines it wants (recvonly, port != 0) and rejects the
 * rest (port 0 or a=inactive). From then on every accepted m-line is fed
 * with the stream its offer described (whep_audio_assign), found again by
 * language/type/codec when the stream set changes (tune, PMT update), until
 * the next offer/answer has been completed.
 */

/* the sendable audio streams of a start message, best first; returns their number */
static int
whep_audio_list(const whep_session_t *ws, const streaming_start_t *ss,
                const streaming_start_component_t **out, int max)
{
  const streaming_start_component_t *ssc;
  const whep_track_t *pt = NULL;
  int64_t sc[WHEP_MAX_ATR];
  int i, j, n = 0;

  /* bandwidth adaptation (see whep_bwe_tick()): one stream, the one fed, else the best */
  if (ws->ws_bwe_aone) {
    max = MIN(max, 1);
    pt = whep_audio_primary(ws);
  }
  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (ssc->ssc_disabled || !SCT_ISAUDIO(ssc->es_type) || ssc->es_receiver_mix ||
        whep_akind_for(ws, ssc->es_type) < 0)
      continue;
    {
      int64_t score = pt && pt->es_index == ssc->es_index ? INT64_MAX :
                      whep_audio_score(ws, ssc->es_type, ssc->es_lang, ssc->es_audio_type,
                                       ssc->es_channels, ssc->es_index,
                                       whep_achosen(ws, ws->ws_aindex, ssc->es_pid, ssc->es_lang, ssc->es_audio_type));
      for (j = n; j > 0 && sc[j - 1] < score; j--) {
        if (j < max) {
          out[j] = out[j - 1];
          sc[j] = sc[j - 1];
        }
      }
      if (j < max) {
        out[j] = ssc;
        sc[j] = score;
        if (n < max)
          n++;
      }
    }
  }
  return n;
}

/* the streams an offer was made for, as a string (the offer is made again when it changes) */
static void
whep_audio_sig(const whep_session_t *ws, const streaming_start_t *ss, char *sig, size_t size)
{
  const streaming_start_component_t *l[WHEP_MAX_ATR];
  size_t n = 0;
  int i, cnt = whep_audio_list(ws, ss, l, WHEP_MAX_ATR);

  sig[0] = '\0';
  for (i = 0; i < cnt && n + 1 < size; i++)
    tvh_strlcatf(sig, size, n, "%d:%d:%s:%d;", l[i]->es_index, l[i]->es_type,
                 l[i]->es_lang, l[i]->es_audio_type);
}

/* language names (the language itself) for the i= line */
static const char *
whep_lang_name(const char *lang)
{
  static const struct { const char *c; const char *n; } t[] = {
    { "de", "Deutsch" }, { "en", "English" }, { "fr", "Fran\xc3\xa7" "ais" },
    { "it", "Italiano" }, { "es", "Espa\xc3\xb1ol" }, { "pt", "Portugu\xc3\xaas" },
    { "nl", "Nederlands" }, { "pl", "Polski" }, { "tr", "T\xc3\xbc" "rk\xc3\xa7" "e" },
    { "cs", "\xc4\x8c" "e\xc5\xa1tina" }, { "sv", "Svenska" }, { "da", "Dansk" },
    { "no", "Norsk" }, { "fi", "Suomi" }, { "hu", "Magyar" }, { "ru", "\xd0\xa0\xd1\x83\xd1\x81\xd1\x81\xd0\xba\xd0\xb8\xd0\xb9" },
    { "el", "\xce\x95\xce\xbb\xce\xbb\xce\xb7\xce\xbd\xce\xb9\xce\xba\xce\xac" },
  };
  const lang_code_t *lc;
  size_t i;

  if (!lang[0])
    return NULL;
  lc = lang_code_get3(lang);
  if (lc == NULL)
    return lang;
  for (i = 0; i < ARRAY_SIZE(t); i++)
    if (lc->code1 && !strcmp(t[i].c, lc->code1))
      return t[i].n;
  return lc->desc && lc->desc[0] ? lc->desc : lang;
}

/* language tag of the a=lang line (RFC 4566: RFC 5646 tag, the two letter code if there is one) */
static const char *
whep_lang_tag(const char *lang)
{
  const lang_code_t *lc;

  if (!lang[0])
    return NULL;
  lc = lang_code_get3(lang);
  if (lc && lc->code1 && lc->code1[0])
    return lc->code1;
  if (lc && lc->code2t && lc->code2t[0])
    return lc->code2t;
  return lang;
}

static const char *
whep_sct_short(int sct)
{
  switch (sct) {
  case SCT_MPEG2AUDIO: return "MP2";
  case SCT_AAC:
  case SCT_MP4A:       return "AAC";
  default:             return streaming_component_type2txt(sct);
  }
}

/* the media title: "Deutsch (AC3 5.1)", "Deutsch - Audiodeskription (MP2 2.0)" */
static void
whep_audio_title(const streaming_start_component_t *ssc, char *buf, size_t size)
{
  const char *ln = whep_lang_name(ssc->es_lang), *ty = "";
  char lay[16] = "";
  size_t n;

  switch (ssc->es_audio_type) {
  case 1: ty = "Clean Audio"; break;
  case 2: ty = "H\xc3\xb6rgesch\xc3\xa4" "digte"; break;
  case 3: ty = "Audiodeskription"; break;
  default: break;
  }
  switch (ssc->es_channels) {
  case 0:  break;
  case 1:  strlcpy(lay, " 1.0", sizeof(lay)); break;
  case 2:  strlcpy(lay, " 2.0", sizeof(lay)); break;
  case 6:  strlcpy(lay, " 5.1", sizeof(lay)); break;
  case 8:  strlcpy(lay, " 7.1", sizeof(lay)); break;
  default: snprintf(lay, sizeof(lay), " %dch", ssc->es_channels); break;
  }
  if (ln && ty[0])
    n = snprintf(buf, size, "%s - %s", ln, ty);
  else
    n = snprintf(buf, size, "%s", ln ?: (ty[0] ? ty : "Audio"));
  if (n < size)
    snprintf(buf + n, size - n, " (%s%s)", whep_sct_short(ssc->es_type), lay);
}

static void
whep_mdesc_set(whep_mdesc_t *d, const streaming_start_component_t *ssc)
{
  memset(d, 0, sizeof(*d));
  if (ssc == NULL)
    return;
  d->valid = 1;
  d->index = ssc->es_index;
  d->sct = ssc->es_type;
  d->atype = ssc->es_audio_type;
  d->channels = ssc->es_channels;
  strlcpy(d->lang, ssc->es_lang, sizeof(d->lang));
  whep_audio_title(ssc, d->title, sizeof(d->title));
}

/*
 * Whether the component already feeds one of the audio m-lines.
 */
static int
whep_audio_selected(const streaming_start_component_t * const *sel,
                    const streaming_start_component_t *ssc)
{
  int i;

  for (i = 0; i < WHEP_MAX_ATR; i++)
    if (sel[i] == ssc)
      return 1;
  return 0;
}

/* an audio stream of the start message is in a codec of the offer */
static int
whep_audio_sendable(const whep_session_t *ws, const streaming_start_t *ss)
{
  const streaming_start_component_t *ssc;
  int i;

  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (!ssc->ssc_disabled && SCT_ISAUDIO(ssc->es_type) && !ssc->es_receiver_mix &&
        whep_akind_for(ws, ssc->es_type) >= 0)
      return 1;
  }
  return 0;
}

/* an access-rights fallback of profile want is refused (see whep_profile_allowed()) */
static void
whep_profile_refused(whep_session_t *ws, const char *have, const char *want, const char *what)
{
  tvhwarn(LS_WEBRTC, "whep: session %s: the access rights give profile '%s' instead of '%s', "
          "which does not deliver the %s the client needs", ws->ws_id, have, want, what);
}

/*
 * Feed the audio m-lines. ws_mutex must be held. Returns the number of
 * m-lines which are fed; with log set the choice is logged.
 */
static int
whep_audio_assign(whep_session_t *ws, const streaming_start_t *ss, int log)
{
  const streaming_start_component_t *ssc, *sel[WHEP_MAX_ATR] = { NULL };
  int kinds[WHEP_MAX_ATR], oidx[WHEP_MAX_ATR] = { 0 }, okind[WHEP_MAX_ATR] = { 0 };
  whep_track_t *t;
  int i, j, pass, n = 0, kind;

  WHEP_FOREACH_ATR(ws, t, i) {
    oidx[i] = t->es_index;
    okind[i] = t->akind;
  }
  whep_audio_unassign(ws);
  if (!ws->ws_reneg_done) {
    ssc = whep_audio_pick2(ws, ss, &kind, log);
    if (ssc && ws->ws_have_audio_pt && ws->ws_audio.tr >= 0 && ws->ws_audio.want) {
      sel[0] = ssc;
      kinds[0] = kind;
    }
  } else {
    for (pass = 0; pass < 3; pass++)
      WHEP_FOREACH_ATR(ws, t, i) {
        if (sel[i] || !t->want || t->tr < 0 || !t->d.valid)
          continue;
        for (j = 0; j < ss->ss_num_components; j++) {
          ssc = &ss->ss_components[j];
          if (ssc->ssc_disabled || !SCT_ISAUDIO(ssc->es_type) || ssc->es_receiver_mix ||
              whep_audio_selected(sel, ssc))
            continue;
          kind = whep_akind_acked(ws, ssc->es_type, t->ack_mask);
          if (kind < 0 || !(t->ack_mask & (1U << kind)))
            continue;
          if (!whep_lang_eq(t->d.lang, ssc->es_lang) && (t->d.lang[0] || ssc->es_lang[0]))
            continue;
          if (pass == 0 && !(ssc->es_index == t->d.index && ssc->es_type == t->d.sct))
            continue;
          if (pass == 1 && !(ssc->es_type == t->d.sct && ssc->es_audio_type == t->d.atype))
            continue;
          if (pass == 2 && ssc->es_audio_type != t->d.atype)
            continue;
          sel[i] = ssc;
          kinds[i] = kind;
          break;
        }
      }
  }
  WHEP_FOREACH_ATR(ws, t, i) {
    if (sel[i] == NULL)
      continue;
    whep_audio_apply(ws, t, sel[i], kinds[i]);
    if (oidx[i] != t->es_index || okind[i] != t->akind)
      t->epoch_frames = 0;
    if (okind[i] != t->akind)
      whep_queue_free(t);       /* make before break: the frames queued are of the old format */
    n++;
    if (log && ws->ws_reneg_done)
      tvhinfo(LS_WEBRTC, "whep: session %s: audio m-line %s: #%d %s %s %s", ws->ws_id, t->mid,
              sel[i]->es_index, streaming_component_type2txt(sel[i]->es_type),
              sel[i]->es_lang[0] ? sel[i]->es_lang : "-", whep_atype_txt(sel[i]->es_audio_type));
  }
  return n;
}

/* flag of the VAAPI encoder of a video codec */
static int *
whep_vaapi_flag_c(int vcodec)
{
  return vcodec == SCT_HEVC ? &whep_hevc_vaapi_ok : &whep_vaapi_ok;
}

/* flag of the VAAPI encoder of the video codec of the epoch */
static int *
whep_vaapi_flag(whep_session_t *ws)
{
  return whep_vaapi_flag_c(ws->ws_vcodec);
}

/*
 * The video codec to send for a source: the source codec itself when the
 * answer has its payload type (no transcoding then), otherwise the codec a
 * transcoder delivers: the one in use, H.264 first.
 */
static int
whep_pick_vcodec(whep_session_t *ws, int src_video)
{
  if (src_video == SCT_HEVC && ws->ws_vpt265 > 0)
    return SCT_HEVC;
  if (src_video == SCT_H264 && ws->ws_vpt264 > 0)
    return SCT_H264;
  if (src_video == SCT_NONE && ws->ws_vcodec == SCT_HEVC && ws->ws_vpt265 > 0)
    return SCT_HEVC;
  return ws->ws_vpt264 > 0 || ws->ws_vpt265 <= 0 ? SCT_H264 : SCT_HEVC;
}

#if ENABLE_LIBAV
/*
 * is there an encoder for the video codec of the session? bw: for a switch made by the bandwidth
 * (adaptive sessions: VAAPI only), else for a conversion the client needs to show the video
 */
static int
whep_encoder_ok(whep_session_t *ws, int bw)
{
  int vaapi = !ws->ws_bwe_novaapi && *whep_vaapi_flag(ws);

  if (bw && ws->ws_bwe_on)
    return vaapi;
  return vaapi || (ws->ws_vcodec == SCT_HEVC ? whep_hevc_sw_ok : whep_sw_ok);
}
#endif

/* the track of the video format of this epoch becomes ws_video (H.264/H.265 or MPV) */
static void
whep_video_select(whep_session_t *ws, int mpv)
{
  whep_track_t tmp;

  if (!!mpv == !!ws->ws_vmpv)
    return;
  whep_queue_free(&ws->ws_video);
  whep_queue_free(&ws->ws_vother);
  tmp = ws->ws_video;
  ws->ws_video = ws->ws_vother;
  ws->ws_vother = tmp;
  ws->ws_vother.es_index = -1;
  ws->ws_vmpv = !!mpv;
}

/* a PID of the mini transport stream taken by one of its streams */
static int
whep_ts_pid_used(const whep_tsmux_t *m, int pid)
{
  int j;

  for (j = 0; j < m->n; j++)
    if (m->s[j].pid == pid)
      return 1;
  return 0;
}

/*
 * The streams without an RTP payload format of their own (DVB subtitles,
 * teletext) go into the mini transport stream of the MP2T track.
 */
static void
whep_ts_assign(whep_session_t *ws, const streaming_start_t *ss)
{
  whep_tsmux_t *m = &ws->ws_tsm;
  const streaming_start_component_t *c;
  int i, j, pid, ok;

  whep_queue_free(&ws->ws_mp2t);
  ws->ws_mp2t.es_index = -1;
  ws->ws_mp2t.epoch_frames = 0;
  ws->ws_mp2t.lag_valid = 0;
  m->n = 0;
  m->psi_last = 0;
  m->version = (m->version + 1) & 31;
  ws->ws_pcr_last = 0;
  if (!ws->ws_have_mp2t || ws->ws_mp2t.tr < 0)
    return;
  for (i = 0; i < ss->ss_num_components && m->n < WHEP_TS_MAX_STREAMS; i++) {
    c = &ss->ss_components[i];
    if (c->ssc_disabled || (c->es_type != SCT_DVBSUB && c->es_type != SCT_TELETEXT && c->es_type != SCT_HBBTV))
      continue;
    pid = c->es_pid;
    ok = pid >= 0x20 && pid < 0x1ff0 && pid != WHEP_TS_PMT_PID && pid != WHEP_TS_PCR_PID &&
         !whep_ts_pid_used(m, pid);
    if (!ok) {
      pid = 0x200;                      /* a free one: at most m->n are taken */
      while (whep_ts_pid_used(m, pid))
        pid++;
    }
    memset(&m->s[m->n], 0, sizeof(m->s[0]));
    m->s[m->n].es_index = c->es_index;
    m->s[m->n].sct = c->es_type;
    m->s[m->n].pid = pid;
    strlcpy(m->s[m->n].lang, c->es_lang, sizeof(m->s[0].lang));
    m->s[m->n].stype = c->es_subtitle_type;
    m->s[m->n].comp_id = c->es_composition_id;
    m->s[m->n].anc_id = c->es_ancillary_id;
    m->s[m->n].ait_type = 0x0010;       /* HbbTV, corrected by the first AIT section */
    if (c->es_type == SCT_TELETEXT) {
      /* the subtitle pages announced by the teletext descriptor are the TEXTSUB streams of this PID */
      for (j = 0; j < ss->ss_num_components && m->s[m->n].ntt < 4; j++) {
        const streaming_start_component_t *x = &ss->ss_components[j];

        if (x->es_type != SCT_TEXTSUB || x->es_parent_pid != c->es_pid || x->es_pid < 0x2000)
          continue;
        strlcpy(m->s[m->n].tt[m->s[m->n].ntt].lang, x->es_lang, 4);
        m->s[m->n].tt[m->s[m->n].ntt].type = x->es_subtitle_type ? x->es_subtitle_type : 2;
        m->s[m->n].tt[m->s[m->n].ntt].page = x->es_pid - 0x2000;
        m->s[m->n].ntt++;
      }
      if (m->s[m->n].ntt == 0) {
        strlcpy(m->s[m->n].tt[0].lang, c->es_lang, 4);
        m->s[m->n].tt[0].type = 1;
        m->s[m->n].tt[0].page = c->es_teletext_initial_page ?: 100;
        m->s[m->n].ntt = 1;
      }
    }
    m->n++;
  }
  j = whep_ts_pmt_fit(m);
  if (j < m->n) {
    tvhwarn(LS_WEBRTC, "whep: session %s: only %d of %d streams fit the PMT of the MP2T track", ws->ws_id, j, m->n);
    m->n = j;
  }
  if (m->n)
    ws->ws_mp2t.es_index = 0;
  tvhinfo(LS_WEBRTC, "whep: session %s: MP2T track: %d stream(s) of %d components", ws->ws_id,
          m->n, ss->ss_num_components);
}

/* the contained streams for the start event ("null": no MP2T track) */
static void
whep_ts_json(const whep_session_t *ws, char *buf, size_t size)
{
  const whep_tsmux_t *m = &ws->ws_tsm;
  size_t n;
  int i;

  if (ws->ws_mp2t.es_index < 0) {
    snprintf(buf, size, "null");
    return;
  }
  n = snprintf(buf, size, "{\"mid\":\"%s\",\"pt\":%d,\"ts0\":%u,\"clock\":90000,"
               "\"pmt_pid\":%d,\"pcr_pid\":%d,\"streams\":[", ws->ws_mp2t.mid, ws->ws_mp2t_pt,
               ws->ws_mp2t.rtp_off, WHEP_TS_PMT_PID, WHEP_TS_PCR_PID);
  for (i = 0; i < m->n && n + 1 < size; i++) {
    const whep_ts_stream_t *s = &m->s[i];

    if (s->sct == SCT_HBBTV)
      tvh_strlcatf(buf, size, n, "%s{\"index\":%d,\"pid\":%d,\"codec\":\"AIT\","
                   "\"application_type\":%d}", i ? "," : "", s->es_index, s->pid, s->ait_type);
    else if (s->sct == SCT_DVBSUB)
      tvh_strlcatf(buf, size, n, "%s{\"index\":%d,\"pid\":%d,\"codec\":\"DVBSUB\","
                   "\"lang\":\"%s\",\"subtitling_type\":%d,\"composition_id\":%d,"
                   "\"ancillary_id\":%d}", i ? "," : "", s->es_index, s->pid, s->lang,
                   s->stype, s->comp_id, s->anc_id);
    else {
      int k;

      tvh_strlcatf(buf, size, n, "%s{\"index\":%d,\"pid\":%d,\"codec\":\"TELETEXT\","
                   "\"pages\":[", i ? "," : "", s->es_index, s->pid);
      for (k = 0; k < s->ntt && n + 1 < size; k++)
        tvh_strlcatf(buf, size, n, "%s{\"lang\":\"%s\",\"type\":%d,\"page\":%d}",
                     k ? "," : "", s->tt[k].lang, s->tt[k].type, s->tt[k].page);
      if (n + 1 < size)
        tvh_strlcatf(buf, size, n, "]}");
    }
  }
  if (n + 1 < size)
    tvh_strlcatf(buf, size, n, "]}");
  if (n + 1 >= size)   /* full: the text may be cut */
    snprintf(buf, size, "null");
}

/*
 * Control event "descramble" (the fields of the HTSP descrambleInfo message,
 * same source: SMT_DESCRAMBLE_INFO). ws_mutex is held.
 */
#define WHEP_DI_INTERVAL WHEP_SIGNAL_INTERVAL

/* the same descrambler information, apart from ecmtime (member by member: the struct has padding) */
static int
whep_di_same_but_ecm(const descramble_info_t *a, const descramble_info_t *b)
{
  return a->pid == b->pid && a->caid == b->caid && a->provid == b->provid && a->hops == b->hops &&
         !strncmp(a->cardsystem, b->cardsystem, sizeof(a->cardsystem)) &&
         !strncmp(a->reader, b->reader, sizeof(a->reader)) &&
         !strncmp(a->from, b->from, sizeof(a->from)) &&
         !strncmp(a->protocol, b->protocol, sizeof(a->protocol));
}

static void
whep_descramble_event(whep_session_t *ws, const descramble_info_t *di)
{
  htsmsg_t *m;

  if (ws->ws_dc < 0)
    return;
  if (ws->ws_di_have && whep_di_same_but_ecm(di, &ws->ws_di_sent)) {
    if (di->ecmtime == ws->ws_di_sent.ecmtime)
      return;                                /* nothing changed */
    /* ecmtime-only changes: at most every WHEP_DI_INTERVAL (like the signal event) */
    if (getmonoclock() - ws->ws_di_last < WHEP_DI_INTERVAL)
      return;
  }
  ws->ws_di_sent = *di;
  ws->ws_di_have = 1;
  ws->ws_di_last = getmonoclock();
  m = htsmsg_create_map();
  htsmsg_add_str(m, "type", "descramble");
  htsmsg_add_u32(m, "epoch", ws->ws_epoch);
  htsmsg_add_u32(m, "pid", di->pid);
  htsmsg_add_u32(m, "caid", di->caid);
  htsmsg_add_u32(m, "provid", di->provid);
  htsmsg_add_u32(m, "ecmtime", di->ecmtime);
  htsmsg_add_u32(m, "hops", di->hops);
  if (di->cardsystem[0])
    htsmsg_add_str(m, "cardsystem", di->cardsystem);
  if (di->reader[0])
    htsmsg_add_str(m, "reader", di->reader);
  if (di->from[0])
    htsmsg_add_str(m, "from", di->from);
  if (di->protocol[0])
    htsmsg_add_str(m, "protocol", di->protocol);
  whep_dc_send_msg(ws, m);
}

static void whep_video_codec(whep_session_t *ws, int vcodec);

static void
whep_start(whep_session_t *ws, streaming_start_t *ss)
{
  streaming_start_component_t *ssc;
  const streaming_start_component_t *asel = NULL;
  whep_track_t *at, *a0 = NULL;
  int i, vidx = -1, vsrc = 0, asrc = 0, nact, ai;
  int vtype = 0, atype = 0;
  /* MPEG-1/2 video passed through as MPV in this epoch */
  int mpv = ws->ws_have_mpv && ws->ws_cur && ws->ws_cur->su_vcodec == SCT_MPEG2VIDEO;
  int want;
  const char *vname;

  ws->ws_di_have = 0;
  whep_video_select(ws, mpv);
  /* the codec this epoch delivers (the source codec, or the codec the transcoder makes): payload type and packetizer follow */
  if (!mpv && ws->ws_cur)
    whep_video_codec(ws, ws->ws_cur->su_vcodec);
  want = mpv ? SCT_MPEG2VIDEO : ws->ws_vcodec;
  vname = mpv ? "MPV" : (want == SCT_HEVC ? "H265" : "H264");
  free(ws->ws_vheader);
  ws->ws_vheader = NULL;
  ws->ws_vheader_len = 0;
  ws->ws_video.es_index = -1;
  ws->ws_mp2t.es_index = -1;
  whep_audio_unassign(ws);
  ws->ws_video_key = 0;
  ws->ws_vdelay_set = 0;
  if (!ws->ws_mbb) {            /* make before break: the time base and the queues go on */
    ws->ws_have_base = 0;
    whep_queue_free(&ws->ws_video);
    whep_audio_queues_free(ws);
  }
  h264_idr_reset(ws->ws_idr);
  __atomic_store_n(&ws->ws_idr_need_key, 0, __ATOMIC_RELAXED);

  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (ssc->ssc_disabled)
      continue;
    if (SCT_ISVIDEO(ssc->es_type)) {
      if (!vsrc++)
        vtype = ssc->es_type;
      if (vidx < 0 && ssc->es_type == want) {
        vidx = ssc->es_index;
        if (ssc->es_height > 0) {
          ws->ws_bwe_srch = ssc->es_height;
          if (!ws->ws_bwe_h)
            ws->ws_bwe_fullh = ssc->es_height;
        }
        if (ssc->ssc_gh && pktbuf_len(ssc->ssc_gh)) {
          ws->ws_vheader_len = pktbuf_len(ssc->ssc_gh);
          ws->ws_vheader = tvh_malloc(ws->ws_vheader_len);
          memcpy(ws->ws_vheader, pktbuf_ptr(ssc->ssc_gh), ws->ws_vheader_len);
          if (want == SCT_H264)
            h264_idr_headers(ws->ws_idr, ws->ws_vheader, ws->ws_vheader_len);
        }
      }
    } else if (SCT_ISAUDIO(ssc->es_type)) {
      if (!asrc++)
        atype = ssc->es_type;
    }
  }

  /* the recoveries below make H.264/H.265: only for a client which takes that */
  if (vidx < 0 && ws->ws_have_video_pt && ws->ws_vtc && *whep_vaapi_flag(ws) &&
      (!strncmp(ws->ws_profile, "webrtc-vaapi", 12) ||
       !strncmp(ws->ws_profile, "webrtc-hevc-vaapi", 17))) {
    if (ws->ws_bwe_on) {
      /* the VAAPI encoder could not be opened: no software encoder for the bandwidth adaptation, the
       * video is passed through (converted by the software encoder if the client needs that) and the
       * bandwidth estimate only reported */
      if (!whep_novaapi_warned) {
        whep_novaapi_warned = 1;
        tvhwarn(LS_WEBRTC, "whep: bandwidth adaptation: the VAAPI encoder does not work (no video from "
                "profile '%s'): its switches pass the video through", ws->ws_profile);
      }
      ws->ws_bwe_novaapi = 1;
    } else {
      /* the VAAPI encoder could not be opened: use the software encoder from now on */
      tvhwarn(LS_WEBRTC, "whep: session %s: the VAAPI encoder does not work (no video from "
              "profile '%s'), falling back to the software encoder", ws->ws_id, ws->ws_profile);
      *whep_vaapi_flag(ws) = 0;
    }
    ws->ws_switch_tc = 1;
    whep_wakeup();
    return;
  }
#if ENABLE_LIBAV
  if (vidx < 0 && vsrc && ws->ws_have_video_pt && !ws->ws_vtc && !mpv && whep_encoder_ok(ws, 0)) {
    /* MPEG-2, or the other one of H.264/H.265: no decoder of the client takes that */
    tvhinfo(LS_WEBRTC, "whep: session %s: source video codec %s: switching to video transcoding",
            ws->ws_id, streaming_component_type2txt(vtype));
    ws->ws_switch_tc = 1;
    whep_wakeup();
    return;
  }
#endif
  if (vidx >= 0 && (mpv ? ws->ws_have_mpv : ws->ws_have_video_pt) && ws->ws_video.tr >= 0)
    ws->ws_video.es_index = vidx;
  else if (vidx >= 0)
    tvhwarn(LS_WEBRTC, "whep: session %s: source has %s but the offer does not, no video",
            ws->ws_id, vname);
  else if (vsrc)
    tvhwarn(LS_WEBRTC, "whep: session %s: source video codec %s is not %s, no video",
            ws->ws_id, streaming_component_type2txt(vtype), vname);
  else
    tvhwarn(LS_WEBRTC, "whep: session %s: source has no video", ws->ws_id);

  if (ws->ws_cur && ws->ws_cur->su_fallback && ws->ws_have_audio_pt && asrc &&
      !whep_audio_sendable(ws, ss)) {
    /* see whep_profile_allowed() */
    whep_profile_refused(ws, ws->ws_cur->su_profile, ws->ws_cur->su_want, "audio");
    ws->ws_video.es_index = -1;
    whep_dc_event_stop(ws, "error", "profile not allowed");
    ws->ws_sub_failed = 1;   /* the housekeeping thread releases it */
    ws->ws_fail_back = !ws->ws_cur->su_rec;   /* ... and goes back to the channel before, if it still runs */
    whep_wakeup();
    return;
  }

  nact = whep_audio_assign(ws, ss, 1);
  whep_ts_assign(ws, ss);
  WHEP_FOREACH_ATR(ws, at, ai)
    if (at->es_index >= 0) {
      a0 = at;
      break;
    }
  if (a0)
    asel = streaming_start_component_find_by_index(ss, a0->es_index);
  if (nact == 0 && !ws->ws_reneg_done) {
    if (asrc)
      tvhwarn(LS_WEBRTC, "whep: session %s: source audio codec %s is not in the offer, no audio",
              ws->ws_id, streaming_component_type2txt(atype));
    else
      tvhwarn(LS_WEBRTC, "whep: session %s: source has no audio", ws->ws_id);
  }

  tvhinfo(LS_WEBRTC, "whep: session %s: streaming '%s' video=%s audio=%s%s",
          ws->ws_id, ws->ws_channel,
          ws->ws_video.es_index >= 0 ? vname : "none",
          a0 ? whep_akind_name[a0->akind] : "none", nact > 1 ? " (+ more m-lines)" : "");

  /* the audio streams changed: a new offer lists them (clients which renegotiate) */
  if (ws->ws_cap_reneg && ws->ws_naud > 0) {
    char sig[sizeof(ws->ws_aud_sig)];

    whep_audio_sig(ws, ss, sig, sizeof(sig));
    if (strcmp(sig, ws->ws_aud_sig)) {
      ws->ws_reneg_req = 1;
      whep_wakeup();
    }
  }

  if (ws->ws_video.es_index < 0 && nact == 0 && ws->ws_mp2t.es_index < 0) {
    tvhwarn(LS_WEBRTC, "whep: session %s: nothing to send", ws->ws_id);
    whep_dc_event_stop(ws, "no-media", "no usable video or audio track");
    return;
  }

  /* the start event (hand-made JSON: tracks which are not sent are null) */
  {
    char vb[192] = "null", ab[400] = "null", tsb[1100] = "null";
    char *out, *tr, *recj = NULL, recb[1200] = "", *proj;
    size_t osize = 1024 + 160 * ss->ss_num_components, tn = 0;
    htsbuf_queue_t hq;

    if (ws->ws_video.es_index >= 0)
      snprintf(vb, sizeof(vb), "{\"codec\":\"%s\",\"passthrough\":%s,\"transcoded\":%s,"
               "\"ts0\":%u,\"clock\":%u,\"pt\":%d,\"mid\":\"%s\"}",
               vname, ws->ws_vtc ? "false" : "true", ws->ws_vtc ? "true" : "false",
               ws->ws_video.rtp_off, ws->ws_video.clock,
               mpv ? ws->ws_mpv_pt : (ws->ws_vcodec == SCT_HEVC ? ws->ws_vpt265 : ws->ws_vpt264),
               ws->ws_video.mid);
    whep_ts_json(ws, tsb, sizeof(tsb));
    if (a0 && asel) {
      whep_audio_json(ws, a0, asel, a0->akind, ab, sizeof(ab));
      tvhinfo(LS_WEBRTC, "whep: session %s: audio %s", ws->ws_id, ab);
    }
    /* the audio streams the session can send (the client may switch between them) */
    tr = alloca(osize);
    tvh_strlcatf(tr, osize, tn, "[");
    for (i = 0; i < ss->ss_num_components; i++) {
      ssc = &ss->ss_components[i];
      if (ssc->ssc_disabled || !SCT_ISAUDIO(ssc->es_type) || ssc->es_receiver_mix ||
          whep_akind_for(ws, ssc->es_type) < 0)
        continue;
      tvh_strlcatf(tr, osize, tn, "%s{\"index\":%d,\"codec\":\"%s\",\"lang\":\"%s\","
                   "\"type\":\"%s\",\"channels\":%d}", tn > 1 ? "," : "", ssc->es_index,
                   streaming_component_type2txt(ssc->es_type), ssc->es_lang,
                   whep_atype_txt(ssc->es_audio_type), ssc->es_channels);
    }
    snprintf(tr + tn, osize - tn, "]");
    if (ws->ws_cur && ws->ws_cur->su_rec) {
      htsmsg_t *ri = whep_rec_info(ws->ws_cur->su_rec);

      recj = htsmsg_json_serialize_to_str(ri, 0);
      htsmsg_destroy(ri);
      if (recj)
        snprintf(recb, sizeof(recb), ",\"recording\":%s", recj);
      free(recj);
    }
    /* the profile name is the user's: a JSON string */
    htsbuf_queue_init(&hq, 0);
    htsbuf_append_and_escape_jsonstr(&hq, ws->ws_profile);
    proj = htsbuf_to_string(&hq);
    htsbuf_queue_flush(&hq);
    out = alloca(osize + 512 + sizeof(recb) + sizeof(tsb) + strlen(proj));
    snprintf(out, osize + 512 + sizeof(recb) + sizeof(tsb) + strlen(proj),
             "{\"type\":\"start\",\"epoch\":%u,\"channel\":\"%s\",\"profile\":%s,"
             "\"video\":%s,\"audio\":%s,\"audio_tracks\":%s,\"mp2t\":%s,\"timeshift\":%s%s}",
             ws->ws_epoch, ws->ws_chuuid, proj, vb, ab, tr, tsb,
             ws->ws_ts ? "true" : "false", recb);
    free(proj);
    whep_dc_send_start(ws, out, 1);
    /* a recording: its range at once, the client has no position of this epoch before it (the
       status of the reader may have come before the start or be held back by the interval) */
    if (ws->ws_cur && ws->ws_cur->su_rec) {
      ws->ws_ts_start = 0;
      ws->ws_ts_end = whep_rec_duration(ws->ws_cur->su_rec);
      if (ws->ws_pos == PTS_UNSET)
        ws->ws_pos = whep_rec_start_pos(ws->ws_cur->su_rec);
      whep_ts_event(ws, 1);
    }
    /* the other fed audio m-lines (negotiated by renegotiation) */
    WHEP_FOREACH_ATR(ws, at, ai) {
      const streaming_start_component_t *as;
      char ab2[400], ev[640];

      if (at == a0 || at->es_index < 0 ||
          (as = streaming_start_component_find_by_index(ss, at->es_index)) == NULL)
        continue;
      whep_audio_json(ws, at, as, at->akind, ab2, sizeof(ab2));
      tvhinfo(LS_WEBRTC, "whep: session %s: audio %s", ws->ws_id, ab2);
      snprintf(ev, sizeof(ev), "{\"type\":\"audio\",\"epoch\":%u,\"mid\":\"%s\",\"audio\":%s}",
               ws->ws_epoch, at->mid, ab2);
      whep_dc_send_start(ws, ev, 0);
    }
  }
  /* a prepared channel which became active: its last descramble info */
  if (ws->ws_cur && ws->ws_cur->su_di_set)
    whep_descramble_event(ws, &ws->ws_cur->su_di);
}

/* data with the SPS/PPS (packet meta data or stream header) in front */
static uint8_t *
whep_h264_prepend(whep_session_t *ws, th_pkt_t *pkt, const uint8_t *data,
                  size_t len, size_t *outlen)
{
  const uint8_t *hdr = NULL;
  size_t hlen = 0;
  uint8_t *buf;

  if (pkt->pkt_meta && pktbuf_len(pkt->pkt_meta)) {
    hdr = pktbuf_ptr(pkt->pkt_meta);
    hlen = pktbuf_len(pkt->pkt_meta);
  } else if (ws->ws_vheader) {
    hdr = ws->ws_vheader;
    hlen = ws->ws_vheader_len;
  }
  if (hdr == NULL)
    return NULL;
  buf = tvh_malloc(hlen + len);
  memcpy(buf, hdr, hlen);
  memcpy(buf + hlen, data, len);
  *outlen = hlen + len;
  return buf;
}

static whep_ts_stream_t *
whep_ts_find(whep_session_t *ws, int index)
{
  int i;

  for (i = 0; i < ws->ws_tsm.n; i++)
    if (ws->ws_tsm.s[i].es_index == index)
      return &ws->ws_tsm.s[i];
  return NULL;
}

/* the picture starts with (or contains) a sequence header */
static int
whep_mpv_has_seq(const uint8_t *d, size_t len)
{
  size_t i;

  for (i = 0; i + 4 <= len; i++)
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && d[i + 3] == 0xb3)
      return 1;
  return 0;
}

/* MPEG-1/2 video as MPV (RFC 2250): every picture, B pictures included */
static void
whep_packet_mpv(whep_session_t *ws, th_pkt_t *pkt, const uint8_t *data, size_t len, int64_t pts)
{
  whep_track_t *t = &ws->ws_video;
  uint8_t *buf = NULL;
  int32_t off;
  int64_t vts;
  int keyed = 0;

  if (!rtcIsOpen(t->tr))
    return;
  if (ws->ws_trick) {
    ws->ws_video_key = 0;
    ws->ws_vdelay_set = 0;
  }
  if (!ws->ws_video_key) {
    if (pkt->v.pkt_frametype != PKT_I_FRAME)
      return;
    ws->ws_video_key = 1;
    keyed = 1;
  }
  if (pkt->v.pkt_frametype == PKT_I_FRAME && ws->ws_vheader && !whep_mpv_has_seq(data, len)) {
    /* a random access point needs the sequence header */
    buf = whep_h264_prepend(ws, pkt, data, len, &len);
    if (buf)
      data = buf;
  }
  if (!ws->ws_vdelay_set) {
    ws->ws_vdelay_set = 1;
    ws->ws_vdelay = (pkt->pkt_dts != PTS_UNSET && pts > pkt->pkt_dts) ? pts - pkt->pkt_dts : 0;
  }
  off = (pkt->pkt_pts != PTS_UNSET && pkt->pkt_dts != PTS_UNSET) ?
        (int32_t)MINMAX(pkt->pkt_pts - pkt->pkt_dts, -0x800000, 0x7fffff) : 0;
  vts = pkt->pkt_dts != PTS_UNSET ? pkt->pkt_dts + ws->ws_vdelay : pts;
  if (!ws->ws_have_base) {
    ws->ws_have_base = 1;
    ws->ws_base_video = 1;
    ws->ws_base_pts = vts;
    whep_rebase(ws, keyed ? 0 : -1800);   /* a continued stream: 20 ms after the last timestamp sent */
  }
  if (ws->ws_replay_n)
    whep_send_replay(ws, t, vts, off, data, len);
  else if (ws->ws_in_burst)
    whep_send_burst(ws, t, vts, off, data, len, pkt->pkt_duration);
  else
    whep_send(ws, t, vts, off, data, len);
  free(buf);
}

/*
 * A subtitle / teletext packet into the mini transport stream: PAT, PMT and
 * a PCR packet (at most every 500 ms), then the PES packet of the unit. The
 * PES PTS is the position on the media timeline (the one of the timeline
 * events), the PCR and the RTP timestamp are the timeline "now".
 */
static void
whep_packet_ts(whep_session_t *ws, th_pkt_t *pkt, const uint8_t *data, size_t len,
               int64_t pts, whep_ts_stream_t *st)
{
  whep_track_t *t = &ws->ws_mp2t;
  whep_tsmux_t *m = &ws->ws_tsm;
  size_t plen = len + 3, n = 0, size;
  uint8_t *pl, *out;
  int64_t tlp, now = getmonoclock(), pcr;
  uint32_t ts;

  tvhtrace(LS_WEBRTC, "whep: session %s: MP2T packet stream %d len %zu pts %"PRId64, ws->ws_id, st->es_index, len, pts);
  if (!rtcIsOpen(t->tr) || !ws->ws_have_base || ws->ws_speed != 100 || ws->ws_in_burst)
    return;
  pcr = MAX((now - ws->ws_mono0) * 9 / 100, ws->ws_pcr_last + 1);
  if (st->sct == SCT_HBBTV) {
    /*
     * An AIT section (the parser also delivers a tvheadend private packet with
     * the decoded applications after each section: not sent, it is derived
     * from the section). No PES, no time stamp: the section as it came.
     */
    uint16_t at;
    uint8_t av;
    size_t w;
    uint8_t sec[4100];
    size_t sl;
    uint32_t crc;

    if (len < 12 || len > 4092 || data[0] != 0x74)
      return;
    sl = 3 + (size_t)(((data[1] & 0x0f) << 8) | data[2]);
    if (sl == len + 4) {
      /* the parser delivers the section without its CRC_32 (as HTSP sends it): the same CRC again */
      memcpy(sec, data, len);
      crc = tvh_crc32(sec, len, 0xffffffff);
      sec[len] = crc >> 24; sec[len + 1] = crc >> 16; sec[len + 2] = crc >> 8; sec[len + 3] = crc;
      data = sec;
      len += 4;
    } else if (sl != len) {
      return;                          /* not a section (the decoded applications of tvheadend) */
    }
    at = ((data[3] << 8) | data[4]) & 0x7fff;
    av = (data[5] >> 1) & 31;
    if (at != st->ait_type || av != st->ait_ver) {
      st->ait_type = at;               /* PMT descriptor: new version of the mini transport stream */
      st->ait_ver = av;
      m->version = (m->version + 1) & 31;
      m->psi_last = 0;
    }
    size = ((len + 1) / 184 + 1) * WHEP_TS_PACKET + 3 * WHEP_TS_PACKET;
    out = alloca(size);
    if (m->psi_last == 0 || now - m->psi_last >= ms2mono(500)) {
      whep_ts_psi(m, out + n);
      n += 2 * WHEP_TS_PACKET;
      m->psi_last = now;
    }
    ws->ws_pcr_last = pcr;
    whep_ts_pcr(m, pcr * 300, out + n);
    n += WHEP_TS_PACKET;
    w = whep_ts_section(st, data, len, out + n, size - n);
    if (w == 0)
      return;
    n += w;
    ts = t->rtp_off + (uint32_t)pcr;
    t->rtp_prev = ts;
    t->last_arrival = now;
    whep_send_or_hold(ws, t, pts, pcr, ts, 0, out, n);
    return;
  }
  if (st->sct == SCT_TELETEXT) {
    tlp = pcr;                  /* teletext is shown when it arrives (its time stamp is the PCR) */
  } else {
    tlp = ws->ws_tl_base + (pts - ws->ws_base_pts);
    if (tlp < ws->ws_tl_base - 90000)
      return;
  }
  if (len > 60000)
    return;
  size = ((plen + 19) / 184 + 1) * WHEP_TS_PACKET + 3 * WHEP_TS_PACKET;
  out = alloca(size);
  pl = alloca(plen);
  if (st->sct == SCT_DVBSUB) {
    /* what the PES packet of the broadcast carried: data_identifier, subtitle_stream_id, segments, end marker */
    pl[0] = 0x20;
    pl[1] = 0x00;
    memcpy(pl + 2, data, len);
    pl[len + 2] = 0xff;
  } else {
    plen = len;
    memcpy(pl, data, len);
  }
  if (m->psi_last == 0 || now - m->psi_last >= ms2mono(500)) {
    whep_ts_psi(m, out + n);
    n += 2 * WHEP_TS_PACKET;
    m->psi_last = now;
  }
  ws->ws_pcr_last = pcr;
  whep_ts_pcr(m, pcr * 300, out + n);
  n += WHEP_TS_PACKET;
  {
    size_t w = whep_ts_pes(st, MAX(tlp, 0), pl, plen, out + n, size - n);

    if (w == 0)
      return;
    n += w;
  }
  ts = t->rtp_off + (uint32_t)pcr;
  t->rtp_prev = ts;
  t->last_arrival = now;
  whep_send_or_hold(ws, t, pts, pcr, ts, 0, out, n);
}

static void
whep_packet(whep_session_t *ws, th_pkt_t *pkt)
{
  whep_track_t *t;
  uint8_t *buf, *data, *idr;
  size_t len;
  int64_t pts;
  int sps, pps;

  whep_flush(ws);
  if (pkt->pkt_payload == NULL || pkt->pkt_err)
    return;
  pts = pkt->pkt_pts != PTS_UNSET ? pkt->pkt_pts : pkt->pkt_dts;
  if (pts == PTS_UNSET)
    return;
  data = pktbuf_ptr(pkt->pkt_payload);
  len = pktbuf_len(pkt->pkt_payload);
  if (len == 0)
    return;
  if (ws->ws_speed == 0)
    return;                     /* paused */

  /* the rest of the timeshift buffer after the return to live: a video burst */
  {
    int fl = ws->ws_cur && whep_prch_timeshift(&ws->ws_cur->su_prch) &&
             timeshift_flushing(whep_prch_timeshift(&ws->ws_cur->su_prch));

    if (fl && !ws->ws_in_burst) {
      ws->ws_in_burst = 1;
      ws->ws_burst_ev = 0;
      ws->ws_burst_tl = MAX((getmonoclock() - ws->ws_mono0) * 9 / 100, ws->ws_tl_last + 3600);
    } else if (!fl && ws->ws_in_burst) {
      ws->ws_in_burst = 0;
      whep_segment(ws, 0);      /* the live frames get a new time base */
    }
  }

  if (ws->ws_video.es_index == pkt->pkt_componentindex && ws->ws_vmpv) {
    whep_packet_mpv(ws, pkt, data, len, pts);
  } else if (ws->ws_video.es_index == pkt->pkt_componentindex) {
    t = &ws->ws_video;
    if (!rtcIsOpen(t->tr))
      return;
    buf = NULL;
    idr = NULL;
    if (ws->ws_trick) {
      /* only key frames: each one starts the decoder anew */
      ws->ws_video_key = 0;
      ws->ws_vdelay_set = 0;
      h264_idr_reset(ws->ws_idr);
    }
    if (ws->ws_vtc && ws->ws_video_key &&
        __atomic_exchange_n(&ws->ws_idr_need_key, 0, __ATOMIC_RELAXED)) {
      /* the transcoder emits an IDR on request (at most every 500 ms) */
      int64_t now = getmonoclock();

      if (now - ws->ws_pli_last >= WHEP_PLI_MIN_INTERVAL) {
        ws->ws_pli_last = now;
#if ENABLE_LIBAV
        if (ws->ws_cur && ws->ws_cur->su_prch.prch_sharer)
          transcoder_request_keyframe(ws->ws_cur->su_prch.prch_sharer->prsh_transcoder);
#endif
        tvhtrace(LS_WEBRTC, "whep: session %s: keyframe requested", ws->ws_id);
      }
    }
    if (ws->ws_vcodec == SCT_HEVC) {
      /* H.265: start at a random access point, with the parameter sets */
      int irap = whep_hevc_is_irap(data, len);

      if (ws->ws_bdet && !ws->ws_vtc)
        whep_bdet_note(ws, whep_pkt_is_b(SCT_HEVC, pkt) ? 1 : (irap ? 2 : 0));
      if (!ws->ws_video_key && !irap)
        return;
      ws->ws_video_key = 1;
      if (irap && !whep_hevc_scan(data, len)) {
        buf = whep_h264_prepend(ws, pkt, data, len, &len);
        if (buf)
          data = buf;
      }
      goto start_video;
    }
    if (ws->ws_drop_b && pkt->v.pkt_frametype == PKT_B_FRAME)
      return;
    if (ws->ws_bdet && !ws->ws_vtc)
      whep_bdet(ws, data, len);
    if (ws->ws_idr_rewrite && !ws->ws_idr_off) {
      int need = !ws->ws_video_key ||
                 (!ws->ws_vtc &&
                  __atomic_exchange_n(&ws->ws_idr_need_key, 0, __ATOMIC_RELAXED));
      int r, key;
      size_t olen;

      /* SPS/PPS also have to be in the AU for the rewriter */
      if ((need || pkt->v.pkt_frametype == PKT_I_FRAME) &&
          !whep_h264_scan(data, len, &sps, &pps)) {
        buf = whep_h264_prepend(ws, pkt, data, len, &len);
        if (buf)
          data = buf;
      }
      r = h264_idr_process(ws->ws_idr, data, len, need, &idr, &olen);
      key = r == H264_IDR_CONVERTED || r == H264_IDR_KEY_PASS;
      if (ws->ws_replay_n)
        tvhtrace(LS_WEBRTC, "whep: session %s: replay picture %d/%d type %d len %zu: idr %d",
                 ws->ws_id, ws->ws_replay_i, ws->ws_replay_n, pkt->v.pkt_frametype, len, r);
      if (r == H264_IDR_ERROR) {
        int is_i = pkt->v.pkt_frametype == PKT_I_FRAME;

        if (is_i && !ws->ws_idr_failed++)
          tvhwarn(LS_WEBRTC, "whep: session %s: H.264 IDR rewrite failed "
                  "(unsupported stream?)", ws->ws_id);
        if (h264_idr_converted(ws->ws_idr) > ws->ws_idr_conv0) {
          ws->ws_video_key = 0;             /* resync at the next I picture */
          goto done_video;
        }
        if (is_i)
          ws->ws_idr_off = 1;               /* never worked: plain passthrough */
        if (!ws->ws_video_key && !is_i)
          goto done_video;
        if (!ws->ws_video_key) {
          ws->ws_video_key = 1;
          goto start_video;
        }
      } else if (r == H264_IDR_DROP) {
        goto done_video;
      } else {
        if (need && !key && ws->ws_video_key)
          __atomic_store_n(&ws->ws_idr_need_key, 1, __ATOMIC_RELAXED);
        if (!ws->ws_video_key && !key) {
          /* wait for a random access point */
          tvhtrace(LS_WEBRTC, "whep: session %s: video packet dropped before the keyframe "
                   "(type %d, idr %d)", ws->ws_id, pkt->v.pkt_frametype, r);
          goto done_video;
        }
        if (r == H264_IDR_CONVERTED && !ws->ws_idr_logged) {
          ws->ws_idr_logged = 1;
          tvhinfo(LS_WEBRTC, "whep: session %s: H.264 source without IDR, "
                  "rewriting I-frames", ws->ws_id);
        }
        if (idr) {
          data = idr;
          len = olen;
        }
        if (!ws->ws_video_key) {
          ws->ws_video_key = 1;
          goto start_video;
        }
      }
      goto send_video;
    }
    if (!ws->ws_video_key) {
      /* start with a keyframe */
      if (pkt->v.pkt_frametype != PKT_I_FRAME)
        return;
      ws->ws_video_key = 1;
    }
start_video:
    if (!ws->ws_vdelay_set) {
      ws->ws_vdelay_set = 1;
      ws->ws_vdelay = (pkt->pkt_dts != PTS_UNSET && pts > pkt->pkt_dts) ?
                      pts - pkt->pkt_dts : 0;
    }
    if (!ws->ws_have_base) {
      ws->ws_have_base = 1;
      ws->ws_base_video = 1;
      ws->ws_base_pts = pts;
      whep_rebase(ws, 0);
    }
    if (!idr && !ws->ws_idr_rewrite && ws->ws_vcodec == SCT_H264 &&
        pkt->v.pkt_frametype == PKT_I_FRAME && !whep_h264_scan(data, len, &sps, &pps)) {
      /* SPS/PPS have to precede every keyframe */
      buf = whep_h264_prepend(ws, pkt, data, len, &len);
      if (buf)
        data = buf;
    }
send_video:
    if (ws->ws_seg_first_log) {
      ws->ws_seg_first_log = 0;
      tvhtrace(LS_WEBRTC, "whep: session %s: first video unit after the segment change: type %d%s%s",
               ws->ws_id, pkt->v.pkt_frametype, idr ? " (rewritten to IDR)" : "",
               ws->ws_video_key ? "" : " (no key yet!)");
    }
    /*
     * RTP time in decoding order (browsers drop frames with older
     * timestamps), shifted so that the first frame keeps its PTS: B frame
     * reordering would otherwise make the timestamps go back.
     */
    {
      int32_t off = (pkt->pkt_pts != PTS_UNSET && pkt->pkt_dts != PTS_UNSET) ?
                    (int32_t)MINMAX(pkt->pkt_pts - pkt->pkt_dts, -0x800000, 0x7fffff) : 0;
      int64_t vts = pkt->pkt_dts != PTS_UNSET ? pkt->pkt_dts + ws->ws_vdelay : pts;

      if (!ws->ws_have_base && !ws->ws_in_burst) {
        /* frames after a pause or a speed change which need no key frame */
        ws->ws_have_base = 1;
        ws->ws_base_video = 1;
        ws->ws_base_pts = vts;
        whep_rebase(ws, -1800);   /* continues 20 ms after the last timestamp sent */
      }
      if (ws->ws_replay_n)
        whep_send_replay(ws, t, vts, off, data, len);
      else if (ws->ws_in_burst)
        whep_send_burst(ws, t, vts, off, data, len, pkt->pkt_duration);
      else
        whep_send(ws, t, vts, off, data, len);
    }
done_video:
    free(buf);
    free(idr);
  } else if (ws->ws_mp2t.es_index >= 0 && whep_ts_find(ws, pkt->pkt_componentindex) != NULL) {
    whep_packet_ts(ws, pkt, data, len, pts, whep_ts_find(ws, pkt->pkt_componentindex));
  } else {
    int ai;

    t = NULL;
    WHEP_FOREACH_ATR(ws, t, ai)
      if (t->es_index == pkt->pkt_componentindex)
        break;
    if (ai >= ws->ws_naud || t == NULL || t->es_index < 0)
      return;
    if (!rtcIsOpen(t->tr))
      return;
    if (ws->ws_speed != 100 || ws->ws_in_burst)
      return;                   /* audio only at normal speed (not in the burst of the return to live) */
    if (!ws->ws_have_base && (!ws->ws_audio_first || ws->ws_seg_video) && ws->ws_video.es_index >= 0)
      return; /* video defines the time base */
    if (!ws->ws_have_base) {
      /*
       * Audio does not wait for the first video keyframe, it may define the
       * time base. The video of the same source can be a bit earlier in
       * timeline time (its first picture is older), so leave some room.
       */
      ws->ws_have_base = 1;
      ws->ws_base_video = 0;
      ws->ws_base_pts = pts;
      whep_rebase(ws, ws->ws_video.es_index >= 0 ? 9000 : 0);
    }
    if (t->akind == WA_AAC || t->akind == WA_LATM) {
      size_t rl;
      const uint8_t *raw = whep_adts_raw(data, len, &rl);

      if (raw == NULL)
        return;
      data = (uint8_t *)raw;
      len = rl;
    }
    whep_send(ws, t, pts, 0, data, len);
  }
}

static void
whep_sub_gop_clear(whep_sub_t *su)
{
  pktref_clear_queue(&su->su_agop);
  su->su_agop_n = 0;
  pktref_clear_queue(&su->su_gop);
  su->su_gop_n = 0;
  su->su_gop_bytes = 0;
  su->su_gop_key = 0;
}

/* start message of the subscription: keep a copy, find the video stream */
static void
whep_sub_set_start(whep_sub_t *su, streaming_start_t *ss)
{
  streaming_start_component_t *ssc;
  int i;

  if (su->su_ss)
    streaming_start_unref(su->su_ss);
  su->su_ss = streaming_start_copy(ss);
  su->su_vidx = su->su_aidx = -1;
  /*
   * The video is sent in the codec the start message reports when the answer has its
   * payload type: the source codec (not known at the tune, or it changed), or the codec of
   * the transcoder (an explicit profile may make the other one of H.264/H.265). MPEG-2 goes
   * as MPV when the client has that, like a source known to be MPEG-2 at the tune; and back
   * to H.264/H.265 when the source changes again (a new PMT, the same subscription). A new
   * codec the answer lacks ends MPV as well: whep_start() switches to transcoding.
   */
  for (i = 0; i < ss->ss_num_components; i++) {
    int pt = 0;

    ssc = &ss->ss_components[i];
    if (ssc->ssc_disabled || !SCT_ISVIDEO(ssc->es_type))
      continue;
    if (ssc->es_type == SCT_HEVC)
      pt = su->su_ws->ws_vpt265;
    else if (ssc->es_type == SCT_H264)
      pt = su->su_ws->ws_vpt264;
    if (ssc->es_type == SCT_MPEG2VIDEO && su->su_ws->ws_have_mpv) {
      su->su_vcodec = SCT_MPEG2VIDEO;
      su->su_bdet = 0;            /* MPV clients decode B frames */
    } else if (ssc->es_type != su->su_vcodec && (pt > 0 || su->su_vcodec == SCT_MPEG2VIDEO)) {
      if (su->su_vcodec == SCT_MPEG2VIDEO && !su->su_vtc && pt > 0) {
        /* passthrough again: B frames are looked for as at a tune of an unknown source */
        su->su_bdet = !su->su_ws->ws_bframes_ok;
        if (su == su->su_ws->ws_cur) {
          su->su_ws->ws_bdet = su->su_bdet;
          su->su_ws->ws_bdet_aus = su->su_ws->ws_bdet_i = 0;
        }
      }
      su->su_vcodec = ssc->es_type;
    }
    break;
  }
  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (ssc->ssc_disabled)
      continue;
    if (su->su_vidx < 0 && ssc->es_type == su->su_vcodec)
      su->su_vidx = ssc->es_index;
  }
  {
    int k;
    const streaming_start_component_t *as = whep_audio_pick(su->su_ws, ss, &k);

    if (as)
      su->su_aidx = as->es_index;
  }
}

/*
 * Make before break: the subscription which replaces the active one is
 * ready when it has the start message, a keyframe and some audio cached.
 * Returns 1 when the housekeeping thread has to be woken. ws_mutex is held.
 */
static int
whep_next_check(whep_sub_t *su)
{
  whep_session_t *ws = su->su_ws;

  if (su != ws->ws_next || ws->ws_next_ready || su->su_ss == NULL || !su->su_gop_key)
    return 0;
  /*
   * The pipeline of a new transcoder delivers its first pictures quickly (they come from the start
   * burst) and settles at its normal delay after a moment, which leaves a hole of up to a second in the
   * pictures: take over when it has settled.
   */
  if (!su->su_key0)
    su->su_key0 = getmonoclock();
  if (su->su_vtc && getmonoclock() - su->su_key0 < WHEP_NEXT_SETTLE)
    return 0;
  if (su->su_aidx >= 0 && su->su_agop_n < 2)
    return 0;
  if (su->su_aidx >= 0 && ws->ws_cur && !TAILQ_EMPTY(&su->su_gop)) {
    /* the audio of the new subscription has to reach the audio sent so far (no gap at the switch):
     * the keyframe will follow the last picture of the stream, the audio is where its PTS says */
    whep_track_t *at = whep_audio_ref(ws);
    th_pkt_t *kp = TAILQ_FIRST(&su->su_gop)->pr_pkt;
    th_pktref_t *pr = TAILQ_LAST(&su->su_agop, th_pktref_queue);
    th_pkt_t *ap = pr ? pr->pr_pkt : NULL;
    int64_t kts = kp->pkt_pts != PTS_UNSET ? kp->pkt_pts : kp->pkt_dts;
    int64_t apts = ap ? (ap->pkt_pts != PTS_UNSET ? ap->pkt_pts : ap->pkt_dts) : PTS_UNSET;

    if (at && at->lag_valid && at->frames > 0 && ws->ws_video.frames > 0 &&
        (apts == PTS_UNSET || kts == PTS_UNSET || ws->ws_tl_last + 3600 + (apts - kts) < at->last_tl))
      return 0;
  }
  ws->ws_next_ready = 1;
  return 1;
}

/*
 * Stream message of a subscription which is not (yet) active: remember the
 * start message and the video packets since the last keyframe. Returns 1
 * when the housekeeping thread has to be woken. ws_mutex is held.
 */
static int
whep_sub_input(whep_sub_t *su, streaming_message_t *sm)
{
  th_pkt_t *pkt;
  size_t len;

  switch (sm->sm_type) {
  case SMT_START:
    whep_sub_gop_clear(su);
    whep_sub_set_start(su, sm->sm_data);
    su->su_di_set = 0;
    break;
  case SMT_DESCRAMBLE_INFO:
    su->su_di = *(descramble_info_t *)sm->sm_data;
    su->su_di_set = 1;
    break;
  case SMT_PACKET:
    pkt = sm->sm_data;
    if (pkt->pkt_payload == NULL || pkt->pkt_err)
      break;
    if (pkt->pkt_componentindex == su->su_aidx) {
      /* the audio of the last moments, replayed with the cached GOP */
      if (su->su_agop_n >= WHEP_AGOP_MAX) {
        pktref_remove(&su->su_agop, TAILQ_FIRST(&su->su_agop));
        su->su_agop_n--;
      }
      pkt_ref_inc(pkt);
      pktref_enqueue(&su->su_agop, pkt);
      su->su_agop_n++;
      if (whep_next_check(su))
        return 1;
      break;
    }
    if (pkt->pkt_componentindex != su->su_vidx)
      break;
    if (su->su_bdet && whep_pkt_is_b(su->su_vcodec, pkt) && !su->su_ws->ws_bframes_ok &&
        su != su->su_ws->ws_standby && su != su->su_ws->ws_activating) {
      /* a prepared channel which needs the video transcoding: prepare it again */
      whep_bcache_set(su->su_chuuid, 1);
      su->su_redo = su->su_failed = 1;
      strlcpy(su->su_fail_txt, "B frames", sizeof(su->su_fail_txt));
      return 1;
    }
    len = pktbuf_len(pkt->pkt_payload);
    if (su->su_vcodec == SCT_HEVC) {
      if (whep_hevc_is_irap(pktbuf_ptr(pkt->pkt_payload), len)) {
        whep_sub_gop_clear(su);
        su->su_gop_key = 1;
      }
    } else if (pkt->v.pkt_frametype == PKT_I_FRAME) {
      /*
       * The GOP starts at an IDR picture. Sources without IDR pictures
       * (I pictures as random access points, rewritten when sent) start at
       * the I pictures once it is clear that there are no IDRs.
       */
      if (whep_h264_is_idr(pktbuf_ptr(pkt->pkt_payload), len))
        su->su_idr_seen = 1;
      else
        su->su_i_noidr++;
      if (su->su_idr_seen ? whep_h264_is_idr(pktbuf_ptr(pkt->pkt_payload), len) :
                            su->su_i_noidr >= 3) {
        whep_sub_gop_clear(su);
        su->su_gop_key = 1;
      }
    }
    if (!su->su_gop_key)
      break;
    if (su->su_gop_n >= WHEP_GOP_MAX_PKTS || su->su_gop_bytes + len > WHEP_GOP_MAX_BYTES) {
      whep_sub_gop_clear(su);     /* no keyframes: nothing worth caching */
      if (su == su->su_ws->ws_next)
        su->su_ws->ws_next_ready = 0;   /* no keyframe to take over with: ready again with the next one */
      break;
    }
    pkt_ref_inc(pkt);
    pktref_enqueue(&su->su_gop, pkt);
    su->su_gop_n++;
    su->su_gop_bytes += len;
    if (whep_next_check(su))
      return 1;
    break;
  case SMT_STOP:
    whep_sub_gop_clear(su);
    if (su->su_ss) {
      streaming_start_unref(su->su_ss);
      su->su_ss = NULL;
    }
    su->su_vidx = su->su_aidx = -1;
    if (su == su->su_ws->ws_next)
      su->su_ws->ws_next_ready = 0;   /* ready again with the next start and keyframe */
    break;
  case SMT_NOSTART:
  case SMT_EXIT:
    strlcpy(su->su_fail_txt, sm->sm_type == SMT_EXIT ? "exit" : streaming_code2txt(sm->sm_code),
            sizeof(su->su_fail_txt));
    su->su_failed = 1;
    /* a listed one is released by whep_prep_trim() (whep_prep_due()); the next, the standby and the
     * activating one are not listed (the activation reports the failure) */
    return 1;
  default:
    break;
  }
  return 0;
}

static void
whep_input(void *opaque, streaming_message_t *sm)
{
  whep_sub_t *su = opaque;
  whep_session_t *ws = su->su_ws;
  int close_req = 0;

  tvh_mutex_lock(&ws->ws_mutex);
  if (ws->ws_closing || su->su_dead)
    goto done;

  if (su != ws->ws_cur) {
    close_req = whep_sub_input(su, sm);
    goto done;
  }

  switch (sm->sm_type) {
  case SMT_START:
    su->su_di_set = 0;
    whep_sub_set_start(su, sm->sm_data);
    whep_start(ws, sm->sm_data);
    break;
  case SMT_DESCRAMBLE_INFO:
    su->su_di = *(descramble_info_t *)sm->sm_data;
    su->su_di_set = 1;
    tvhdebug(LS_WEBRTC, "whep: session %s: descramble info caid %04X pid %04X ecmtime %u", ws->ws_id,
             su->su_di.caid, su->su_di.pid, su->su_di.ecmtime);
    whep_descramble_event(ws, sm->sm_data);
    break;
  case SMT_PACKET:
    whep_packet(ws, sm->sm_data);
    break;
  case SMT_SIGNAL_STATUS:
    if (ws->ws_dc >= 0 && getmonoclock() - ws->ws_signal_last >= WHEP_SIGNAL_INTERVAL) {
      signal_status_t *st = sm->sm_data;
      htsmsg_t *m = htsmsg_create_map();
      ws->ws_signal_last = getmonoclock();
      htsmsg_add_str(m, "type", "signal");
      htsmsg_add_s32(m, "snr", st->snr);
      htsmsg_add_s32(m, "snr_scale", st->snr_scale);
      htsmsg_add_s32(m, "signal", st->signal);
      htsmsg_add_s32(m, "signal_scale", st->signal_scale);
      htsmsg_add_s32(m, "ber", st->ber);
      htsmsg_add_s32(m, "unc", st->unc);
      whep_dc_send_msg(ws, m);
    }
    break;
  case SMT_GRACE:
    whep_dc_event_status(ws, "grace", 0, sm->sm_code, 1);
    break;
  case SMT_SERVICE_STATUS:
    whep_dc_event_service_status(ws, sm->sm_code);
    break;
  case SMT_NOSTART_WARN:
    whep_dc_event_status(ws, "retrying", sm->sm_code, -1, 1);
    break;
  case SMT_SPEED:
    whep_ts_speed(ws, sm);
    break;
  case SMT_SKIP:
    whep_ts_skip(ws, sm->sm_data);
    break;
  case SMT_TIMESHIFT_STATUS:
    if (ws->ws_ts) {
      whep_ts_set_status(ws, sm->sm_data);
      whep_ts_event(ws, 0);
    }
    break;
  case SMT_STOP:
  case SMT_NOSTART:
  case SMT_EXIT: {
    const char *txt = sm->sm_type == SMT_EXIT ? "exit" : streaming_code2txt(sm->sm_code);
    tvhinfo(LS_WEBRTC, "whep: session %s: stream ended (%s %s)", ws->ws_id,
            sm->sm_type == SMT_STOP ? "stop" :
              (sm->sm_type == SMT_NOSTART ? "nostart" : "exit"), txt);
    ws->ws_video.es_index = -1;
    ws->ws_mp2t.es_index = -1;
    whep_audio_unassign(ws);
    if (sm->sm_type == SMT_STOP && sm->sm_code == SM_CODE_BAD_SOURCE) {
      /* the service instance was bad (no descrambler, no data): the subscription tries the next one */
      whep_dc_event_status(ws, "retrying", sm->sm_code, -1, 1);
      break;
    }
    whep_queue_free(&ws->ws_video);    /* nothing of it goes out after the stop */
    whep_queue_free(&ws->ws_vother);
    whep_audio_queues_free(ws);
    if (sm->sm_type != SMT_STOP)
      whep_dc_event_status(ws, "noStart", sm->sm_code, -1, 0);   /* gave up: the client stops waiting */
    whep_dc_event_stop(ws, sm->sm_type != SMT_STOP ? "error" :
                           (sm->sm_code == SM_CODE_SOURCE_RECONFIGURED ?
                              "source-reconfigured" : "source-stopped"), txt);
    if (sm->sm_type != SMT_STOP) {
      ws->ws_sub_failed = 1;   /* the housekeeping thread releases it */
      close_req = 1;
    }
    break;
  }
  default:
    break;
  }
done:
  tvh_mutex_unlock(&ws->ws_mutex);
  if (close_req)
    whep_wakeup();
  streaming_msg_free(sm);
}

static htsmsg_t *
whep_input_info(void *opaque, htsmsg_t *list)
{
  htsmsg_add_str(list, NULL, "whep session");
  return list;
}

static streaming_ops_t whep_input_ops = {
  .st_cb   = whep_input,
  .st_info = whep_input_info,
};

/*
 * The "profile" argument (URL ?profile= or control message tune.profile): empty
 * and "auto" mean the automatic choice (NULL), anything else names a tvheadend
 * stream profile (name or uuid) that is used as it is.
 */
static profile_t *
whep_profile_lookup(const char *name)
{
  profile_t *pro = profile_find_by_uuid(name);

  if (pro == NULL) {
    pro = profile_find_by_name(name, NULL);      /* the default profile when there is none of that name */
    if (pro && strcmp(profile_get_name(pro), name))
      pro = NULL;
  }
  return pro;
}

static const char *
whep_profile_arg(const char *p)
{
  if (p == NULL || p[0] == '\0' || !strcasecmp(p, "auto"))
    return NULL;
  return p;
}

/* subscriptions ------------------------------------------------------ */

static channel_t *whep_find_channel(const char *id);
static void whep_ctl_run(whep_session_t *ws);
static profile_t *whep_profile_lookup(const char *name);

/*
 * The codec setting of a stream profile ("pro_vcodec", "pro_acodec") converts the source
 * type, or not: the source codec list ("src_vcodec", "src_acodec") limits the conversion
 * to the codecs in it (as tvh_stream_is_copy()). An unknown source counts as converted.
 */
static int
whep_profile_converts(profile_t *pro, const char *codec, const char *src_list, int src_type)
{
  const char *c = idnode_get_str(&pro->pro_id, codec);
  htsmsg_t *m, *sel, *l;
  char *csv;
  int r = 1;

  if (c == NULL || c[0] == '\0' || !strcasecmp(c, "copy"))
    return 0;
  if (src_type == SCT_NONE)
    return 1;
  m = htsmsg_create_map();
  sel = htsmsg_create_map();
  htsmsg_add_bool(sel, src_list, 1);
  idnode_read0(&pro->pro_id, m, sel, 0, NULL);
  l = htsmsg_get_list(m, src_list);
  csv = l ? htsmsg_list_2_csv(l, ',', 0) : NULL;
  if (csv && csv[0] && csv[0] != '-')
    r = htsmsg_is_string_in_list(l, streaming_component_type2txt(src_type));
  free(csv);
  htsmsg_destroy(sel);
  htsmsg_destroy(m);
  return r;
}

/*
 * Audio: passthrough when the client offers the source codec, otherwise
 * transcode only the audio to Opus. With an unknown source codec (service
 * not scanned yet) the transcode profile is used as well: it copies sources
 * which are Opus already.
 * Video: the track has the codec of the session (H.264 or H.265). A source
 * of that codec is passed through, any other source (MPEG-2 included) is
 * transcoded to it. A passed through source is transcoded as well when the
 * client cannot decode B frames and the channel is known to use them (or
 * switch_tc is set: they have just been detected). With an unknown channel
 * B frames are detected on the fly.
 * *vtc: video transcoded, *bdet: B frames are detected while streaming.
 */
static const char *
whep_pick_profile(whep_session_t *ws, const char *chuuid, int src_audio, int src_video,
                  const char *explicit_pro, int switch_tc,
                  int *transcode, int *vtc, int *bdet, const char **mode, const char **vmode)
{
  const char *name;
  int offer_has_src, bc, bw = 0, aac = ws->ws_xkind == WA_AAC || ws->ws_xkind == WA_LATM;
  int pv = whep_pick_vcodec(ws, src_video);

  ws->ws_pick_vcodec = pv;
  /* purely offer driven: the source audio is sent unchanged when the offer has its codec */
  offer_has_src = whep_akind_for(ws, src_audio) >= 0;
  *transcode = 0;
  if (!offer_has_src && ws->ws_have_audio_pt && ws->ws_xkind >= 0) {
#if ENABLE_LIBAV
    *transcode = 1;
#else
    tvhwarn(LS_WEBRTC, "whep: client cannot decode the source audio (%s) and "
            "libav is not compiled in, video only",
            src_audio == SCT_NONE ? "unknown" : streaming_component_type2txt(src_audio));
#endif
  } else if (!offer_has_src && src_audio != SCT_NONE) {
    tvhwarn(LS_WEBRTC, "whep: source audio %s is not in the offer and the offer has "
            "no Opus either, video only", streaming_component_type2txt(src_audio));
  } else if (ws->ws_bwe_atc && ws->ws_xkind == WA_OPUS && ws->ws_have_audio_pt && src_audio != SCT_NONE) {
#if ENABLE_LIBAV
    *transcode = 1;         /* little bandwidth: Opus 64 kbit/s (see whep_bwe_tick()) */
#endif
  }

  *vtc = 0;
  *bdet = 0;
  *vmode = "video passthrough";
  ws->ws_pick_mpv = 0;
  ws->ws_pick_explicit = explicit_pro != NULL;
  ws->ws_pick_atc_ok = 1;
  ws->ws_pick_bwtc = 0;
  ws->ws_pick_vneed = 0;
  ws->ws_pick_src_video = src_video;
  ws->ws_pick_novideo = 0;
  if (explicit_pro) {
    /*
     * the stream profile decides about the video: transcoded when it has a video codec other than copy;
     * the one the subscription gets, which the access rights may replace (whep_profile_allowed())
     */
    profile_t *xp = whep_profile_lookup(explicit_pro) == NULL ? NULL :
                    profile_find_by_list(ws->ws_access->aa_profiles, explicit_pro,
                                         "htsp", SUBSCRIPTION_PACKET | SUBSCRIPTION_HTSP);

    /* the audio follows the bandwidth (Opus 64 kbit/s) only where the profile converts it */
    ws->ws_pick_atc_ok = xp && whep_profile_converts(xp, "pro_acodec", "src_acodec", src_audio);

    if (xp && whep_profile_converts(xp, "pro_vcodec", "src_vcodec", src_video)) {
      *vtc = 1;
      *vmode = "video transcoded as the profile says";
    } else if (ws->ws_have_mpv && src_video == SCT_MPEG2VIDEO) {
      /* passed through MPEG-2: sent as MPV like without a profile */
      ws->ws_pick_mpv = 1;
      *vmode = "video passed through as the profile says (MPEG-2 as MPV, RFC 2250)";
    } else {
      *vmode = "video passed through as the profile says";
    }
  } else if (ws->ws_have_mpv && src_video == SCT_MPEG2VIDEO) {
    /* the client decodes MPEG-1/2 video (MPV, RFC 2250): B frames and all */
    ws->ws_pick_mpv = 1;
    *vmode = "video passthrough (MPEG-2 as MPV, RFC 2250)";
  } else if (ws->ws_bwe_tc && ws->ws_have_video_pt && pv == SCT_H264) {
#if ENABLE_LIBAV
    *vtc = 1;
    *vmode = "video transcode (bandwidth estimate)";
    ws->ws_pick_bwtc = 1;
    /* only for the bandwidth: the client could take the source video as it is */
    bw = !switch_tc && (src_video == SCT_NONE || src_video == pv) &&
         (ws->ws_bframes_ok || whep_bcache_get(chuuid) != 1);
#endif
  } else if (ws->ws_have_video_pt && src_video != SCT_NONE && src_video != pv &&
             SCT_ISVIDEO(src_video)) {
#if ENABLE_LIBAV
    *vtc = 1;
    *vmode = src_video == SCT_MPEG2VIDEO ? "video transcode (MPEG-2 source)" :
             "video transcode (source codec is not the codec of the session)";
#else
    *vmode = "video passthrough (source codec differs, no transcoder)";
#endif
  } else if (switch_tc && ws->ws_have_video_pt) {
    /* B frames (client without B frame support) or a source codec which
     * is not H.264 (not known beforehand) found while streaming */
#if ENABLE_LIBAV
    *vtc = 1;
    *vmode = "video transcode (B frames or source codec found while streaming)";
#endif
  } else if (ws->ws_bframes_ok) {
    *vmode = "video passthrough (client decodes B frames)";
  } else if (ws->ws_have_video_pt) {
    bc = whep_bcache_get(chuuid);
#if ENABLE_LIBAV
    if (bc == 1) {
      *vtc = 1;
      *vmode = "video transcode (B frames, cached)";
    } else
#endif
    {
      *vmode = bc == 0 ? "video passthrough (no B frames, cached)" :
               "video passthrough (checking for B frames)";
      if (bc < 0)
        *bdet = 1;
    }
  }

  if (explicit_pro) {
    *mode = "profile chosen by the client";
    return explicit_pro;
  }
  if (!*transcode)
    *mode = offer_has_src ? "audio passthrough (source codec is in the offer)" : "no audio";
  else
    *mode = src_audio == SCT_NONE ? "audio transcode (source unknown, copied if already the target)" :
            (aac ? "audio transcode to AAC (not in the offer, no Opus)" :
             offer_has_src ? "audio transcode to Opus 64 kbit/s (bandwidth)" :
                             "audio transcode to Opus (source not in the offer)");
  if (*vtc) {
    int hevc = pv == SCT_HEVC;

    if (*whep_vaapi_flag_c(pv) && !ws->ws_bwe_novaapi)
      name = hevc ? (*transcode ? WHEP_HEVC_VAAPI_NAME : WHEP_HEVC_VAAPI_ACOPY) :
                    (*transcode ? WHEP_VAAPI_PROFILE_NAME : WHEP_VAAPI_ACOPY_NAME);
    else if (!(bw && ws->ws_bwe_on) && (hevc ? whep_hevc_sw_ok : whep_sw_ok))   /* adaptive: VAAPI only */
      name = hevc ? (*transcode ? WHEP_HEVC_SW_NAME : WHEP_HEVC_SW_ACOPY) :
                    (*transcode ? WHEP_SW_PROFILE_NAME : WHEP_SW_ACOPY_NAME);
    else {
      *vtc = 0;
      *vmode = "video passthrough (no encoder available)";
      name = NULL;
    }
    if (name) {
      ws->ws_pick_vneed = !bw;
      if (*transcode && aac) {
        snprintf(ws->ws_pbuf, sizeof(ws->ws_pbuf), "%s-aac", name);
        return ws->ws_pbuf;
      }
      return name;
    }
  }
  return *transcode ? (aac ? WHEP_AAC_PROFILE_NAME : WHEP_OPUS_PROFILE_NAME) : "htsp";
}

/* global_lock must be held; the sub is not linked anywhere any more */
static void
whep_sub_destroy(whep_sub_t *su)
{
  whep_session_t *ws = su->su_ws;

  tvh_mutex_lock(&ws->ws_mutex);
  su->su_dead = 1;
  tvh_mutex_unlock(&ws->ws_mutex);
  /* no streaming callbacks after this */
  if (su->su_sub)
    subscription_unsubscribe(su->su_sub, UNSUBSCRIBE_FINAL);
  if (su->su_rec)
    whep_rec_stop(su->su_rec);
  if (su->su_prch_open)
    profile_chain_close(&su->su_prch);
  if (su->su_rec)
    whep_rec_destroy(su->su_rec);
  pktref_clear_queue(&su->su_gop);
  pktref_clear_queue(&su->su_agop);
  if (su->su_ss)
    streaming_start_unref(su->su_ss);
  free(su);
}

/* global_lock must be held: drop the subscription which was to replace the active one */
static void
whep_next_drop(whep_session_t *ws)
{
  whep_sub_t *su;

  tvh_mutex_lock(&ws->ws_mutex);
  su = ws->ws_next;
  ws->ws_next = NULL;
  ws->ws_next_ready = 0;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (su)
    whep_sub_destroy(su);
}

/* global_lock must be held: release the active subscription */
static void
whep_unsubscribe(whep_session_t *ws)
{
  whep_sub_t *su;

  whep_next_drop(ws);
  tvh_mutex_lock(&ws->ws_mutex);
  su = ws->ws_cur;
  ws->ws_cur = NULL;
  ws->ws_sub_failed = 0;
  ws->ws_nosub_since = getmonoclock();
  ws->ws_video.es_index = -1;
  ws->ws_mp2t.es_index = -1;
  whep_audio_unassign(ws);
  whep_queue_free(&ws->ws_video);       /* nothing of it goes out any more */
  whep_queue_free(&ws->ws_vother);
  whep_audio_queues_free(ws);
  tvh_mutex_unlock(&ws->ws_mutex);
  if (su)
    whep_sub_destroy(su);
}

/* global_lock must be held: release everything (active, standby, prepared) */
static void
whep_unsubscribe_all(whep_session_t *ws)
{
  whep_sub_t *su;

  whep_unsubscribe(ws);
  for (;;) {
    tvh_mutex_lock(&ws->ws_mutex);
    su = ws->ws_standby;
    ws->ws_standby = NULL;
    ws->ws_activate_req = 0;
    if (su == NULL) {
      su = TAILQ_FIRST(&ws->ws_preps);
      if (su)
        TAILQ_REMOVE(&ws->ws_preps, su, su_link);
    }
    tvh_mutex_unlock(&ws->ws_mutex);
    if (su == NULL)
      break;
    whep_sub_destroy(su);
  }
}

/*
 * global_lock must be held: the control command "stop" ends the playing
 * (and the standby) subscription only. The prepared ones stay (Kodi zaps as
 * stop + tune; the prepared channel is what makes that fast) until the client
 * withdraws them (prepare without them), the session ends or the idle timeout
 * (WHEP_IDLE_TIMEOUT, no subscription) expires.
 */
static void
whep_unsubscribe_playing(whep_session_t *ws)
{
  whep_sub_t *su;

  whep_unsubscribe(ws);
  tvh_mutex_lock(&ws->ws_mutex);
  su = ws->ws_standby;
  ws->ws_standby = NULL;
  ws->ws_activate_req = 0;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (su)
    whep_sub_destroy(su);
}

/*
 * Cached GOP of a subscription which becomes active: the video packets from
 * the last keyframe are sent back to back ("fast forward", see
 * whep_send_replay) so that a picture can be shown at once. The cached
 * audio packets which end at the last replayed picture (a few of them) go
 * out with the video, so that the audio starts with the first picture and
 * not only with the first live audio packet; the later audio is live.
 * ws_mutex is held, whep_start() has run.
 */
static void
whep_replay(whep_session_t *ws, whep_sub_t *su)
{
  th_pktref_t *pr;
  th_pkt_t *first = NULL, *last = NULL;
  int64_t pts0, nat_last, tl_now, vdelay;
  int n = 0, i;

  if (ws->ws_video.es_index < 0 || !su->su_gop_key || !rtcIsOpen(ws->ws_video.tr))
    return;
  TAILQ_FOREACH(pr, &su->su_gop, pr_link) {
    if (first == NULL)
      first = pr->pr_pkt;
    last = pr->pr_pkt;
    n++;
  }
  if (first == NULL)
    return;
  pts0 = first->pkt_pts != PTS_UNSET ? first->pkt_pts : first->pkt_dts;
  if (pts0 == PTS_UNSET)
    return;
  vdelay = (first->pkt_dts != PTS_UNSET && pts0 > first->pkt_dts) ? pts0 - first->pkt_dts : 0;
  nat_last = last->pkt_dts != PTS_UNSET ? last->pkt_dts + vdelay :
             (last->pkt_pts != PTS_UNSET ? last->pkt_pts : pts0);
  ws->ws_vdelay = vdelay;
  ws->ws_vdelay_set = 1;
  ws->ws_have_base = 1;
  ws->ws_base_video = 1;
  ws->ws_base_pts = pts0;
  whep_rebase(ws, 0);
  /* the last cached picture lands "now", live pictures follow naturally */
  tl_now = (getmonoclock() - ws->ws_mono0) * 9 / 100;
  ws->ws_replay_tl = ws->ws_mbb ? ws->ws_tl_last + 3600 + (int64_t)n * WHEP_REPLAY_STEP :
                     MAX(tl_now, ws->ws_tl_last + 3600 + 9000 + (int64_t)n * WHEP_REPLAY_STEP);
  ws->ws_tl_base = ws->ws_replay_tl - (nat_last - pts0);
  ws->ws_replay_n = n;
  /*
   * the mapping of the live packets (the cached pictures have a timing of their own, see
   * whep_send_replay()): it holds from the last cached picture on, which it maps to "now" as well;
   * sent before any packet (the hold of whep_rebase() covers it)
   */
  whep_timeline_event(ws, ws->ws_replay_tl);
  /*
   * The audio of the cache ends well before the last cached picture (audio muxed behind the video, or
   * a slower audio transcoder): a picture shown at once would run for that long without its audio, and
   * the receiver's lip sync has to pull the tracks together from there (it settles slowly, in the
   * wrong direction for seconds). Picture and audio start together after the difference instead.
   */
  if (!ws->ws_noahold && whep_audio_active(ws) && (pr = TAILQ_LAST(&su->su_agop, th_pktref_queue)) != NULL) {
    int64_t apts = pr->pr_pkt->pkt_pts != PTS_UNSET ? pr->pr_pkt->pkt_pts : pr->pr_pkt->pkt_dts;

    if (apts != PTS_UNSET && nat_last - apts > WHEP_REPLAY_AHOLD_MIN)
      ws->ws_hold_until = MAX(ws->ws_hold_until,
                              getmonoclock() + MIN((nat_last - apts) * 100 / 9, WHEP_REPLAY_AHOLD_MAX));
  }
  i = 0;
  TAILQ_FOREACH(pr, &su->su_gop, pr_link) {
    ws->ws_replay_i = i++;
    whep_packet(ws, pr->pr_pkt);
  }
  ws->ws_replay_n = 0;
  /* the pictures leave back to back: the queue they make on a slow path is our own and no reason
     for a lower estimate while it drains (and its feedback arrives) */
  if (ws->ws_bwe_on && ws->ws_bwe_est > 0) {
    int64_t drain = (int64_t)su->su_gop_bytes * 8 * 1000000 / ws->ws_bwe_est;

    tvh_mutex_lock(&ws->ws_bwe_mutex);
    ws->ws_bwe.quiet_us = MAX(ws->ws_hold_until, getmonoclock()) + MIN(drain + 500000, 2500000);
    tvh_mutex_unlock(&ws->ws_bwe_mutex);
  }
  /* the last replayed picture is "now": the base of the lag estimate */
  ws->ws_video.lag = getmonoclock() - (ws->ws_mono0 + ws->ws_replay_tl * 100 / 9);
  ws->ws_video.lag_valid = 1;

  /* the video is "now" in the timeline; hence the audio of the last 40 ms
   * (or at least the last two packets) before it and the audio after it
   * (it is ahead of the transcoded video) are due as well */
  if (whep_audio_active(ws)) {
    th_pktref_t *a0 = NULL;
    int an = 0;

    TAILQ_FOREACH(pr, &su->su_agop, pr_link) {
      th_pkt_t *ap = pr->pr_pkt;
      int64_t apts = ap->pkt_pts != PTS_UNSET ? ap->pkt_pts : ap->pkt_dts;

      if (apts == PTS_UNSET)
        continue;
      if (a0 == NULL && apts >= nat_last - WHEP_AREPLAY_BACK)
        a0 = pr;
    }
    if (a0 == NULL && (pr = TAILQ_LAST(&su->su_agop, th_pktref_queue)) != NULL)
      a0 = TAILQ_PREV(pr, th_pktref_queue, pr_link) ?: pr;
    for (an = 0, pr = a0; pr; pr = TAILQ_NEXT(pr, pr_link), an++)
      whep_packet(ws, pr->pr_pkt);
    tvhtrace(LS_WEBRTC, "whep: session %s: %d cached audio packets sent", ws->ws_id, an);
  }
  tvhinfo(LS_WEBRTC, "whep: session %s: cached GOP of %d pictures sent", ws->ws_id, n);
}

/*
 * Make before break: the cached pictures of the new subscription (from its keyframe) and its cached
 * audio continue the stream: the timeline is the one of the running stream (the keyframe follows the
 * last picture accepted, the timestamps of the subscriptions are not comparable), the lags of the
 * tracks stay (the audio comes from the same source), the pictures and audio packets queued for the
 * equalization of the old stream go out as scheduled, the new ones are queued behind them. Pictures
 * in front of the keyframe in the cache do not exist, the audio before it is sent when it is newer
 * than the last audio sent.
 * Returns 0 if it is not possible (the cached GOP is replayed then). ws_mutex held.
 */
static int
whep_mbb_feed(whep_session_t *ws, whep_sub_t *su)
{
  th_pktref_t *pr;
  th_pkt_t *first = NULL;
  whep_track_t *vt = &ws->ws_video, *at;
  int64_t pts0, vdelay, vts0, tl_idr;
  char ev[256];

  at = whep_audio_ref(ws);
  if (!vt->lag_valid || !ws->ws_have_base || vt->frames == 0 || ws->ws_vmpv || ws->ws_trick ||
      (whep_audio_active(ws) && !at->lag_valid))
    return 0;
  TAILQ_FOREACH(pr, &su->su_gop, pr_link) {
    first = pr->pr_pkt;
    break;
  }
  if (first == NULL || !su->su_gop_key)
    return 0;
  pts0 = first->pkt_pts != PTS_UNSET ? first->pkt_pts : first->pkt_dts;
  if (pts0 == PTS_UNSET)
    return 0;
  vdelay = (first->pkt_dts != PTS_UNSET && pts0 > first->pkt_dts) ? pts0 - first->pkt_dts : 0;
  vts0 = first->pkt_dts != PTS_UNSET ? first->pkt_dts + vdelay : pts0;
  tl_idr = ws->ws_tl_last + 3600;
  ws->ws_have_base = 1;
  ws->ws_base_video = 0;            /* the audio before the keyframe is needed as well */
  ws->ws_base_pts = vts0;
  ws->ws_tl_base = tl_idr;
  ws->ws_vdelay_set = 0;
  snprintf(ev, sizeof(ev), "{\"type\":\"timeline\",\"epoch\":%u,\"from_tl\":%"PRId64","
           "\"pts0\":%"PRId64",\"rate\":%d,\"dir\":%d}", ws->ws_epoch, ws->ws_tl_base,
           ws->ws_base_pts - ws->ws_dir * ws->ws_tl_base * ws->ws_rate / 100, ws->ws_rate, ws->ws_dir);
  whep_dc_send_start(ws, ev, 0);
  ws->ws_hold_until = getmonoclock() + WHEP_TL_HOLD;
  ws->ws_mbb_feed = 1;
  TAILQ_FOREACH(pr, &su->su_gop, pr_link)
    whep_packet(ws, pr->pr_pkt);
  TAILQ_FOREACH(pr, &su->su_agop, pr_link)
    whep_packet(ws, pr->pr_pkt);
  ws->ws_mbb_feed = 0;
  tvhinfo(LS_WEBRTC, "whep: session %s: switched: keyframe pts %"PRId64" at timeline %"PRId64" (%d pictures, %d audio packets)",
          ws->ws_id, vts0, tl_idr, su->su_gop_n, su->su_agop_n);
  return 1;
}

#if ENABLE_LIBAV
/* the typical bitrate of a source audio codec (kbit/s) */
static int
whep_bwe_akbps_src(int sct)
{
  switch (sct) {
  case SCT_AC3:         return 448;
  case SCT_EAC3:
  case SCT_MPEG2AUDIO:  return 256;
  case SCT_AAC:
  case SCT_MP4A:        return 128;
  default:              return 192;
  }
}
#endif

/*
 * The subscription feeds the tracks from now on (a new epoch). With a
 * prepared subscription the start message and the cached GOP are processed
 * here, otherwise the first live messages do it. No global_lock needed;
 * ws_mutex is held: it is taken in the same hold as the subscription leaves
 * its place (standby, next), so that its packets are never taken for those
 * of a prepared one meanwhile. Returns 1 when the housekeeping thread has to
 * be woken.
 */
static int
whep_activate_locked(whep_session_t *ws, whep_sub_t *su)
{
  int wake = 0;

  ws->ws_epoch++;
  ws->ws_cur = su;
  ws->ws_switch_tc = 0;         /* a request of the previous subscription (its start below asks again) */
  ws->ws_sub_failed = 0;
  ws->ws_nosub_since = 0;
  ws->ws_signal_last = 0;
  ws->ws_pli_last = 0;
  ws->ws_src_audio = su->su_src_audio;
  ws->ws_transcode = su->su_transcode;
  whep_pend_fail(ws, "stream changed");
  ws->ws_ts = whep_prch_timeshift(&su->su_prch) != NULL || su->su_rec != NULL;
  ws->ws_speed = ws->ws_rate = 100;
  ws->ws_dir = 1;
  ws->ws_trick = ws->ws_in_burst = ws->ws_seg_video = 0;
  ws->ws_pos = ws->ws_ts_start = ws->ws_ts_end = PTS_UNSET;
  ws->ws_ts_rshift = ws->ws_ts_full = 0;
  ws->ws_vtc = su->su_vtc;
  if (su->su_bwe_nom > 0) {
    /* its video encoder becomes the one the bandwidth estimate controls */
    ws->ws_bwe_nom = su->su_bwe_nom;
    ws->ws_bwe_vaapi = su->su_bwe_vaapi;
    ws->ws_bwe_cqp = su->su_bwe_cqp;
    ws->ws_bwe_roi = su->su_bwe_roi;
    ws->ws_bwe_vkbps = su->su_bwe_vkbps;
    ws->ws_bwe_qp = su->su_bwe_qp;
    ws->ws_bwe_h = su->su_bwe_h;
  }
  ws->ws_bdet = su->su_bdet;
  ws->ws_bdet_aus = ws->ws_bdet_i = 0;
  strlcpy(ws->ws_profile, su->su_profile, sizeof(ws->ws_profile));
  if (strcmp(ws->ws_chuuid, su->su_chuuid)) {
#if ENABLE_LIBAV
    if (ws->ws_bwe_atc)         /* the source audio of another channel, measured again after the return */
      ws->ws_bwe_askbps = whep_bwe_akbps_src(su->su_src_audio);
#endif
    ws->ws_aindex = -1;           /* a new bitrate or profile of the same source keeps the chosen audio */
    ws->ws_bwe_fullh = 0;         /* whep_start() takes it again, unless the size is reduced */
    ws->ws_idr_off = 0;
    ws->ws_idr_conv0 = h264_idr_converted(ws->ws_idr);
  }
  strlcpy(ws->ws_chuuid, su->su_chuuid, sizeof(ws->ws_chuuid));
  free(ws->ws_channel);
  ws->ws_channel = tvh_strdup(su->su_chname);
  if (!ws->ws_mbb) {
    whep_queue_free(&ws->ws_video);   /* make before break: the packets queued go out as scheduled */
    whep_audio_queues_free(ws);
  }
  ws->ws_video.es_index = -1;
  ws->ws_mp2t.es_index = -1;
  whep_audio_unassign(ws);
  ws->ws_video_key = 0;
  if (!ws->ws_mbb)
    ws->ws_have_base = 0;
  ws->ws_vdelay_set = 0;
  ws->ws_status_key[0] = '\0';
  if (ws->ws_dc >= 0)
    whep_dc_event_status(ws, "tuning", 0, -1, 1);
  tvhinfo(LS_WEBRTC, "whep: session %s: epoch %u: channel '%s', profile '%s'%s",
          ws->ws_id, ws->ws_epoch, su->su_chname, su->su_profile,
          su->su_ss ? " (running already)" : "");
  if (su->su_failed) {
    whep_dc_event_stop(ws, "error", su->su_fail_txt);
    ws->ws_sub_failed = 1;
    wake = 1;
  } else if (su->su_ss) {
    whep_start(ws, su->su_ss);
    if (!ws->ws_mbb || !whep_mbb_feed(ws, su))
      whep_replay(ws, su);
  }
  whep_sub_gop_clear(su);
  return wake;
}

static void
whep_activate(whep_session_t *ws, whep_sub_t *su)
{
  int wake;

  tvh_mutex_lock(&ws->ws_mutex);
  wake = whep_activate_locked(ws, su);
  tvh_mutex_unlock(&ws->ws_mutex);
  if (wake)
    whep_wakeup();
}

/*
 * Creates a subscription with its profile chain (not yet active).
 * global_lock must be held. Returns 0 or a negative code:
 * -1 profile not allowed, -2 profile chain, -3 subscribe failed (*error)
 */
#if ENABLE_LIBAV
static int whep_bwe_nominal(profile_t *pro, int *vaapi, int *cqp, int *roi);
#endif
#define WHEP_QP_MIN 18
#define WHEP_QP_MAX 45
#if ENABLE_LIBAV
static int whep_bwe_qp_start(whep_session_t *ws, int kbps);
#endif
#define WHEP_BWE_START_BOOST 4          /* QP steps added at the start after a bandwidth switch */

/* the codec (SCT_*) a stream profile converts to ("pro_vcodec", "pro_acodec"), SCT_UNKNOWN if not known; global_lock held */
static int
whep_profile_out(profile_t *pro, const char *codec)
{
#if ENABLE_LIBAV
  const char *vc = idnode_get_str(&pro->pro_id, codec);
  TVHCodecProfile *cp = vc && vc[0] ? codec_find_profile(vc) : NULL;
  const AVCodec *av = cp ? tvh_codec_profile_get_avcodec(cp) : NULL;

  if (av)
    return codec_id2streaming_component_type(av->id);
#endif
  return SCT_UNKNOWN;
}

/* a transcode profile without a codec ("Disabled": "pro_acodec", "pro_vcodec") drops that stream */
static int
whep_profile_drops(profile_t *pro, const char *codec)
{
  return !strcmp(pro->pro_id.in_class->ic_class, "profile-transcode") &&
         tvh_str_default(idnode_get_str(&pro->pro_id, codec), NULL) == NULL;
}

/*
 * Any of the source audio codecs (src_audios: SCT_MASK() bits) reaches the client through the
 * profile: passed through in a codec of the offer, or converted into one. global_lock held.
 */
static int
whep_profile_audio_reaches(whep_session_t *ws, profile_t *pro, uint32_t src_audios)
{
  int t, conv;

  if (whep_profile_drops(pro, "pro_acodec"))
    return 0;
  for (t = 0; t <= SCT_LAST; t++) {
    if (!(src_audios & SCT_MASK(t)))
      continue;
    conv = whep_profile_converts(pro, "pro_acodec", "src_acodec", t);
    if (whep_akind_for(ws, conv ? whep_profile_out(pro, "pro_acodec") : t) >= 0)
      return 1;
  }
  return 0;
}

/* the source video (src_video) reaches the client through the profile in a codec it negotiated */
static int
whep_profile_video_reaches(whep_session_t *ws, profile_t *pro, int src_video)
{
  int t = src_video;

  if (whep_profile_drops(pro, "pro_vcodec"))
    return 0;
  if (whep_profile_converts(pro, "pro_vcodec", "src_vcodec", src_video))
    t = whep_profile_out(pro, "pro_vcodec");
  return (t == SCT_MPEG2VIDEO && ws->ws_have_mpv) || (t == SCT_H264 && ws->ws_vpt264 > 0) ||
         (t == SCT_HEVC && ws->ws_vpt265 > 0);
}

/*
 * The profile a channel subscription uses for pname (vtc: whep_pick_profile() wants the video
 * converted), NULL if it is not allowed; global_lock is held. An automatic choice which the
 * access rights replace by one that passes through a video the client cannot decode is refused
 * (a conversion for the bandwidth only may pass the video through; a recording without video is
 * not checked), as is one that converts the video to a codec the session did not negotiate,
 * one that drops the video for an offer without audio, one without audio for a source with audio,
 * or one through which none of the source audio codecs (src_audios: SCT_MASK() bits of the
 * scanned services or of the recording, 0: not known) reaches a codec of the offer. Which of
 * them such a fallback delivers depends on the service the scheduler runs, the track limit of
 * the profile and the stream selection: whep_start() checks the streams that actually arrive
 * and fails the subscription the same way ("profile not allowed") when none of them is in a
 * codec of the offer, and the channel that tune displaced plays on (whep_zap_back()).
 */
static profile_t *
whep_profile_allowed(whep_session_t *ws, const char *pname, int vtc, int src_audio,
                     uint32_t src_audios)
{
  profile_t *want = whep_profile_lookup(pname), *pro;
  int conv, out;

  /* an unknown profile name is an error (profile_find_by_list() would fall back to "htsp") */
  if (want == NULL)
    return NULL;
  pro = profile_find_by_list(ws->ws_access->aa_profiles, pname,
                             "htsp", SUBSCRIPTION_PACKET | SUBSCRIPTION_HTSP);
  if (pro == NULL || pro == want || ws->ws_pick_explicit)
    return pro;
  if (!ws->ws_pick_novideo && (vtc || ws->ws_have_video_pt || ws->ws_pick_mpv)) {
    /* without audio in the offer the video is all the client gets */
    if (!ws->ws_have_audio_pt && whep_profile_drops(pro, "pro_vcodec")) {
      whep_profile_refused(ws, profile_get_name(pro), pname, "video");
      return NULL;
    }
    /* also when the profile asked for passes the video through: the fallback may convert it */
    conv = whep_profile_converts(pro, "pro_vcodec", "src_vcodec", ws->ws_pick_src_video);
    out = conv ? whep_profile_out(pro, "pro_vcodec") : SCT_NONE;
    /* converted: into any video codec the session negotiated (the start switches the packetizer) */
    if (conv ? !((out == SCT_MPEG2VIDEO && ws->ws_have_mpv) ||
                 (out == SCT_H264 && ws->ws_vpt264 > 0) || (out == SCT_HEVC && ws->ws_vpt265 > 0)) :
               vtc && ws->ws_pick_vneed) {
      whep_profile_refused(ws, profile_get_name(pro), pname, "video");
      return NULL;
    }
  }
  if (src_audio != SCT_NONE && ws->ws_have_audio_pt &&
      (whep_profile_drops(pro, "pro_acodec") ||
       (src_audios && !whep_profile_audio_reaches(ws, pro, src_audios | SCT_MASK(src_audio))))) {
    whep_profile_refused(ws, profile_get_name(pro), pname, "audio");
    return NULL;
  }
  return pro;
}

/*
 * What the profile of the subscription does with the source audio codecs (all are re-encoded
 * with reencode), for whep_xcode_audio_select(). global_lock held.
 */
static void
whep_sub_audio_conv(whep_sub_t *su, profile_t *pro, int reencode)
{
  int t;

  su->su_aconv = 0;
  su->su_aout = whep_profile_out(pro, "pro_acodec");
  for (t = 0; t <= SCT_LAST; t++)
    if (SCT_ISAUDIO(t) && (reencode ? su->su_aout != SCT_UNKNOWN :
                                      whep_profile_converts(pro, "pro_acodec", "src_acodec", t)))
      su->su_aconv |= SCT_MASK(t);
}

/*
 * A prepared or zap-back subscription keeps its low weight with a profile which forces its
 * priority as well (profile_chain_weight() ignores the custom one): only the subscription the
 * viewer tunes to gets that of the profile. The weight and the scheduler order change
 * together. global_lock held.
 */
static void
whep_sub_background(th_subscription_t *s, int weight)
{
  subscription_change_weight_raw(s, weight);
}

/*
 * global_lock held, after whep_pick_profile(): the bandwidth modes of the session for a new
 * subscription. The state of the client's last session (whep_bwe_mem_load()) meets its first
 * one here: what its pick cannot use is dropped (and so not kept for the next session).
 */
static void
whep_sub_bwe_init(whep_session_t *ws, whep_sub_t *su)
{
  if (ws->ws_bwe_mem) {
    ws->ws_bwe_mem = 0;
    if (ws->ws_bwe_tc && (su->su_explicit || !ws->ws_pick_bwtc))
      ws->ws_bwe_tc = ws->ws_bwe_vkbps = ws->ws_bwe_qp = ws->ws_bwe_h = 0;
    if (ws->ws_bwe_atc && !su->su_atc_ok)
      ws->ws_bwe_atc = 0;
    ws->ws_bwe_aone = ws->ws_bwe_tc || ws->ws_bwe_atc;
  }
  su->su_bwe_tc = ws->ws_bwe_tc;
  su->su_bwe_atc = ws->ws_bwe_atc;
  su->su_bwe_vkbps = ws->ws_bwe_vkbps;
  su->su_bwe_qp = ws->ws_bwe_qp;
  su->su_bwe_h = ws->ws_bwe_h;
}

#if ENABLE_LIBAV
/*
 * global_lock held: the bitrates the bandwidth estimate asks for (see whep_bwe_tick()) on the
 * transcoder of su; areenc: all its audio is re-encoded. The encoder settings stay with the
 * subscription until whep_activate() (a prepared channel must not change those of the encoder the
 * session has).
 */
static void
whep_sub_bwe_rc(whep_session_t *ws, whep_sub_t *su, profile_t *pro, int areenc)
{
  streaming_target_t *tc = su->su_prch.prch_sharer->prsh_transcoder;
  int vtc = su->su_vtc, src_audio = su->su_src_audio;

  if (vtc) {
    su->su_bwe_nom = whep_bwe_nominal(pro, &su->su_bwe_vaapi, &su->su_bwe_cqp, &su->su_bwe_roi);
    if (su->su_bwe_vkbps > su->su_bwe_nom)
      su->su_bwe_vkbps = su->su_bwe_nom;
    if (!su->su_bwe_cqp)
      su->su_bwe_qp = su->su_bwe_h = 0;   /* only the QP control steps the size back up */
  }
  if (vtc && su->su_bwe_cqp && su->su_bwe_qp <= 0) {
    su->su_bwe_qp = whep_bwe_qp_start(ws, su->su_bwe_vkbps ? su->su_bwe_vkbps : su->su_bwe_nom);
    /*
     * The switch to transcoding is made on a congested link: the first picture (a key frame) and the
     * first second must not overshoot the target, the QP controller lifts the quality afterwards
     * (3 QP per second) - an overshoot fills the queue of the link and the picture freezes.
     */
    if (ws->ws_bwe_tc && WHEP_BWE_START_BOOST > 0)
      su->su_bwe_qp = MIN(su->su_bwe_qp + WHEP_BWE_START_BOOST, WHEP_QP_MAX);
  }
  /* without adaptation the rate control of a profile chosen by the client stays as it is */
  if (config.webrtc_bwe_mode > 0 || !ws->ws_pick_explicit) {
    transcoder_set_rc(tc, vtc ? su->su_bwe_vkbps : 0, ws->ws_bwe_atc ? 64 : 0,
                      vtc && su->su_bwe_cqp ? su->su_bwe_qp : 0, vtc ? su->su_bwe_h : 0);
    if (areenc)
      transcoder_set_audio_reencode(tc, 1);
    /* the bandwidth event tells it: the audio (the best source stream) is re-encoded to Opus */
    su->su_opus64 = ws->ws_bwe_atc && su->su_aout == SCT_OPUS &&
                    (areenc || (src_audio != SCT_NONE && src_audio <= SCT_LAST &&
                                (su->su_aconv & SCT_MASK(src_audio))));
  }
}
#endif

static int
whep_sub_create(whep_session_t *ws, channel_t *ch, const char *pname,
                int src_audio, int transcode, int vtc, int bdet, int weight,
                uint32_t ts_period, whep_sub_t **out, int *error)
{
  profile_t *pro;
  whep_sub_t *su;
  int areenc;

  pro = whep_profile_allowed(ws, pname, vtc, src_audio, whep_audio_types(ch));
  if (pro == NULL)
    return -1;

  su = tvh_calloc(1, sizeof(*su));
  su->su_ws = ws;
  su->su_vidx = su->su_aidx = -1;
  TAILQ_INIT(&su->su_gop);
  TAILQ_INIT(&su->su_agop);
  idnode_uuid_as_str(&ch->ch_id, su->su_chuuid);
  strlcpy(su->su_chname, channel_get_name(ch, channel_blank_name), sizeof(su->su_chname));
  strlcpy(su->su_profile, profile_get_name(pro), sizeof(su->su_profile));   /* the one in use (ACL fallback) */
  strlcpy(su->su_want, pname, sizeof(su->su_want));
  su->su_fallback = !ws->ws_pick_explicit && strcmp(su->su_profile, su->su_want);
  su->su_src_audio = src_audio;
  su->su_transcode = transcode;
  su->su_vtc = vtc;
  su->su_vcodec = ws->ws_pick_mpv ? SCT_MPEG2VIDEO : ws->ws_pick_vcodec;  /* a transcoder delivers the codec of the session */
  su->su_bdet = bdet;
  su->su_explicit = ws->ws_pick_explicit;
  su->su_atc_ok = ws->ws_pick_atc_ok;
  whep_sub_bwe_init(ws, su);
  /*
   * Opus 64 kbit/s for the bandwidth: a profile of WHEP re-encodes every audio stream then
   * (its source codec list leaves native Opus as it is, which would keep its bitrate)
   */
  areenc = ws->ws_bwe_atc && !ws->ws_pick_explicit && !su->su_fallback;
  whep_sub_audio_conv(su, pro, areenc);
  streaming_target_init(&su->su_input, &whep_input_ops, su, 0);

  profile_chain_init(&su->su_prch, pro, ch, 1);
  su->su_prch.prch_exclusive = 1;   /* the transcoder takes the settings of this session */
  su->su_prch_open = 1;
  if (profile_chain_work(&su->su_prch, &su->su_input, ts_period)) {
    tvherror(LS_WEBRTC, "whep: unable to create profile chain '%s'", profile_get_name(pro));
    whep_sub_destroy(su);
    return -2;
  }
#if ENABLE_LIBAV
  if (su->su_prch.prch_sharer && su->su_prch.prch_sharer->prsh_transcoder) {
    transcoder_set_audio_select(su->su_prch.prch_sharer->prsh_transcoder,
                                whep_xcode_audio_select, su);
    whep_sub_bwe_rc(ws, su, pro, areenc);
  }
#endif
  if (whep_prch_timeshift(&su->su_prch))   /* no big read ahead: the RTP timeline follows the delivery */
    timeshift_set_play_buf(whep_prch_timeshift(&su->su_prch), WHEP_TS_PLAY_BUF);
  if (ws->ws_early && su->su_prch.prch_gh) {
    globalheaders_set_early(su->su_prch.prch_gh, 1);
    globalheaders_set_early_video(su->su_prch.prch_gh, su->su_vcodec);  /* the one to send */
    su->su_early = 1;
  }
  if (su->su_prch.prch_gh)
    globalheaders_set_early_audio_select(su->su_prch.prch_gh, whep_early_audio_select, ws);
  su->su_sub = subscription_create_from_channel(&su->su_prch, NULL, weight, "WHEP",
                                                SUBSCRIPTION_PACKET | SUBSCRIPTION_STREAMING,
                                                ws->ws_peer, ws->ws_username, ws->ws_ua,
                                                error);
  if (su->su_sub == NULL) {
    whep_sub_destroy(su);
    return -3;
  }
  if (weight > 0)
    whep_sub_background(su->su_sub, weight);
  *out = su;
  return 0;
}


/* ------------------------------------------------------------------ */
/* Recordings                                                          */
/* ------------------------------------------------------------------ */

static void whep_demote_cur(whep_session_t *ws, const char *newch, int keep);
static int whep_next_due(whep_session_t *ws, int64_t now);

static int
whep_rec_src_video(whep_rec_t *rec)
{
  const streaming_start_t *ss = whep_rec_ss(rec);
  int i;

  for (i = 0; i < ss->ss_num_components; i++)
    if (SCT_ISVIDEO(ss->ss_components[i].es_type))
      return ss->ss_components[i].es_type;
  return SCT_NONE;
}

static int
whep_rec_src_audio(const whep_session_t *ws, whep_rec_t *rec, const char *uuid)
{
  const streaming_start_t *ss = whep_rec_ss(rec);
  int i, type = SCT_NONE;
  int64_t sc, bsc = -1;

  for (i = 0; i < ss->ss_num_components; i++) {
    const streaming_start_component_t *c = &ss->ss_components[i];

    if (!SCT_ISAUDIO(c->es_type) || c->es_receiver_mix)
      continue;
    sc = whep_audio_score(ws, c->es_type, c->es_lang, c->es_audio_type, c->es_channels, c->es_index,
                          whep_achosen(ws, whep_aindex_for(ws, uuid), c->es_pid, c->es_lang, c->es_audio_type));
    if (sc > bsc) {
      bsc = sc;
      type = c->es_type;
    }
  }
  return type;
}

/* ws_mutex held: the end of the recording for the client (nomedia: a seek before it played nothing) */
static void
whep_rec_eof_send(whep_session_t *ws, int64_t pos, int nomedia)
{
  char out[96];

  tvhinfo(LS_WEBRTC, "whep: session %s: end of the recording at %"PRId64" ms%s", ws->ws_id, pos,
          nomedia ? " (nothing playable after the seek)" : "");
  snprintf(out, sizeof(out), "{\"type\":\"eof\",\"pos\":%"PRId64"%s}", pos,
           nomedia ? ",\"nomedia\":true" : "");
  whep_ts_event(ws, 1);
  whep_dc_send_start(ws, out, 0);     /* a late control channel gets it after the start event */
}

/*
 * ws_mutex held: a seek in progress (its success drops an end of the old position, a failure keeps it);
 * the recording reader may still work on it after the request timed out
 */
static int
whep_pend_seek(whep_session_t *ws)
{
  int i;

  for (i = 0; i < ws->ws_npend; i++)
    if (ws->ws_pend[i].kind == WHEP_PEND_SKIP)
      return 1;
  return ws->ws_cur && ws->ws_cur->su_rec && whep_rec_cmd_busy(ws->ws_cur->su_rec, 1, 0);
}

/* ws_mutex held, whep_thread: the end waits for the packets held back by the pacing (whep_flush()) */
static void
whep_rec_eof_check(whep_session_t *ws)
{
  if (!ws->ws_eof_pend || whep_queued(ws) || whep_pend_seek(ws))
    return;
  ws->ws_eof_pend = 0;
  if (!ws->ws_closing && ws->ws_eof_epoch == ws->ws_epoch && ws->ws_cur &&
      ws->ws_cur->su_rec && !ws->ws_cur->su_dead)
    whep_rec_eof_send(ws, ws->ws_eof_pos, ws->ws_eof_nomedia);
}

/* the recording reached its end and everything has been delivered to the session */
static void
whep_rec_ev_eof(void *opaque, int64_t pos, int nomedia)
{
  whep_sub_t *su = opaque;
  whep_session_t *ws = su->su_ws;

  tvh_mutex_lock(&ws->ws_mutex);
  if (!ws->ws_closing && !su->su_dead && su == ws->ws_cur) {
    if (whep_queued(ws) || whep_pend_seek(ws)) {
      /* the last packets are still paced (the client may end the session on the event), or a
         seek may move away from the end */
      ws->ws_eof_pend = 1;
      ws->ws_eof_epoch = ws->ws_epoch;
      ws->ws_eof_pos = pos;
      ws->ws_eof_nomedia = nomedia;
      ws->ws_pace_q = 1;
      whep_wakeup();
    } else {
      whep_rec_eof_send(ws, pos, nomedia);
    }
  }
  tvh_mutex_unlock(&ws->ws_mutex);
}

/* global_lock is held */
static int
whep_rec_ev_busy(void *opaque)
{
  whep_sub_t *su = opaque;
  dvr_entry_t *de;

  if (su == NULL)
    return 0;                     /* the start failed: the subscription is gone */
  de = dvr_entry_find_by_uuid(su->su_chuuid);
  return de != NULL && de->de_sched_state == DVR_RECORDING;
}

/* no lock: 2 the control channel of the session is open (connected, if the offer has none; or not
   opened WHEP_EV_HOLD after the connection: not used), 1 connected */
static int
whep_rec_ev_ready(void *opaque)
{
  whep_sub_t *su = opaque;
  whep_session_t *ws = su->su_ws;
  int r;

  tvh_mutex_lock(&ws->ws_mutex);
  if (ws->ws_closing ||
      (ws->ws_connected && (ws->ws_dc >= 0 ? rtcIsOpen(ws->ws_dc) : !ws->ws_dc_offered)) ||
      whep_dc_given_up(ws, getmonoclock()))
    r = 2;
  else
    r = ws->ws_connected ? 1 : 0;
  tvh_mutex_unlock(&ws->ws_mutex);
  return r;
}

/* global_lock must be held; the profile resolved at the start (a seek rebuilds the chain with it):
   exactly that one, a removed or disabled profile is an error (no fallback to another one, which
   might produce a codec the session did not negotiate) */
static int
whep_rec_chain(whep_session_t *ws, whep_sub_t *su, int *error)
{
  profile_t *pro = profile_find_by_uuid(su->su_prouuid);

  if (!profile_verify(pro, SUBSCRIPTION_PACKET | SUBSCRIPTION_HTSP))
    return -1;
  profile_chain_init(&su->su_prch, pro, su->su_rec, 1);
  su->su_prch.prch_exclusive = 1;
  if (profile_chain_work(&su->su_prch, whep_rec_sink(su->su_rec), 0)) {
    tvherror(LS_WEBRTC, "whep: unable to create profile chain '%s'", profile_get_name(pro));
    profile_chain_close(&su->su_prch);
    return -2;
  }
#if ENABLE_LIBAV
  if (su->su_prch.prch_sharer && su->su_prch.prch_sharer->prsh_transcoder) {
    transcoder_set_audio_select(su->su_prch.prch_sharer->prsh_transcoder,
                                whep_xcode_audio_select, su);
    whep_sub_bwe_rc(ws, su, pro, 0);   /* also for a new chain after a seek */
  }
#endif
  tvh_mutex_lock(&ws->ws_mutex);   /* whep_bwe_tick() reads the chain without global_lock */
  su->su_prch_open = 1;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (su->su_prch.prch_gh)
    globalheaders_set_early_audio_select(su->su_prch.prch_gh, whep_early_audio_select, ws);
  return 0;
}

/* global_lock is held: a new profile chain after a seek (transcoders are reset this way) */
static streaming_target_t *
whep_rec_ev_rebuild(void *opaque)
{
  whep_sub_t *su = opaque;
  whep_session_t *ws = su->su_ws;
  profile_t *pro = profile_find_by_uuid(su->su_prouuid);
  int vout, aout;

  tvh_mutex_lock(&ws->ws_mutex);   /* see whep_bwe_tick() */
  su->su_prch_open = 0;
  tvh_mutex_unlock(&ws->ws_mutex);
  profile_chain_close(&su->su_prch);
  /* the profile now produces other codecs: the session keeps its tracks (the start of the new
     chain is not delivered), so the seek fails */
  if (pro) {
    uint32_t amask = whep_ss_audio_types(whep_rec_ss(su->su_rec));
    int t, achg = 0;

    vout = whep_profile_out(pro, "pro_vcodec");
    aout = whep_profile_out(pro, "pro_acodec");
    for (t = 0; t <= SCT_LAST; t++)
      if ((amask & SCT_MASK(t)) &&
          ((su->su_aconv & SCT_MASK(t)) ? su->su_aout : t) !=
          (whep_profile_converts(pro, "pro_acodec", "src_acodec", t) ? aout : t))
        achg = 1;
    if (vout != su->su_vout || achg) {
      tvherror(LS_WEBRTC, "whep: session %s: profile '%s' changed its codecs", ws->ws_id,
               profile_get_name(pro));
      return NULL;
    }
    whep_sub_audio_conv(su, pro, 0);
  }
  if (whep_rec_chain(ws, su, NULL))
    return NULL;
  return su->su_prch.prch_st;
}

static const whep_rec_ops_t whep_rec_ops = {
  .eof     = whep_rec_ev_eof,
  .rebuild = whep_rec_ev_rebuild,
  .busy    = whep_rec_ev_busy,
  .ready   = whep_rec_ev_ready,
};

/*
 * Starts the playback of a recording as the active source of the session.
 * global_lock must be held. rec belongs to the caller until 0 is returned.
 */
static int
whep_do_rec(whep_session_t *ws, whep_rec_t *rec, const char *explicit_pro, int switch_tc,
            int64_t start_ms, int *error)
{
  const char *mode, *vmode, *pname;
  const streaming_start_t *ss = whep_rec_ss(rec);
  htsmsg_t *ri = whep_rec_info(rec);
  char uuid[UUID_HEX_SIZE], title[128];
  int src_audio, src_video, transcode, vtc, bdet, sync = 1;
  whep_sub_t *su;
  profile_t *pro;

  strlcpy(uuid, htsmsg_get_str(ri, "uuid") ?: "", sizeof(uuid));
  strlcpy(title, htsmsg_get_str(ri, "title") ?: "", sizeof(title));
  htsmsg_destroy(ri);
  src_audio = whep_rec_src_audio(ws, rec, uuid);
  src_video = whep_rec_src_video(rec);
  pname = whep_pick_profile(ws, uuid, src_audio, src_video, explicit_pro, switch_tc,
                            &transcode, &vtc, &bdet, &mode, &vmode);
  tvhinfo(LS_WEBRTC, "whep: session %s: recording '%s': source audio %s video %s, %s, %s, profile '%s'",
          ws->ws_id, title,
          src_audio == SCT_NONE ? "unknown" : streaming_component_type2txt(src_audio),
          src_video == SCT_NONE ? "unknown" : streaming_component_type2txt(src_video),
          mode, vmode, pname);
  /* by the full name (an unknown one is an error, like for a channel), before the playing one is replaced */
  ws->ws_pick_novideo = src_video == SCT_NONE;
  pro = whep_profile_allowed(ws, pname, vtc, src_audio, whep_ss_audio_types(ss));
  if (pro == NULL)
    return -1;
  /* a recording of which neither the audio nor the video reaches a codec of the offer plays nothing */
  if (!whep_profile_audio_reaches(ws, pro, whep_ss_audio_types(ss)) &&
      (src_video == SCT_NONE || !whep_profile_video_reaches(ws, pro, src_video))) {
    tvhwarn(LS_WEBRTC, "whep: session %s: recording '%s': no codec of the offer, profile '%s'",
            ws->ws_id, title, profile_get_name(pro));
    return -4;
  }

  whep_demote_cur(ws, uuid, 0);

  su = tvh_calloc(1, sizeof(*su));
  su->su_ws = ws;
  su->su_vidx = su->su_aidx = -1;
  TAILQ_INIT(&su->su_gop);
  TAILQ_INIT(&su->su_agop);
  strlcpy(su->su_chuuid, uuid, sizeof(su->su_chuuid));
  strlcpy(su->su_chname, title, sizeof(su->su_chname));
  strlcpy(su->su_profile, profile_get_name(pro), sizeof(su->su_profile));   /* the one in use (ACL fallback) */
  strlcpy(su->su_want, pname, sizeof(su->su_want));
  su->su_fallback = !ws->ws_pick_explicit && strcmp(su->su_profile, su->su_want);
  idnode_uuid_as_str(&pro->pro_id, su->su_prouuid);
  su->su_vout = whep_profile_out(pro, "pro_vcodec");
  su->su_src_audio = src_audio;
  su->su_transcode = transcode;
  su->su_vtc = vtc;
  su->su_vcodec = ws->ws_pick_mpv ? SCT_MPEG2VIDEO : ws->ws_pick_vcodec;
  su->su_bdet = bdet;
  su->su_explicit = ws->ws_pick_explicit;
  su->su_atc_ok = ws->ws_pick_atc_ok;
  whep_sub_bwe_init(ws, su);
  whep_sub_audio_conv(su, pro, 0);    /* no re-encoding of all audio: a seek rebuilds the chain with its codecs */
  su->su_rec = rec;
  streaming_target_init(&su->su_input, &whep_input_ops, su, 0);
  {
    int rc = whep_rec_chain(ws, su, error);

    if (rc) {
      su->su_rec = NULL;          /* the caller keeps it */
      whep_sub_destroy(su);
      return rc;
    }
  }
#if ENABLE_LIBAV
  if (su->su_prch.prch_sharer && su->su_prch.prch_sharer->prsh_transcoder)
    sync = 0;
#endif
  whep_activate(ws, su);
  if (whep_rec_run(rec, &su->su_input, su->su_prch.prch_st, sync, start_ms, &whep_rec_ops, su)) {
    su->su_rec = NULL;            /* the caller keeps it */
    whep_unsubscribe(ws);         /* drops su, which is the active subscription */
    *error = SM_CODE_UNDEFINED_ERROR;
    return -3;
  }
  return 0;
}

/*
 * global_lock held, the switch of a recording (see whep_switch()): play it again from the same
 * position, transcoded or with the new rate control (a new chain; the timeline goes on as after a
 * tune, the picture resumes at the keyframe before the position)
 */
static void
whep_rec_restart(whep_session_t *ws, int sw)
{
  whep_sub_t *old;
  whep_rec_t *rec;
  int64_t pos;
  int error = 0, paused;
  char want[48] = "";

  tvh_mutex_lock(&ws->ws_mutex);
  old = ws->ws_cur;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (old == NULL || old->su_rec == NULL)
    return;
  if (!sw && old->su_explicit)
    strlcpy(want, old->su_want, sizeof(want));   /* the bandwidth keeps the client's profile */
  rec = old->su_rec;
  whep_rec_stop(rec);
  pos = whep_rec_pos(rec);
  tvh_mutex_lock(&ws->ws_mutex);
  /* the last frame sent (the same time base, the client's position): the frames still held back
     for the pacing are played again instead of being skipped */
  if (ws->ws_pos != PTS_UNSET && ws->ws_pos >= 0 && ws->ws_pos < pos)
    pos = ws->ws_pos;
  old->su_rec = NULL;             /* kept for the new subscription */
  paused = ws->ws_speed == 0;     /* the stopped reader confirms nothing more */
  if (sw)
    whep_dc_event_stop(ws, "codec-change", "switching to video transcoding");
  else
    whep_dc_event_stop(ws, "bandwidth", "adapting to the bandwidth of the client");
  tvh_mutex_unlock(&ws->ws_mutex);
  if (paused)
    whep_rec_set_speed(rec, WHEP_REC_SPEED_AUTO + 0);   /* the confirmed pause: queued before the reader starts */
  if (whep_do_rec(ws, rec, want[0] ? want : NULL, sw, pos, &error)) {
    int stale;

    tvh_mutex_lock(&ws->ws_mutex);
    whep_dc_event_stop(ws, "error", "unable to switch to video transcoding");
    stale = ws->ws_cur == old;    /* rejected before the old one was replaced: it has no reader */
    tvh_mutex_unlock(&ws->ws_mutex);
    whep_rec_destroy(rec);
    if (stale)
      whep_unsubscribe(ws);
  }
}

/* a prepared subscription of the channel with the profile the tune would use */
static uint32_t whep_ts_period(void);

/* the timeshift buffer is written only after the first pause */
static int
whep_ts_ondemand(void)
{
#if ENABLE_TIMESHIFT
  return timeshift_conf.ondemand;
#else
  return 0;
#endif
}

/*
 * Timeshift period of a prepared subscription: a buffer when the session wants
 * timeshift and the timeshift is on demand (written only after the first pause).
 * A continuous timeshift would fill the shared store with channels nobody watches,
 * so there prepared channels get none and are not promoted for such a session.
 */
static uint32_t
whep_prep_ts_period(whep_session_t *ws)
{
  return ws->ws_ts_on && whep_ts_ondemand() ? whep_ts_period() : 0;
}

static whep_sub_t *
whep_prep_find(whep_session_t *ws, const char *chuuid, const char *pname)
{
  whep_sub_t *su;

  TAILQ_FOREACH(su, &ws->ws_preps, su_link)
    if (!su->su_failed && !strcmp(su->su_chuuid, chuuid) && !strcmp(su->su_profile, pname) &&
        (!su->su_early || ws->ws_early))
      return su;
  return NULL;
}

/*
 * Release prepared subscriptions which are failed, expired or too many
 * (oldest first, the listed ones last). global_lock must be held.
 */
static void
whep_prep_trim(whep_session_t *ws, int64_t now)
{
  whep_sub_t *su, *victim;
  channel_t *ch;
  char uuid[UUID_HEX_SIZE];
  int n, redo, listed, error, transcode, vtc, bdet, src_audio;
  const char *mode, *vmode, *pname;

  for (;;) {
    victim = NULL;
    n = 0;
    tvh_mutex_lock(&ws->ws_mutex);
    TAILQ_FOREACH(su, &ws->ws_preps, su_link) {
      n++;
      if (su->su_failed || (su->su_expire && su->su_expire <= now))
        victim = su;
    }
    if (victim == NULL && n > WHEP_PREP_TOTAL) {
      TAILQ_FOREACH(su, &ws->ws_preps, su_link)
        if (!su->su_listed) {
          victim = su;
          break;
        }
      if (victim == NULL)
        victim = TAILQ_FIRST(&ws->ws_preps);
    }
    if (victim)
      TAILQ_REMOVE(&ws->ws_preps, victim, su_link);
    tvh_mutex_unlock(&ws->ws_mutex);
    if (victim == NULL)
      break;
    tvhinfo(LS_WEBRTC, "whep: session %s: prepared channel '%s' released (%s)", ws->ws_id,
            victim->su_chname, victim->su_failed ? victim->su_fail_txt : "expired");
    redo = victim->su_redo;
    listed = victim->su_listed;
    strlcpy(uuid, victim->su_chuuid, sizeof(uuid));
    whep_sub_destroy(victim);
    if (redo && (ch = channel_find_by_uuid(uuid)) != NULL) {
      src_audio = whep_best_audio_type(ws, ch);
      pname = whep_pick_profile(ws, uuid, src_audio, whep_source_video(ch), NULL, 0,
                                &transcode, &vtc, &bdet, &mode, &vmode);
      if (!whep_sub_create(ws, ch, pname, src_audio, transcode, vtc, bdet,
                           WHEP_PREP_WEIGHT, whep_prep_ts_period(ws), &victim, &error)) {
        victim->su_listed = listed;
        tvhinfo(LS_WEBRTC, "whep: session %s: channel '%s' prepared again: %s, %s, profile '%s'",
                ws->ws_id, victim->su_chname, mode, vmode, pname);
        tvh_mutex_lock(&ws->ws_mutex);
        TAILQ_INSERT_TAIL(&ws->ws_preps, victim, su_link);
        tvh_mutex_unlock(&ws->ws_mutex);
      }
    }
  }
}

/* any prepared subscription to release? ws_mutex must be held */
static int
whep_prep_due(whep_session_t *ws, int64_t now)
{
  whep_sub_t *su;

  TAILQ_FOREACH(su, &ws->ws_preps, su_link)
    if (su->su_failed || (su->su_expire && su->su_expire <= now))
      return 1;
  return 0;
}

/*
 * The active subscription is replaced: keep it running as a prepared one
 * (zap-back for 30 s) with a low weight, or release it. global_lock held.
 */
static void
whep_demote_cur(whep_session_t *ws, const char *newch, int keep)
{
  whep_sub_t *su, *s;
  int64_t now = getmonoclock();
  int shifted;

  whep_next_drop(ws);
  tvh_mutex_lock(&ws->ws_mutex);
  su = ws->ws_cur;
  shifted = ws->ws_ts && (ws->ws_speed != 100 || whep_ts_shift(ws) > 1000);
  ws->ws_cur = NULL;
  ws->ws_sub_failed = 0;
  ws->ws_nosub_since = now;
  TAILQ_FOREACH(s, &ws->ws_preps, su_link)   /* only the channel this tune displaces is restored */
    s->su_back = 0;
  ws->ws_video.es_index = -1;
  ws->ws_mp2t.es_index = -1;
  whep_audio_unassign(ws);
  /* a timeshift buffer that writes (continuous, or on demand after a pause) is not kept for
     zap-back: it would fill the shared store */
  if (su && keep && !su->su_rec && !su->su_failed && su->su_ss && strcmp(su->su_chuuid, newch) &&
      (whep_prch_timeshift(&su->su_prch) == NULL || (whep_ts_ondemand() && !su->su_ts_used)) &&
      !whep_prep_find(ws, su->su_chuuid, su->su_profile)) {
    su->su_expire = now + WHEP_ZAPBACK_TIME;
    su->su_listed = 0;
    su->su_back = 1;
    whep_sub_gop_clear(su);       /* refilled from the next keyframe on */
    TAILQ_INSERT_TAIL(&ws->ws_preps, su, su_link);
    tvh_mutex_unlock(&ws->ws_mutex);
    if (shifted) {
      /* the zap-back subscription has to run live again (it caches the GOP) */
      streaming_skip_t skip;

      memset(&skip, 0, sizeof(skip));
      skip.type = SMT_SKIP_LIVE;
      subscription_set_skip(su->su_sub, &skip);
    }
    whep_sub_background(su->su_sub, WHEP_PREP_WEIGHT);
    whep_prep_trim(ws, now);
    return;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (su)
    whep_sub_destroy(su);
}

/* session life cycle ------------------------------------------------- */

/*
 * The bandwidth state of a client (user and address): a client opens a new session for every
 * playback (a recording after live TV), which starts with the state of the last one instead of
 * passthrough at a default estimate. Only an adaptation is kept; a session in passthrough forgets
 * it. The probes and the steps up of the new session go on from there.
 */
#define WHEP_BWE_MEM_N   8
#define WHEP_BWE_MEM_AGE 600000000      /* us */

typedef struct whep_bwe_mem {
  char    wm_key[128];                  /* "user@address", "" free */
  int64_t wm_time;
  int64_t wm_est, wm_link;
  int     wm_tc, wm_atc, wm_vkbps, wm_qp, wm_h;
} whep_bwe_mem_t;

static whep_bwe_mem_t whep_bwe_mem[WHEP_BWE_MEM_N];
static tvh_mutex_t    whep_bwe_mem_lock;

static void
whep_bwe_mem_key(const whep_session_t *ws, char *key, size_t size)
{
  snprintf(key, size, "%s@%s", ws->ws_username, ws->ws_peer ?: "");
}

/* ws_mutex held, or the session is no longer in use; whep_bwe_mem_lock is a leaf lock */
static void
whep_bwe_mem_save(whep_session_t *ws)
{
  whep_bwe_mem_t *m = NULL, *old = NULL;
  char key[sizeof(m->wm_key)];
  int i, have, keep = ws->ws_bwe_tc || ws->ws_bwe_atc;
  int64_t link;

  tvh_mutex_lock(&ws->ws_bwe_mutex);
  have = ws->ws_bwe.have_twcc || ws->ws_bwe.have_remb;
  link = ws->ws_bwe.link_bps;
  tvh_mutex_unlock(&ws->ws_bwe_mutex);
  if (!ws->ws_bwe_on || ws->ws_bwe_est <= 0 || !have)
    return;
  whep_bwe_mem_key(ws, key, sizeof(key));
  tvh_mutex_lock(&whep_bwe_mem_lock);
  for (i = 0; i < WHEP_BWE_MEM_N && m == NULL; i++)
    if (!strcmp(whep_bwe_mem[i].wm_key, key))
      m = &whep_bwe_mem[i];
    else if (old == NULL || whep_bwe_mem[i].wm_time < old->wm_time)
      old = &whep_bwe_mem[i];
  if (m == NULL && keep) {
    m = old;                            /* a free one or the oldest */
    strlcpy(m->wm_key, key, sizeof(m->wm_key));
  }
  if (m && !keep) {
    memset(m, 0, sizeof(*m));
  } else if (m) {
    m->wm_time = getmonoclock();
    m->wm_est = ws->ws_bwe_est;
    m->wm_link = link;
    m->wm_tc = ws->ws_bwe_tc;
    m->wm_atc = ws->ws_bwe_atc;
    m->wm_vkbps = ws->ws_bwe_vkbps;
    m->wm_qp = ws->ws_bwe_qp;
    m->wm_h = ws->ws_bwe_h;
  }
  tvh_mutex_unlock(&whep_bwe_mem_lock);
}

/* a new session, not published yet, before its first subscription */
static void
whep_bwe_mem_load(whep_session_t *ws)
{
  whep_bwe_mem_t m;
  char key[sizeof(m.wm_key)];
  int64_t now = getmonoclock();
  int i;

  if (!ws->ws_bwe_on)
    return;
  whep_bwe_mem_key(ws, key, sizeof(key));
  memset(&m, 0, sizeof(m));
  tvh_mutex_lock(&whep_bwe_mem_lock);
  for (i = 0; i < WHEP_BWE_MEM_N; i++)
    if (!strcmp(whep_bwe_mem[i].wm_key, key)) {
      if (now - whep_bwe_mem[i].wm_time < WHEP_BWE_MEM_AGE)
        m = whep_bwe_mem[i];
      else
        memset(&whep_bwe_mem[i], 0, sizeof(whep_bwe_mem[i]));
      break;
    }
  tvh_mutex_unlock(&whep_bwe_mem_lock);
  if (m.wm_est <= 0)
    return;
  whep_bwe_init(&ws->ws_bwe, m.wm_est, ws->ws_bwe.min_bps, ws->ws_bwe.max_bps);
  ws->ws_bwe.link_bps = m.wm_link;
  ws->ws_bwe_est = ws->ws_bwe.est_bps;
#if ENABLE_LIBAV
  /* the first subscription is made as after a switch within the session */
  if (m.wm_tc && config.webrtc_bwe_mode == 2 && whep_encoder_ok(ws, 1)) {
    ws->ws_bwe_tc = 1;
    ws->ws_bwe_vkbps = m.wm_vkbps;
    ws->ws_bwe_qp = m.wm_qp;
    ws->ws_bwe_h = m.wm_h;
  }
  ws->ws_bwe_atc = m.wm_atc && ws->ws_xkind == WA_OPUS && ws->ws_have_audio_pt;
  ws->ws_bwe_aone = ws->ws_bwe_tc || ws->ws_bwe_atc;   /* the first audio offer has one stream */
  ws->ws_bwe_mem = 1;         /* checked against the pick of the first subscription */
#endif
  tvhinfo(LS_WEBRTC, "whep: session %s: bandwidth state of the last session (%"PRId64" s ago): "
          "%"PRId64" kbit/s, video %s %d kbit/s, audio %s", ws->ws_id, (now - m.wm_time) / 1000000,
          m.wm_est / 1000, ws->ws_bwe_tc ? "transcoded" : "passthrough", ws->ws_bwe_vkbps,
          ws->ws_bwe_atc ? "Opus 64 kbit/s" : "source");
}

static void
whep_session_destroy(whep_session_t *ws)
{
  whep_ctl_msg_t *cm;

  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_closing = 1;
  while (ws->ws_ctl_busy)   /* control message in progress */
    tvh_cond_wait(&ws->ws_cond, &ws->ws_mutex);
  tvh_mutex_unlock(&ws->ws_mutex);

  /* stop the media source; no streaming callbacks after this */
  tvh_mutex_lock(&global_lock);
  whep_unsubscribe_all(ws);
  tvh_mutex_unlock(&global_lock);

  /* may block until running libdatachannel callbacks have finished */
  if (ws->ws_video.tr >= 0)
    rtcDeleteTrack(ws->ws_video.tr);
  if (ws->ws_vother.tr >= 0)
    rtcDeleteTrack(ws->ws_vother.tr);
  if (ws->ws_mp2t.tr >= 0)
    rtcDeleteTrack(ws->ws_mp2t.tr);
  for (int i = 0; i < ws->ws_noldh; i++)
    rtcDeleteTrack(ws->ws_oldh[i]);
  free(ws->ws_oldh);
  ws->ws_oldh = NULL;
  ws->ws_noldh = ws->ws_aoldh = 0;
  for (int i = 0; i < ws->ws_naud; i++)
    if (whep_atr(ws, i)->tr >= 0)
      rtcDeleteTrack(whep_atr(ws, i)->tr);
  if (ws->ws_pc >= 0)
    rtcDeletePeerConnection(ws->ws_pc);
  if (ws->ws_dc >= 0)             /* a handle of its own: after the connection (no new one then) */
    rtcDeleteDataChannel(ws->ws_dc);

  whep_bwe_mem_save(ws);
  tvhinfo(LS_WEBRTC, "whep: session %s stopped: user '%s' last channel '%s' "
          "video %"PRIu64" frames/%"PRIu64" bytes, audio %"PRIu64" frames/%"PRIu64" bytes",
          ws->ws_id, ws->ws_username, ws->ws_channel,
          ws->ws_video.frames, ws->ws_video.bytes,
          ws->ws_audio.frames, ws->ws_audio.bytes);
  if (ws->ws_bwe_on) {
    const whep_bwe_t *b = &ws->ws_bwe;

    tvhinfo(LS_WEBRTC, "whep: session %s: bandwidth estimate (%s) last %"PRId64" kbit/s (min %"PRId64", max %"PRId64"), "
            "delay based %"PRId64", loss based %"PRId64" kbit/s, acked %"PRId64" kbit/s, %d overuses, "
            "%d/%d probes ok (last %"PRId64" kbit/s), %u transcode/audio switches (%u audio), %u encoder changes",
            ws->ws_id, b->have_twcc ? "transport-wide-cc" : (b->have_remb ? "REMB" : "no feedback"),
            ws->ws_bwe_est / 1000, ws->ws_bwe_est_min / 1000, ws->ws_bwe_est_max / 1000, b->delay_bps / 1000,
            b->loss_bps / 1000, b->acked_bps / 1000, b->overuses, b->probes_ok, b->probes,
            b->last_probe_bps / 1000, ws->ws_bwe_switches, ws->ws_bwe_aswitches, ws->ws_bwe_reinits);
  }
  for (int i = 1; i < ws->ws_naud; i++)
    tvhinfo(LS_WEBRTC, "whep: session %s: audio m-line %s: %"PRIu64" frames/%"PRIu64" bytes",
            ws->ws_id, whep_atr(ws, i)->mid, whep_atr(ws, i)->frames, whep_atr(ws, i)->bytes);
  if (ws->ws_idr_logged || ws->ws_idr_failed)
    tvhinfo(LS_WEBRTC, "whep: session %s: H.264 IDR rewrite: %u IDRs converted, "
            "%u leading frames dropped, %u failures", ws->ws_id,
            h264_idr_converted(ws->ws_idr), h264_idr_dropped(ws->ws_idr),
            ws->ws_idr_failed);
  h264_idr_destroy(ws->ws_idr);
  whep_queue_free(&ws->ws_video);
  whep_queue_free(&ws->ws_vother);
  whep_queue_free(&ws->ws_mp2t);
  whep_audio_queues_free(ws);

  while ((cm = TAILQ_FIRST(&ws->ws_ctlq)) != NULL) {
    TAILQ_REMOVE(&ws->ws_ctlq, cm, cm_link);
    free(cm->cm_text);
    free(cm);
  }
  if (ws->ws_access)
    access_destroy(ws->ws_access);
  htsmsg_destroy(ws->ws_start_pend);
  tvh_cond_destroy(&ws->ws_cond);
  tvh_mutex_destroy(&ws->ws_mutex);
  tvh_mutex_destroy(&ws->ws_bwe_mutex);
  free(ws->ws_vheader);
  free(ws->ws_username);
  free(ws->ws_channel);
  free(ws->ws_tune_pro);
  free(ws->ws_peer);
  free(ws->ws_ua);
  free(ws->ws_ticket);
  free(ws);
}

/* ------------------------------------------------------------------ */
/* Bandwidth estimation and adaptation                                 */
/* ------------------------------------------------------------------ */

/*
 * The receiver reports what it received: transport-wide feedback (RTCP
 * RTPFB 15, draft-holmer-rmcat-transport-wide-cc-extensions-01) or REMB
 * (PSFB 15, draft-alvestrand-rmcat-remb-03). Both come with the RTCP of the
 * video track (libdatachannel thread).
 */
static int
whep_bwe_sent(void *opaque, uint16_t seq, int64_t *us, int *size)
{
  whep_session_t *ws = opaque;

  return rtcGetTrackTwccSent(ws->ws_twcc_tr, seq, us, size) == 0 ? 0 : -1;
}

static void
whep_cb_rtcp(int tr, const char *msg, int size, void *ptr)
{
  whep_session_t *ws = ptr;
  const uint8_t *p = (const uint8_t *)msg;
  int64_t now = getmonoclock();
  int off = 0;

  (void)tr;
  if (size < 0 || ws->ws_closing)
    return;
  while (off + 4 <= size) {
    int len = (((p[off + 2] << 8) | p[off + 3]) + 1) * 4;

    if (off + len > size)
      break;
    /* PLI (PSFB FMT 1), FIR (PSFB FMT 4, RFC 2032 PT 196): a keyframe is wanted */
    if ((p[off] >> 6) == 2 && (p[off + 1] == 196 ||
        (p[off + 1] == 206 && ((p[off] & 0x1f) == 1 || (p[off] & 0x1f) == 4))))
      __atomic_store_n(&ws->ws_idr_need_key, 1, __ATOMIC_RELAXED);
    if ((p[off] >> 6) == 2 && p[off + 1] == 205 && (p[off] & 0x1f) == 15 && ws->ws_twcc_tr >= 0) {
      tvh_mutex_lock(&ws->ws_bwe_mutex);
      whep_bwe_twcc(&ws->ws_bwe, now, p + off, len, whep_bwe_sent, ws);
      tvh_mutex_unlock(&ws->ws_bwe_mutex);
    } else if ((p[off] >> 6) == 2 && p[off + 1] == 206 && (p[off] & 0x1f) == 15 && len >= 20 &&
               !memcmp(p + off + 12, "REMB", 4)) {
      int exp = p[off + 17] >> 2;
      int64_t mant = ((p[off + 17] & 3) << 16) | (p[off + 18] << 8) | p[off + 19];

      tvh_mutex_lock(&ws->ws_bwe_mutex);
      whep_bwe_remb(&ws->ws_bwe, now, exp < 40 ? mant << exp : 0);
      tvh_mutex_unlock(&ws->ws_bwe_mutex);
    }
    off += len;
  }
}

#if ENABLE_LIBAV
/*
 * nominal (maximum) video bitrate (kbit/s) of the video encoder of a stream profile: that of the codec
 * profile it names (ours or one of the admin's); global_lock held
 */
static int
whep_bwe_nominal(profile_t *pro, int *vaapi, int *cqp, int *roi)
{
  const char *vc = idnode_get_str(&pro->pro_id, "pro_vcodec");
  TVHCodecProfile *cp = vc && vc[0] ? codec_find_profile(vc) : NULL;
  const char *cn = cp && cp->codec ? tvh_codec_get_name(cp->codec) : NULL;

  if (cn == NULL)
    cn = "";
  *cqp = *roi = 0;
  *vaapi = strstr(cn, "vaapi") != NULL;
#if ENABLE_VAAPI
  if (*vaapi) {
    vaapi_rc_choice_t rc;

    if (vainfo_rc_choice(!strncmp(cn, "hevc", 4), &rc)) {
      *cqp = rc.rc_mode == VAAPI_FF_RC_CQP;
      *roi = rc.roi;
    }
  }
#endif
  if (cp && cp->bit_rate > 0)
    return (int)cp->bit_rate;       /* the configured bitrate is the ceiling, however low */
  return 5000;
}


/* height of the video of the session (0: not known) */
static int
whep_bwe_height(whep_session_t *ws)
{
  return ws->ws_bwe_h ? ws->ws_bwe_h : (ws->ws_bwe_fullh ? ws->ws_bwe_fullh : ws->ws_bwe_srch);
}

/* start QP of a constant QP encoder for a bitrate: ~0.1 bit per pixel at QP 33, 6 QP per factor 2 */
static int
whep_bwe_qp_start(whep_session_t *ws, int kbps)
{
  int h = whep_bwe_height(ws);
  double px, bpp;

  if (h <= 0)
    h = 720;
  px = (double)h * h * 16 / 9;
  bpp = kbps * 1000.0 / (25.0 * px);
  h = (int)MINMAX((int)(33 + 6 * log2(0.10 / (bpp > 0.001 ? bpp : 0.001)) + 0.5), WHEP_QP_MIN, WHEP_QP_MAX);
  tvhdebug(LS_WEBRTC, "whep: session %s: start QP %d for %d kbit/s (%.3f bit/pixel)", ws->ws_id, h, kbps, bpp);
  return h;
}

/* the sizes of the ladder below the source height: 720, 540, 360 */
static int
whep_bwe_h_down(int h)
{
  static const int l[] = { 720, 540, 360 };
  unsigned i;

  for (i = 0; i < ARRAY_SIZE(l); i++)
    if (l[i] < h)
      return l[i];
  return 0;
}

/* one step up (0: the source size); a source height not known (a reduced size restored or kept
   on another channel) takes the next step, the transcoder does not scale up */
static int
whep_bwe_h_up(whep_session_t *ws, int h)
{
  static const int l[] = { 360, 540, 720 };
  unsigned i;

  for (i = 0; i < ARRAY_SIZE(l); i++)
    if (l[i] > h)
      return !ws->ws_bwe_fullh || l[i] < ws->ws_bwe_fullh ? l[i] : 0;
  return 0;
}

/* the VAAPI encoder gets its bitrate when it is opened: these are the steps */
static const int whep_bwe_tiers[] = { 300, 500, 800, 1200, 1800, 2500, 3500, 5000, 6500, 8000, 12000 };

static int
whep_bwe_tier(int kbps, int nom)
{
  int i, t = whep_bwe_tiers[0];

  for (i = 0; i < (int)ARRAY_SIZE(whep_bwe_tiers); i++)
    if (whep_bwe_tiers[i] <= kbps && whep_bwe_tiers[i] <= nom)
      t = whep_bwe_tiers[i];
  return MIN(t, nom);           /* a profile below the lowest step stays at its bitrate */
}

/* the next step above kbps: the next tier, at most nom (kbps itself when there is none) */
static int
whep_bwe_tier_up(int kbps, int nom)
{
  int i;

  for (i = 0; i < (int)ARRAY_SIZE(whep_bwe_tiers); i++)
    if (whep_bwe_tiers[i] > kbps)
      return MAX(MIN(whep_bwe_tiers[i], nom), kbps);
  return MAX(nom, kbps);
}
#endif /* ENABLE_LIBAV */

/* ws_mutex held: a cluster of padding only RTP packets of 275 bytes, measured by the receiver:
 * 15 ms at the target rate, at least 5 packets, up to the maximum estimate (100 Mbit/s); the pacer
 * sends it at the target rate (without one it leaves back to back) */
static void
whep_bwe_probe_send(whep_session_t *ws, int64_t target, int64_t now)
{
  uint16_t first;
  int tr = ws->ws_twcc_tr, i, n = MINMAX((int)(target * 15 / 8000 / 275), 5, 700), sent = 0;

  if (tr < 0 || !rtcIsOpen(tr) || rtcGetTrackTwccNext(tr, &first) < 0)
    return;
  rtcSetPacingHandlerBurst(tr, (double)target, n);
  rtcSetTrackRtpMarker(tr, 0);
  rtcSetTrackRtpPadding(tr, 255);
  for (i = 0; i < n; i++)
    if (rtcSendMessage(tr, "", 0) == 0)
      sent++;
  rtcSetTrackRtpPadding(tr, 0);
  rtcSetTrackRtpMarker(tr, -1);
  rtcSetPacingHandlerBurst(tr, (double)target, 0);   /* the burst ends with the cluster */
  tvh_mutex_lock(&ws->ws_bwe_mutex);
  whep_bwe_probe_sent(&ws->ws_bwe, now, first, sent, sent * 275, target);
  tvh_mutex_unlock(&ws->ws_bwe_mutex);
  tvhdebug(LS_WEBRTC, "whep: session %s: probe cluster %d packets for %"PRId64" kbit/s (first seq %u; last: %d of %d received, %d lost, span %"PRId64" us)",
           ws->ws_id, sent, target / 1000, first, ws->ws_bwe.lp_got, ws->ws_bwe.lp_n, ws->ws_bwe.lp_lost, ws->ws_bwe.lp_span);
}

/* ws_mutex held */
static void
whep_bwe_event(whep_session_t *ws, int64_t est, int64_t now)
{
  htsmsg_t *m;
  const whep_bwe_t *b = &ws->ws_bwe;

  ws->ws_bwe_evt = now;
  if (ws->ws_dc < 0 || !rtcIsOpen(ws->ws_dc))
    return;
  m = htsmsg_create_map();
  htsmsg_add_str(m, "type", "bandwidth");
  htsmsg_add_s64(m, "estimate", est / 1000);                 /* kbit/s */
  htsmsg_add_s64(m, "delay_based", b->delay_bps / 1000);
  htsmsg_add_s64(m, "loss_based", b->loss_bps / 1000);
  htsmsg_add_s64(m, "acked", b->acked_bps / 1000);
  htsmsg_add_s64(m, "video", ws->ws_bwe_vbps / 1000);
  htsmsg_add_s64(m, "encoder", ws->ws_bwe_vkbps);
  if (ws->ws_bwe_cqp && ws->ws_vtc) {
    htsmsg_add_s32(m, "qp", ws->ws_bwe_qp);
    htsmsg_add_s32(m, "height", ws->ws_bwe_srch);
    htsmsg_add_s32(m, "measured", ws->ws_bwe_kmeas);
  }
  htsmsg_add_str(m, "source", b->have_twcc ? "twcc" : "remb");
  htsmsg_add_str(m, "video_mode", ws->ws_vtc ? (ws->ws_bwe_tc ? "transcode-bandwidth" : "transcode") : "passthrough");
  htsmsg_add_bool(m, "audio_opus64", ws->ws_cur && ws->ws_cur->su_opus64);
  whep_dc_send_msg(ws, m);
}

#if ENABLE_LIBAV
/* ws_mutex held: the audio bitrate sent (kbit/s), that of the stream which stays when one is set,
 * at least that of the audio assumed before */
static int
whep_bwe_akbps(const whep_session_t *ws, int one)
{
  const whep_track_t *pt = one ? whep_audio_primary(ws) : NULL;

  return (int)MAX((one ? (pt ? pt->bwe_bps : 0) : ws->ws_bwe_abps) / 1000, ws->ws_bwe_atc ? 64 : 128);
}

/* ws_mutex held: a step of the video up or down; a step down soon after a step up doubles the hold
 * when an overuse with congestion made it (not one from jitter) */
static void
whep_bwe_step(whep_session_t *ws, int64_t now, int up)
{
  if (up) {
    ws->ws_bwe_upt = now;
  } else {
    if (ws->ws_bwe_upt && now - ws->ws_bwe_upt < 30000000 && ws->ws_bwe_cong && now - ws->ws_bwe_cong < 10000000) {
      ws->ws_bwe_uhold = MIN(ws->ws_bwe_uhold * 2, 120000000);
      ws->ws_bwe_upt = 0;
    }
    ws->ws_bwe_downt = now;
  }
}

/* ws_mutex held: ask the housekeeping thread to subscribe again */
static void
whep_bwe_resub(whep_session_t *ws, int64_t now, const char *why)
{
  ws->ws_bwe_req = 1;
  ws->ws_bwe_reinit = now;
  ws->ws_bwe_uok = 0;
  ws->ws_bwe_switches++;
  tvhinfo(LS_WEBRTC, "whep: session %s: bandwidth %"PRId64" kbit/s: %s", ws->ws_id, ws->ws_bwe_est / 1000, why);
  whep_bwe_mem_save(ws);        /* a session opened meanwhile (the client's next playback) finds it */
  whep_wakeup();
}
#endif

/* ws_mutex held: the bytes the current subscription took in before its profile chain, all its
   streams; 0 for a recording (its reader knows the rate of its files, see whep_bwe_vref()) */
static uint64_t
whep_bwe_src_bytes(const whep_session_t *ws)
{
  const whep_sub_t *su = ws->ws_cur;

  if (su == NULL || su->su_dead || su->su_sub == NULL)
    return 0;
  return atomic_get_u64(&su->su_sub->ths_total_bytes_in);
}

/* ws_mutex held: the bitrate of the stream in passthrough with all its audio, 0 not known yet.
   While transcoded that of the source (measured before the profile chain, a recording: that of
   its files), else what is sent. */
static int64_t
whep_bwe_vref(const whep_session_t *ws)
{
  const whep_sub_t *su = ws->ws_cur;

  if (!ws->ws_vtc)
    return ws->ws_bwe_src_bps > 0 ? ws->ws_bwe_src_bps + ws->ws_bwe_asrc_bps : 0;
  if (su && su->su_rec)
    return su->su_dead ? 0 : whep_rec_bitrate(su->su_rec);
  return ws->ws_bwe_sin_n >= 16 ? ws->ws_bwe_sin_bps : 0;
}

/*
 * Housekeeping thread, ws_mutex held. The estimate drives
 *  - the bitrate of the video encoder when the video is transcoded (VAAPI, or libx264/libx265 of a
 *    conversion the client needs): the encoder gets it when it is opened (steps, a new subscription
 *    at most every 2.5 s down / 10 s up),
 *  - passthrough -> transcoding when the estimate is below 1.1 x the bitrate of the stream for more
 *    than 3 s after loss or an overuse with congestion, back when it is above 1.5 x for more than 10 s,
 *  - the audio -> Opus 64 kbit/s as the last step, when the video cannot go lower and the estimate
 *    is below 1.1 x that and the audio for more than 3 s (back when the source audio leaves the
 *    video in use a quarter more of its share, held as a step up of the video),
 *  - while one of both is active (and 30 s after), only one audio stream is offered (clients which
 *    renegotiate): the one fed on the first m-line the client takes (whep_audio_primary()).
 * Only the video carries the transport-wide sequence numbers: the audio sent is measured here and
 * added to what the feedback acknowledges, so that the estimate is the one of the path.
 */
static void
whep_bwe_tick(whep_session_t *ws, int64_t now)
{
  int mode = config.webrtc_bwe_mode;
  int64_t est, uest, probe = 0, vref, dt, over, ous;
  uint64_t sb;
  double loss;
  whep_bwe_dec_t ld;
  whep_track_t *at;
  int have, age_ok, away, uaway, vad, cong, i, ov;

  if (!ws->ws_bwe_on || ws->ws_closing || !ws->ws_connected || now - ws->ws_bwe_tick < 250000)
    return;
  ws->ws_bwe_tick = now;
  /* one audio stream at once, all again when the adaptation is off for 30 s (each change is an
     offer and an answer) */
  if (ws->ws_bwe_tc || ws->ws_bwe_atc)
    ws->ws_bwe_aoff = 0;
  else if (ws->ws_bwe_aone && !ws->ws_bwe_aoff)
    ws->ws_bwe_aoff = now;
  if (ws->ws_bwe_aone ? ws->ws_bwe_aoff && now - ws->ws_bwe_aoff >= 30000000 :
                        ws->ws_bwe_tc || ws->ws_bwe_atc) {
    ws->ws_bwe_aone = !ws->ws_bwe_aone;
    ws->ws_bwe_aoff = 0;
    if (ws->ws_cap_reneg && ws->ws_naud > 0) {
      ws->ws_reneg_req = 1;     /* a new offer with the audio streams (whep_audio_list()) */
      whep_wakeup();
    }
  }
  tvh_mutex_lock(&ws->ws_bwe_mutex);
  ws->ws_bwe.other_bps = ws->ws_bwe_abps;
  ws->ws_bwe.sent_bps = ws->ws_bwe_vbps + ws->ws_bwe_abps;
  have = ws->ws_bwe.have_twcc || ws->ws_bwe.have_remb;
  est = whep_bwe_estimate(&ws->ws_bwe, now);
  age_ok = ws->ws_bwe.have_twcc ? now - ws->ws_bwe.start_us > 6000000 :
           ws->ws_bwe.have_remb && now - ws->ws_bwe.remb_us < 6000000;
  if (have && mode > 0)
    probe = whep_bwe_probe_due(&ws->ws_bwe, now);
  over = ws->ws_bwe.over_bps;
  ous = ws->ws_bwe.over_us;
  ws->ws_bwe_cong = ws->ws_bwe.cong_us;
  loss = ws->ws_bwe.loss_frac;
  ov = ws->ws_bwe.overuses;
  ld = ws->ws_bwe.last_dec;
  tvh_mutex_unlock(&ws->ws_bwe_mutex);
  if (!have)
    return;
  /* loss and a sustained overuse (the delay keeps growing, e.g. a deep buffer of a mobile link
     which drops late) are congestion as well as one the estimator finds (ws_bwe_cong) */
  if (loss > 0.02)
    ws->ws_bwe_lossy = now;
  ws->ws_bwe_ovh[ws->ws_bwe_ovi++ % ARRAY_SIZE(ws->ws_bwe_ovh)] = ov;
  cong = (ws->ws_bwe_cong && now - ws->ws_bwe_cong < 10000000) ||
         (ws->ws_bwe_lossy && now - ws->ws_bwe_lossy < 10000000) ||
         (ws->ws_bwe_ovi > ARRAY_SIZE(ws->ws_bwe_ovh) &&
          ov - ws->ws_bwe_ovh[ws->ws_bwe_ovi % ARRAY_SIZE(ws->ws_bwe_ovh)] >= 6);
  if (ov != ws->ws_bwe_ologged && now - ws->ws_bwe_olog >= 1000000) {
    tvhinfo(LS_WEBRTC, "whep: session %s: overuse (%d): trend %.1f threshold %.1f, loss %.1f %%, acked %"PRId64
            " + %"PRId64" of %"PRId64" kbit/s sent: delay based %"PRId64" kbit/s", ws->ws_id, ov - ws->ws_bwe_ologged,
            ld.mt, ld.thr, ld.loss * 100, ld.acked / 1000, ld.other / 1000, ld.sent / 1000, ld.bps / 1000);
    ws->ws_bwe_ologged = ov;
    ws->ws_bwe_olog = now;
  }
  ws->ws_bwe_est = est;
  /* retransmissions on NACK may use a fifth of the estimate (a congested path gets no NACK storm) */
  if (ws->ws_twcc_tr >= 0)
    rtcSetTrackNackBudget(ws->ws_twcc_tr, (int)MIN(est / 5, 100000000));
  if (ws->ws_bwe_est_min == 0 || est < ws->ws_bwe_est_min)
    ws->ws_bwe_est_min = est;
  if (est > ws->ws_bwe_est_max)
    ws->ws_bwe_est_max = est;
  if (probe > 0)
    whep_bwe_probe_send(ws, probe, now);

  /* the bitrate of the video sent (smoothed over a few seconds) */
  dt = now - ws->ws_bwe_vprev;
  if (ws->ws_bwe_vprev && dt > 0 && ws->ws_video.bytes >= ws->ws_bwe_vbytes) {
    int64_t cur = (int64_t)(ws->ws_video.bytes - ws->ws_bwe_vbytes) * 8 * 1000000 / dt;

    ws->ws_bwe_vbps = ws->ws_bwe_vbps ? ws->ws_bwe_vbps + (cur - ws->ws_bwe_vbps) / 8 : cur;
  }
  /* the same for each audio m-line */
  ws->ws_bwe_abps = 0;
  WHEP_FOREACH_ATR(ws, at, i) {
    if (ws->ws_bwe_vprev && dt > 0 && at->bytes >= at->bwe_bytes) {
      int64_t cur = (int64_t)(at->bytes - at->bwe_bytes) * 8 * 1000000 / dt;

      at->bwe_bps = at->bwe_bps ? at->bwe_bps + (cur - at->bwe_bps) / 8 : cur;
    }
    at->bwe_bytes = at->bytes;
    ws->ws_bwe_abps += at->bwe_bps;
  }
  /*
   * The source bitrate of the subscription (all its streams as they arrive, before a transcoder):
   * while transcoded, what the return to passthrough would send, also for a channel tuned since.
   * A new subscription measures anew; until then (4 s) no switch is made.
   */
  sb = whep_bwe_src_bytes(ws);
  if (ws->ws_cur != ws->ws_bwe_ssub || sb < ws->ws_bwe_sbytes) {
    ws->ws_bwe_ssub = ws->ws_cur;
    ws->ws_bwe_sin_bps = ws->ws_bwe_sin_n = 0;
    ws->ws_bwe_src_bps = 0;
    ws->ws_bwe_low = ws->ws_bwe_high = 0;   /* no timer of the channel before */
  } else if (sb > 0 && sb == ws->ws_bwe_sbytes) {
    ws->ws_bwe_high = 0;        /* the source stalls: the reference is held, the hold starts again */
  } else if (sb > ws->ws_bwe_sbytes && ws->ws_bwe_vprev && dt > 0) {
    int64_t cur = (int64_t)(sb - ws->ws_bwe_sbytes) * 8 * 1000000 / dt;

    ws->ws_bwe_sin_bps = ws->ws_bwe_sin_n++ ? ws->ws_bwe_sin_bps + (cur - ws->ws_bwe_sin_bps) / 8 : cur;
  }
  ws->ws_bwe_sbytes = sb;
  ws->ws_bwe_vprev = now;
  ws->ws_bwe_vbytes = ws->ws_video.bytes;
  if (!ws->ws_vtc && ws->ws_cur && ws->ws_video.epoch_frames > 50 && ws->ws_bwe_vbps > 0)
    ws->ws_bwe_src_bps = ws->ws_bwe_vbps;
  if (!ws->ws_bwe_aone)
    ws->ws_bwe_asrc_bps = ws->ws_bwe_abps;
  vref = whep_bwe_vref(ws);

  if (now - ws->ws_bwe_evt >= (est != ws->ws_bwe.est_bps ? 1000000 : 3000000))
    whep_bwe_event(ws, est, now);
  if (mode == 0 || !age_ok || ws->ws_bwe_req || ws->ws_cur == NULL ||
      ws->ws_closing || ws->ws_ctl_busy || ws->ws_standby || ws->ws_next)
    return;
  away = whep_bwe_away(ws, 0);
  uaway = whep_bwe_away(ws, 1);
  if (ws->ws_bwe_seek && now - ws->ws_bwe_seek < WHEP_BWE_SEEK_HOLD) {
    /* seeking: no timer of a switch runs (the estimate itself goes on) */
    ws->ws_bwe_low = ws->ws_bwe_high = ws->ws_bwe_alow = ws->ws_bwe_ahigh = 0;
    ws->ws_bwe_dlow = ws->ws_bwe_uok = 0;
  }

#if ENABLE_LIBAV
  /*
   * Steps up: a path which takes short bursts (the probes) can carry much less for long. For 60 s
   * after an overuse with congestion (whep_bwe_t.over_us: the path carried less than was sent) they
   * go by at most 1.5 x what the path carried then; the estimate carries a step for 10 s, twice as
   * long whenever a step down after such an overuse followed a step up within 30 s (up to 120 s,
   * 10 s again when a step up held for 2 min).
   */
  uest = over > 0 && now - ous < WHEP_BWE_OVER_WIN ? MIN(est, over * 3 / 2) : est;
  if (!ws->ws_bwe_uhold || (ws->ws_bwe_upt && ws->ws_bwe_upt > ws->ws_bwe_downt && now - ws->ws_bwe_upt >= 120000000))
    ws->ws_bwe_uhold = 10000000;

  /*
   * Audio (the conversion needs libav); a profile chosen by the client without an audio encoder
   * keeps its audio. To Opus 64 kbit/s as the last step: the video cannot go lower (transcoded at
   * its lowest tier, or no adaptation of it) and the estimate is below 1.1 x that and the audio
   * (e.g. AC-3 at 640 kbit/s on a path of 800); back when the source audio would leave the video
   * in use a quarter more of the share it gets, held as a step up of the video.
   */
  vad = mode == 2 && !ws->ws_cur->su_explicit && ws->ws_have_video_pt && ws->ws_vcodec == SCT_H264 &&
        whep_encoder_ok(ws, 1) && ws->ws_video.es_index >= 0;
  if (!away && ws->ws_xkind == WA_OPUS && ws->ws_have_audio_pt && ws->ws_cur->su_atc_ok) {
    int vmin = ws->ws_video.es_index >= 0 ? whep_bwe_tiers[0] : 0, ak = whep_bwe_akbps(ws, ws->ws_cap_reneg);
    int vk = ws->ws_vtc ? (ws->ws_bwe_vkbps ? ws->ws_bwe_vkbps : ws->ws_bwe_nom) : (int)(ws->ws_bwe_vbps / 1000);
    int vlow = ws->ws_video.es_index < 0 ||
               (ws->ws_vtc ? !ws->ws_cur->su_vtc || ws->ws_bwe_nom <= 0 || vk <= vmin : !vad);

    if (!ws->ws_bwe_atc) {
      if (!vlow || est * 10 >= (int64_t)(vmin + ak) * 11000)
        ws->ws_bwe_alow = 0;
      else if (!ws->ws_bwe_alow)
        ws->ws_bwe_alow = now;
      else if (now - ws->ws_bwe_alow > 3000000) {
        ws->ws_bwe_atc = 1;
        ws->ws_bwe_askbps = ak;
        ws->ws_bwe_aswitches++;
        ws->ws_bwe_alow = ws->ws_bwe_ahigh = 0;
        whep_bwe_step(ws, now, 0);
        whep_bwe_resub(ws, now, "audio to Opus 64 kbit/s");
        return;
      }
    } else {
      if (uaway || uest * 75 / 100000 - MAX(ws->ws_bwe_askbps, ak) < MAX(vk, vmin) * 5 / 4)
        ws->ws_bwe_ahigh = 0;
      else if (!ws->ws_bwe_ahigh)
        ws->ws_bwe_ahigh = now;
      else if (now - ws->ws_bwe_ahigh > ws->ws_bwe_uhold) {
        ws->ws_bwe_atc = 0;
        ws->ws_bwe_aswitches++;
        ws->ws_bwe_alow = ws->ws_bwe_ahigh = 0;
        whep_bwe_step(ws, now, 1);
        whep_bwe_resub(ws, now, "audio back to the source codec");
        return;
      }
    }
  }

  /* video: passthrough <-> transcoding; a profile chosen by the client decides that itself */
  if (!away && vad && vref > 0) {
    if (!ws->ws_vtc && !ws->ws_bwe_tc) {
      /* only on congestion: an overuse from jitter alone (the estimate drops to about what is
         sent) is no reason to transcode */
      if (est >= vref * 11 / 10 || !cong)
        ws->ws_bwe_low = 0;
      else if (!ws->ws_bwe_low)
        ws->ws_bwe_low = now;
      else if (now - ws->ws_bwe_low > 3000000) {
        ws->ws_bwe_tc = 1;
        ws->ws_bwe_low = ws->ws_bwe_high = 0;
        ws->ws_bwe_vkbps = (int)MAX(est * 75 / 100000 - whep_bwe_akbps(ws, ws->ws_cap_reneg), 250);
        ws->ws_bwe_qp = ws->ws_bwe_h = 0;
        whep_bwe_step(ws, now, 0);
        whep_bwe_resub(ws, now, "video passthrough -> transcoding");
        return;
      }
    } else if (ws->ws_bwe_tc) {
      if (uest <= vref * 3 / 2 || uaway)
        ws->ws_bwe_high = 0;
      else if (!ws->ws_bwe_high)
        ws->ws_bwe_high = now;
      else if (now - ws->ws_bwe_high > ws->ws_bwe_uhold) {
        ws->ws_bwe_tc = 0;
        ws->ws_bwe_vkbps = 0;
        ws->ws_bwe_qp = ws->ws_bwe_h = ws->ws_bwe_over = 0;
        ws->ws_bwe_lowqp = 0;
        ws->ws_bwe_low = ws->ws_bwe_high = 0;
        whep_bwe_step(ws, now, 1);
        whep_bwe_resub(ws, now, "video transcoding -> passthrough");
        return;
      }
    }
  }

  /* the bitrate of transcoded video follows the estimate */
  if (ws->ws_vtc && ws->ws_cur->su_vtc && ws->ws_bwe_nom > 0) {
    int nom = ws->ws_bwe_nom, cur = ws->ws_bwe_vkbps ? ws->ws_bwe_vkbps : nom;
    int desired = (int)MINMAX(est * 75 / 100000 - whep_bwe_akbps(ws, 0), MIN(250, nom), nom), nk = cur;
    int dup = (int)MINMAX(uest * 75 / 100000 - whep_bwe_akbps(ws, 0), MIN(250, nom), nom);
    int ut = whep_bwe_tier_up(cur, nom), up, down, uhold;

    if (desired < cur * 9 / 10) {
      nk = desired;
    } else if (desired > cur * 11 / 10 && now - ws->ws_bwe_up >= 1000000) {
      nk = MIN(desired, cur * 115 / 100 + 1);
      ws->ws_bwe_up = now;
    }
    /* one tier up only when the estimate carries it for the hold (a single high probe result does not) */
    if (ut <= cur || dup < ut)
      ws->ws_bwe_uok = 0;
    else if (!ws->ws_bwe_uok)
      ws->ws_bwe_uok = now;
    up = ws->ws_bwe_uok && now - ws->ws_bwe_uok >= ws->ws_bwe_uhold;
    /* no step up while the return to passthrough is held (its new subscription would measure
       the source again and start the hold anew), nor while the audio is Opus 64: its return to
       the source audio comes first */
    uhold = (ws->ws_bwe_tc && ws->ws_bwe_high) || (ws->ws_bwe_atc && ws->ws_cur->su_atc_ok);
    if (uhold)
      up = 0;
    /* down at once after an overuse with congestion, else when it is wanted for 3 s (an overuse
       from jitter alone makes no step) */
    if (desired >= cur * 9 / 10)
      ws->ws_bwe_dlow = 0;
    else if (!ws->ws_bwe_dlow)
      ws->ws_bwe_dlow = now;
    down = ws->ws_bwe_dlow && ((ws->ws_bwe_cong && now - ws->ws_bwe_cong < 10000000) ||
                               now - ws->ws_bwe_dlow >= 3000000);
    if (ws->ws_bwe_cqp) {
      /* constant QP device: our own rate control. Every second the encoded bitrate is measured and
       * the QP moves by at most 3 towards the target; at the highest QP the size steps down (720 /
       * 540 / 360), back up with hysteresis. The QP follows by a ROI QP offset when the driver has
       * it, else by a new encoder (at an IDR frame, dwell 2.5 s down / 10 s up). */
      if (desired < cur * 9 / 10) {
        if (down)
          whep_bwe_step(ws, now, 0);
        else
          desired = cur;
      } else if (desired > cur) {
        desired = up ? ut : cur;
        if (up) {
          whep_bwe_step(ws, now, 1);
          ws->ws_bwe_uok = 0;
        }
      }
      ws->ws_bwe_vkbps = desired;
      if (ws->ws_bwe_qp <= 0)
        ws->ws_bwe_qp = whep_bwe_qp_start(ws, desired);
      if (now - ws->ws_bwe_cprev >= 1000000) {
        int64_t cdt = now - ws->ws_bwe_cprev;
        uint64_t by = ws->ws_video.bytes;
        int valid = ws->ws_bwe_cprev && by >= ws->ws_bwe_cbytes && now - ws->ws_bwe_reinit > 2000000 &&
                    ws->ws_video.epoch_frames > 25;

        if (valid)
          ws->ws_bwe_kmeas = (int)((by - ws->ws_bwe_cbytes) * 8 * 1000 / cdt);
        ws->ws_bwe_cprev = now;
        ws->ws_bwe_cbytes = by;
        if (valid && ws->ws_bwe_kmeas > 0) {
          int m = ws->ws_bwe_kmeas, qp = ws->ws_bwe_qp, dq = 0, h = whep_bwe_height(ws), nh;
          double r = (double)m / desired;

          /* 6 QP halve the bitrate; 3 QP per second, up to 8 down when far over the target (the estimate dropped); up only 3 */
          if (r > 1.05)
            dq = MIN(MAX((int)(6 * log2(r) + 0.5), 1), r > 1.4 ? 8 : 3);
          else if (r < 0.80)
            dq = -MIN(MAX((int)(6 * log2(1 / r) + 0.5), 1), 3);
          qp = MINMAX(qp + dq, WHEP_QP_MIN, WHEP_QP_MAX);
          if (qp >= WHEP_QP_MAX && r > 1.15)
            ws->ws_bwe_over++;
          else
            ws->ws_bwe_over = 0;
          if (qp > WHEP_QP_MIN + 6 || !ws->ws_bwe_h)
            ws->ws_bwe_lowqp = 0;
          else if (!ws->ws_bwe_lowqp)
            ws->ws_bwe_lowqp = now;

          if (!away && ws->ws_bwe_over >= 2 && now - ws->ws_bwe_reinit >= 2500000 && (nh = whep_bwe_h_down(h)) > 0) {
            /* size down: fewer pixels, a lower QP for the same bitrate */
            double pr = ((double)nh * nh) / ((double)h * h);
            int nq = MINMAX(qp + (int)(6 * log2(pr) - 0.5), WHEP_QP_MIN, WHEP_QP_MAX);

            tvhinfo(LS_WEBRTC, "whep: session %s: bandwidth %"PRId64" kbit/s: encoded %d kbit/s at QP %d over target %d: size %d -> %dp, QP %d",
                    ws->ws_id, est / 1000, m, qp, desired, h, nh, nq);
            ws->ws_bwe_h = nh;
            ws->ws_bwe_qp = nq;
            ws->ws_bwe_over = 0;
            ws->ws_bwe_reinits++;
            whep_bwe_resub(ws, now, "VAAPI encoder size down");
          } else if (!uaway && !uhold && ws->ws_bwe_h && ws->ws_bwe_lowqp &&
                     now - ws->ws_bwe_lowqp >= 8000000 && now - ws->ws_bwe_reinit >= 10000000) {
            /* QP low for 8 s at a reduced size: back up one step */
            int uh = whep_bwe_h_up(ws, h), eh = uh ? uh : ws->ws_bwe_fullh;
            double pr = eh > 0 ? ((double)eh * eh) / ((double)h * h) : 1.8;
            int nq = MINMAX(qp + (int)(6 * log2(pr) + 0.5), WHEP_QP_MIN, WHEP_QP_MAX);

            tvhinfo(LS_WEBRTC, "whep: session %s: bandwidth %"PRId64" kbit/s: QP %d for 8 s: size %d -> %dp, QP %d",
                    ws->ws_id, est / 1000, qp, h, eh, nq);
            ws->ws_bwe_h = uh;
            ws->ws_bwe_qp = nq;
            ws->ws_bwe_lowqp = 0;
            ws->ws_bwe_reinits++;
            whep_bwe_resub(ws, now, "VAAPI encoder size up");
          } else if (qp != ws->ws_bwe_qp) {
            if (ws->ws_bwe_roi && ws->ws_cur->su_prch_open && ws->ws_cur->su_prch.prch_sharer &&
                transcoder_set_qp(ws->ws_cur->su_prch.prch_sharer->prsh_transcoder, qp)) {
              tvhdebug(LS_WEBRTC, "whep: session %s: bandwidth %"PRId64" kbit/s: target %d, encoded %d kbit/s: QP %d -> %d",
                       ws->ws_id, est / 1000, desired, m, ws->ws_bwe_qp, qp);
              ws->ws_bwe_qp = qp;
              ws->ws_cur->su_bwe_qp = qp;      /* changed in place */
            } else if (!away && (qp < ws->ws_bwe_qp ? !uaway && !uhold &&
                                 now - ws->ws_bwe_reinit >= 10000000 :
                                 now - ws->ws_bwe_reinit >= 2500000)) {
              ws->ws_bwe_qp = qp;
              ws->ws_bwe_reinits++;
              whep_bwe_resub(ws, now, "VAAPI encoder QP");
            }
          }
        }
      }
    } else {
      /* VAAPI, or the software encoder of a conversion the client needs (the bandwidth itself makes
       * no software transcoding): the encoder takes the bitrate when it is opened */
      int t = whep_bwe_tier(nk, nom), ct = whep_bwe_tier(cur, nom);

      if (!away && t < ct && down && now - ws->ws_bwe_reinit >= 2500000) {
        whep_bwe_step(ws, now, 0);
        ws->ws_bwe_vkbps = t;
        ws->ws_bwe_reinits++;
        whep_bwe_resub(ws, now, ws->ws_bwe_vaapi ? "VAAPI encoder bitrate down" : "software encoder bitrate down");
      } else if (!uaway && ut > cur && now - ws->ws_bwe_reinit >= 10000000 && up) {
        /* one tier up when the estimate carries it (nk moves by 15 % only, the tiers are further apart) */
        whep_bwe_step(ws, now, 1);
        ws->ws_bwe_vkbps = ut;
        ws->ws_bwe_reinits++;
        whep_bwe_resub(ws, now, ws->ws_bwe_vaapi ? "VAAPI encoder bitrate up" : "software encoder bitrate up");
      }
    }
  }
#else
  (void)vref;
  (void)away;
  (void)uaway;
  (void)uest;
  (void)over;
  (void)ous;
  (void)vad;
  (void)cong;
#endif
}

/*
 * The ticket a session was created with stays valid while the session lives, so that
 * the client can reconnect with it (e.g. after a long pause). whep_mutex held; it is
 * dropped while global_lock is taken (lock order).
 */
static void
whep_tickets_extend(int64_t now)
{
  const int64_t ival = sec2mono(MIN(60, MINMAX(config.ticket_expires, 30, 3600) / 2));
  whep_session_t *ws;
  char **ids = NULL;
  int n = 0, max = 0, i;

  TAILQ_FOREACH(ws, &whep_sessions, ws_link) {
    if (ws->ws_ticket == NULL || now - ws->ws_ticket_ext < ival)
      continue;
    ws->ws_ticket_ext = now;
    if (n == max) {
      max = max ? max * 2 : 8;
      ids = tvh_realloc(ids, max * sizeof(ids[0]));
    }
    ids[n++] = tvh_strdup(ws->ws_ticket);
  }
  if (n == 0)
    return;
  tvh_mutex_unlock(&whep_mutex);
  tvh_mutex_lock(&global_lock);
  for (i = 0; i < n; i++)
    access_ticket_extend(ids[i]);
  tvh_mutex_unlock(&global_lock);
  for (i = 0; i < n; i++)
    free(ids[i]);
  free(ids);
  tvh_mutex_lock(&whep_mutex);
}

static void *
whep_thread(void *aux)
{
  struct whep_session_queue victims;
  whep_session_t *ws, *next, *work;
  int64_t now;
  int dead, paced = 0;

  TAILQ_INIT(&victims);
  tvh_mutex_lock(&whep_mutex);
  while (!whep_exit) {
    if (!__atomic_load_n(&whep_kick, __ATOMIC_ACQUIRE))
      tvh_cond_timedwait(&whep_cond, &whep_mutex, getmonoclock() + ms2mono(paced ? 5 : 500));
    paced = 0;
    __atomic_store_n(&whep_kick, 0, __ATOMIC_RELEASE);
    if (whep_exit)
      break;

    /* control messages and released subscriptions */
    for (;;) {
      work = NULL;
      TAILQ_FOREACH(ws, &whep_sessions, ws_link) {
        tvh_mutex_lock(&ws->ws_mutex);
        if (!ws->ws_closing && (ws->ws_ctl_n || ws->ws_sub_failed || ws->ws_switch_tc || ws->ws_bwe_req ||
                                ws->ws_activate_req || whep_next_due(ws, getmonoclock()) ||
                                whep_reneg_due(ws) || (ws->ws_retune && ws->ws_cur) ||
                                whep_pend_due(ws, getmonoclock()) ||
                                whep_prep_due(ws, getmonoclock()))) {
          ws->ws_ctl_busy = 1;
          work = ws;
        }
        tvh_mutex_unlock(&ws->ws_mutex);
        if (work)
          break;
      }
      if (work == NULL)
        break;
      tvh_mutex_unlock(&whep_mutex);
      whep_ctl_run(work);
      tvh_mutex_lock(&work->ws_mutex);
      work->ws_ctl_busy = 0;
      tvh_cond_signal(&work->ws_cond, 1);
      tvh_mutex_unlock(&work->ws_mutex);
      tvh_mutex_lock(&whep_mutex);
    }

    now = getmonoclock();
    for (ws = TAILQ_FIRST(&whep_sessions); ws; ws = next) {
      next = TAILQ_NEXT(ws, ws_link);
      tvh_mutex_lock(&ws->ws_mutex);
      dead = ws->ws_closing;
      if (!dead && ws->ws_disconnected &&
          now - ws->ws_disconnected > WHEP_DISCONNECT_TIMEOUT) {
        tvhinfo(LS_WEBRTC, "whep: session %s: disconnected for more than 10 s", ws->ws_id);
        dead = 1;
      }
      if (!dead && ws->ws_nosub_since &&
          now - ws->ws_nosub_since > WHEP_IDLE_TIMEOUT) {
        tvhinfo(LS_WEBRTC, "whep: session %s: no subscription for more than 10 minutes",
                ws->ws_id);
        dead = 1;
      }
      if (!dead && ws->ws_pace_q) {
        ws->ws_pace_q = whep_flush(ws) > 0;
        paced |= ws->ws_pace_q;
      }
      if (!dead)
        whep_rec_eof_check(ws);
      if (!dead)
        whep_bwe_tick(ws, now);
      if (!dead && !ws->ws_connected &&
          now - ws->ws_created > WHEP_CONNECT_TIMEOUT) {
        tvhinfo(LS_WEBRTC, "whep: session %s: no connection established", ws->ws_id);
        dead = 1;
      }
      tvh_mutex_unlock(&ws->ws_mutex);
      if (dead) {
        TAILQ_REMOVE(&whep_sessions, ws, ws_link);
        ws->ws_in_list = 0;
        TAILQ_INSERT_TAIL(&victims, ws, ws_link);
      }
    }
    whep_tickets_extend(now);
    if (TAILQ_EMPTY(&victims))
      continue;
    tvh_mutex_unlock(&whep_mutex);
    while ((ws = TAILQ_FIRST(&victims)) != NULL) {
      TAILQ_REMOVE(&victims, ws, ws_link);
      whep_session_destroy(ws);
    }
    tvh_mutex_lock(&whep_mutex);
  }
  tvh_mutex_unlock(&whep_mutex);
  return NULL;
}

static whep_session_t *
whep_session_alloc(const char *username, const char *channel)
{
  whep_session_t *ws = tvh_calloc(1, sizeof(*ws));
  uint8_t id[16];

  uuid_random(id, sizeof(id));
  bin2hex(ws->ws_id, sizeof(ws->ws_id), id, sizeof(id));
  ws->ws_username = tvh_strdup(username ?: "");
  ws->ws_channel = tvh_strdup(channel);
  ws->ws_pc = -1;
  ws->ws_dc = -1;
  TAILQ_INIT(&ws->ws_ctlq);
  ws->ws_nosub_since = getmonoclock();
  ws->ws_src_audio = SCT_NONE;
  ws->ws_video.tr = ws->ws_audio.tr = -1;
  ws->ws_video.es_index = ws->ws_audio.es_index = -1;
  for (int i = 0; i < WHEP_MAX_ATR - 1; i++) {
    ws->ws_aux[i].tr = -1;
    ws->ws_aux[i].es_index = -1;
    ws->ws_aux[i].clock = 48000;
    ws->ws_aux[i].akind = -1;
  }
  ws->ws_video.clock = 90000;
  ws->ws_vother.tr = ws->ws_mp2t.tr = -1;
  ws->ws_vother.es_index = ws->ws_mp2t.es_index = -1;
  ws->ws_vother.clock = ws->ws_mp2t.clock = 90000;
  ws->ws_audio.clock = 48000;
  ws->ws_audio.akind = -1;
  ws->ws_xkind = -1;
  ws->ws_aindex = -1;
  ws->ws_twcc_tr = -1;
  tvh_mutex_init(&ws->ws_bwe_mutex, NULL);
  whep_bwe_init(&ws->ws_bwe, 3000000, 100000, 100000000);
  ws->ws_state = RTC_NEW;
  ws->ws_vcodec = SCT_H264;
  ws->ws_idr_rewrite = whep_idr_rewrite_default;
  ws->ws_playout_max = 3000;   /* lip sync headroom of the receiver (video held back up to the A/V lead of the mux) */
  ws->ws_early = 1;
  ws->ws_audio_first = 1;
  ws->ws_standby_ok = 1;
  ws->ws_ts_on = 0;            /* a timeshift buffer only for clients which ask for it */
  ws->ws_speed = ws->ws_rate = 100;
  ws->ws_dir = 1;
  ws->ws_pos = ws->ws_ts_start = ws->ws_ts_end = PTS_UNSET;
  ws->ws_idr = h264_idr_create();
  ws->ws_created = getmonoclock();
  tvh_mutex_init(&ws->ws_mutex, NULL);
  tvh_cond_init(&ws->ws_cond, 1);
  TAILQ_INIT(&ws->ws_preps);
  return ws;
}

static uint32_t
whep_random32(void)
{
  uint32_t r;

  uuid_random((uint8_t *)&r, sizeof(r));
  return r;
}

static void whep_cb_rtcp(int tr, const char *msg, int size, void *ptr);

/*
 * Paced sending of a track (after the NACK responder: its retransmissions are sent first):
 * a frame leaves at the configured rate, at least 3 x the bitrate of the stream, each packet
 * within 100 ms (at most 2 x that rate), instead of back to back at the speed of the server's
 * link (a slower link of the client drops the tail of the burst, e.g. of a keyframe). The
 * transport-wide sequence numbers (set before) get the send times of the paced packets.
 */
static int
whep_chain_pacer(int tr)
{
  if (config.webrtc_pacing_kbps == 0)
    return 0;
  return rtcChainAdaptivePacingHandler(tr, (double)config.webrtc_pacing_kbps * 1000, 1, 3.0, 100);
}

/*
 * (Re)creates the packetizer and its chain for the video codec: the track
 * and its SSRC stay, the payload type is the one of the codec in the answer
 * (RFC 3264: the sender may use any payload type of the m-line at any time).
 * The sequence numbers go on (rtcGetTrackRtpSequenceNumber()).
 */
static int
whep_video_handlers(whep_session_t *ws, whep_track_t *t, int vcodec, int seq)
{
  rtcPacketizerInit pi;
  int r, twcc, pt = vcodec == SCT_HEVC ? ws->ws_vpt265 : ws->ws_vpt264;

  if (pt <= 0)
    return -1;
  memset(&pi, 0, sizeof(pi));
  pi.ssrc           = ws->ws_vssrc;
  pi.cname          = ws->ws_vcname;
  pi.payloadType    = pt;
  pi.clockRate      = t->clock;
  pi.sequenceNumber = seq >= 0 ? (uint16_t)seq : whep_random32() & 0xffff;
  pi.timestamp      = 0;
  pi.nalSeparator   = RTC_NAL_SEPARATOR_START_SEQUENCE;
  if (t->playout_id > 0) {
    /* playout delay 0..max: the receiver renders as soon as it can, but may hold the video
     * back (up to max) to keep it in sync with the audio (RTCP SR based lip sync; a maximum
     * of 0 would switch that off in Chrome) */
    pi.playoutDelayId  = t->playout_id;
    pi.playoutDelayMin = 0;
    pi.playoutDelayMax = (uint16_t)MINMAX(ws->ws_playout_max / 10, 0, 4095);
  }
  r = vcodec == SCT_HEVC ? rtcSetH265Packetizer(t->tr, &pi) : rtcSetH264Packetizer(t->tr, &pi);
  /* before the pacer is chained, which takes the transport-wide sequence number state */
  twcc = r == 0 && t->twcc_id > 0 && rtcSetTrackTwcc(t->tr, t->twcc_id) == 0;
  if (r == 0)
    r = rtcChainRtcpSrReporter(t->tr);
  if (r == 0)
    r = rtcChainRtcpNackResponder(t->tr, RTC_DEFAULT_MAX_STORED_PACKET_COUNT);
  if (r == 0)
    r = whep_chain_pacer(t->tr);
  if (r == 0) {
    rtcSetUserPointer(t->tr, ws);
    /* RTCP feedback of the receiver (PLI/FIR, transport-wide feedback, REMB) is parsed in
       whep_cb_rtcp(): rtcDeleteTrack() waits for a message callback, not for a chained
       media handler such as the PLI handler */
    r = rtcSetMessageCallback(t->tr, whep_cb_rtcp);
    if (r == 0) {
      if (twcc) {
        ws->ws_twcc_tr = t->tr;
        ws->ws_bwe_on = config.webrtc_bwe_mode > 0;
      } else if (ws->ws_vremb) {
        ws->ws_remb_ok = 1;
        ws->ws_bwe_on = config.webrtc_bwe_mode > 0;
      }
    }
  }
  if (r < 0) {
    tvherror(LS_WEBRTC, "whep: setting up the %s packetizer failed: %d",
             vcodec == SCT_HEVC ? "H265" : "H264", r);
    return -1;
  }
  ws->ws_vpkt = vcodec;
  return 0;
}

/*
 * The video of the next epoch is in this codec: payload type and packetizer
 * follow (a no-op when it is the one in use). Packets of the old codec which
 * are still queued are dropped, here and in the pacer (it goes with the old
 * chain); the packets dropped there have transport-wide send records already,
 * the BWE counts them as lost (rare, acceptable). ws_mutex held.
 */
static void
whep_video_codec(whep_session_t *ws, int vcodec)
{
  uint16_t seq;
  int r;

  if (!ws->ws_have_video_pt || ws->ws_video.tr < 0 || ws->ws_vmpv ||
      (vcodec != SCT_H264 && vcodec != SCT_HEVC) ||
      (vcodec == SCT_HEVC ? ws->ws_vpt265 : ws->ws_vpt264) <= 0 ||
      vcodec == ws->ws_vpkt)
    return;
  whep_queue_free(&ws->ws_video);
  seq = 0;
  r = rtcGetTrackRtpSequenceNumber(ws->ws_video.tr, &seq);
  if (r < 0)
    seq = whep_random32() & 0xffff;
  if (whep_video_handlers(ws, &ws->ws_video, vcodec, seq) == 0) {
    tvhinfo(LS_WEBRTC, "whep: session %s: video codec %s (payload type %d, sequence number %u)", ws->ws_id,
            vcodec == SCT_HEVC ? "H265" : "H264", vcodec == SCT_HEVC ? ws->ws_vpt265 : ws->ws_vpt264, seq);
    ws->ws_vcodec = vcodec;
    ws->ws_video.an_valid = 0;     /* the new SR reporter gets the anchor again */
  }
}

static int
whep_setup_track(whep_session_t *ws, whep_track_t *t, const whep_choice_t *ch,
                 rtcCodec codec, const char *profile, const char *trackid,
                 const char *cname)
{
  rtcTrackInit ti;
  uint32_t ssrc = whep_random32() | 1;
  int video = codec == RTC_CODEC_H264 || codec == RTC_CODEC_H265;
  int dual = video && ch->pt264 > 0 && ch->pt265 > 0;

  memset(&ti, 0, sizeof(ti));
  ti.direction   = RTC_DIRECTION_SENDONLY;
  ti.codec       = codec;
  ti.payloadType = ch->pt;
  ti.ssrc        = ssrc;
  ti.mid         = ch->mid;
  ti.name        = cname;
  ti.msid        = "tvheadend";
  ti.trackId     = trackid;
  ti.profile     = profile;
  t->rtp_off = whep_random32();
  if (video && (ch->playout_id > 0 || ch->pts_id > 0 || ch->twcc_id > 0 || dual)) {
    /*
     * rtcAddTrackEx() cannot declare RTP header extensions or several codecs:
     * without the extmap lines in the answer the receiver ignores the header
     * extensions. Describe the track by hand (the same media description
     * libdatachannel generates for H264/H265, plus the extmap lines and the
     * other codec). The codec the session starts with comes first.
     */
    char sdp[3600], ext[400] = "", rtpmap[1400] = "";
    char pts[32] = "";
    size_t n = 0, m = 0;
    int k, first = ch->vcodec == SCT_HEVC;

    if (ch->playout_id > 0)
      tvh_strlcatf(ext, sizeof(ext), n,
                   "a=extmap:%d http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n",
                   ch->playout_id);
    if (ch->pts_id > 0)
      tvh_strlcatf(ext, sizeof(ext), n, "a=extmap:%d %s\r\n", ch->pts_id, WHEP_PTS_URN);
    if (ch->twcc_id > 0)
      tvh_strlcatf(ext, sizeof(ext), n, "a=extmap:%d " WHEP_BWE_TWCC_URI "\r\n", ch->twcc_id);
    for (k = 0; k < 2; k++) {
      int hevc = (k == 0) == first;
      int pt = hevc ? ch->pt265 : ch->pt264;
      const char *fm = hevc ? ch->fmtp265 : ch->fmtp264;

      if (pt <= 0)
        continue;
      tvh_strlcatf(rtpmap, sizeof(rtpmap), m, "a=rtpmap:%d %s/90000\r\n"
                   "a=rtcp-fb:%d nack\r\na=rtcp-fb:%d nack pli\r\na=rtcp-fb:%d ccm fir\r\n"
                   "a=rtcp-fb:%d goog-remb\r\n",
                   pt, hevc ? "H265" : "H264", pt, pt, pt, pt);
      if (ch->twcc_id > 0)
        tvh_strlcatf(rtpmap, sizeof(rtpmap), m, "a=rtcp-fb:%d transport-cc\r\n", pt);
      if (fm && fm[0])
        tvh_strlcatf(rtpmap, sizeof(rtpmap), m, "a=fmtp:%d %s\r\n", pt, fm);
      n = strlen(pts);
      snprintf(pts + n, sizeof(pts) - n, "%s%d", n ? " " : "", pt);
    }
    snprintf(sdp, sizeof(sdp),
             "m=video 9 UDP/TLS/RTP/SAVPF %s\r\nc=IN IP4 0.0.0.0\r\na=mid:%s\r\n%s"
             "a=sendonly\r\na=ssrc:%u cname:%s\r\na=ssrc:%u msid:tvheadend %s\r\n"
             "a=msid:tvheadend %s\r\na=rtcp-mux\r\n%s",
             pts, ch->mid, ext, ssrc, cname, ssrc, trackid, trackid, rtpmap);
    t->tr = rtcAddTrack(ws->ws_pc, sdp);
    if (t->tr >= 0) {
      t->playout_id = ch->playout_id;
      t->pts_id = ch->pts_id;
      t->twcc_id = ch->twcc_id;
    }
  }
  if (t->tr < 0 || (t->playout_id == 0 && t->pts_id == 0 && t->twcc_id == 0 && !dual))
    t->tr = rtcAddTrackEx(ws->ws_pc, &ti);
  if (t->tr < 0) {
    tvherror(LS_WEBRTC, "whep: rtcAddTrackEx(%s) failed: %d", trackid, t->tr);
    t->tr = -1;
    return -1;
  }

  if (video) {
    ws->ws_vpt264 = ch->pt264;
    ws->ws_vpt265 = ch->pt265;
    strlcpy(ws->ws_vfmtp264, ch->fmtp264, sizeof(ws->ws_vfmtp264));
    strlcpy(ws->ws_vfmtp265, ch->fmtp265, sizeof(ws->ws_vfmtp265));
    ws->ws_vremb = ch->remb;
    ws->ws_vssrc = ssrc;
    strlcpy(ws->ws_vcname, cname, sizeof(ws->ws_vcname));
    t->ssrc = ssrc;
    return whep_video_handlers(ws, t, ch->vcodec, -1);
  } else {
    rtcPacketizerInit pi;
    int r;

    memset(&pi, 0, sizeof(pi));
    pi.ssrc           = ssrc;
    pi.cname          = cname;
    pi.payloadType    = ch->pt;
    pi.clockRate      = t->clock;
    pi.sequenceNumber = whep_random32() & 0xffff;
    pi.timestamp      = 0;
    r = rtcSetOpusPacketizer(t->tr, &pi);
    if (r == 0)
      r = rtcChainRtcpSrReporter(t->tr);
    if (r == 0)
      r = rtcChainRtcpNackResponder(t->tr, RTC_DEFAULT_MAX_STORED_PACKET_COUNT);
    if (r < 0) {
      tvherror(LS_WEBRTC, "whep: setting up media handlers for %s failed: %d", trackid, r);
      return -1;
    }
  }
  return 0;
}

/*
 * A track whose RTP payloads are built here (MPV: RFC 2250 3, MP2T: RFC 2250 2),
 * sent through the same pass-through packetizer chain as the audio.
 */
static int
whep_setup_raw(whep_session_t *ws, whep_track_t *t, const whep_choice_t *ch,
               const char *name, const char *trackid, const char *cname)
{
  rtcPacketizerInit pi;
  char sdp[1200], ext[200] = "";
  uint32_t ssrc = whep_random32() | 1;
  int r;

  if (ch->pts_id > 0)
    snprintf(ext, sizeof(ext), "a=extmap:%d %s\r\n", ch->pts_id, WHEP_PTS_URN);
  snprintf(sdp, sizeof(sdp),
           "m=%s 9 UDP/TLS/RTP/SAVPF %d\r\nc=IN IP4 0.0.0.0\r\na=mid:%s\r\n%s"
           "a=sendonly\r\na=ssrc:%u cname:%s\r\na=ssrc:%u msid:tvheadend %s\r\n"
           "a=msid:tvheadend %s\r\na=rtcp-mux\r\na=rtpmap:%d %s/90000\r\n"
           "a=rtcp-fb:%d nack\r\n",
           ch->kind[0] ? ch->kind : "video", ch->pt, ch->mid, ext, ssrc, cname, ssrc,
           trackid, trackid, ch->pt, name, ch->pt);
  t->tr = rtcAddTrack(ws->ws_pc, sdp);
  if (t->tr < 0) {
    tvherror(LS_WEBRTC, "whep: rtcAddTrack(%s) failed: %d", trackid, t->tr);
    t->tr = -1;
    return -1;
  }
  t->pts_id = ch->pts_id;
  t->clock = 90000;
  t->rtp_off = whep_random32();
  strlcpy(t->mid, ch->mid, sizeof(t->mid));
  t->ssrc = ssrc;
  memset(&pi, 0, sizeof(pi));
  pi.ssrc           = ssrc;
  pi.cname          = cname;
  pi.payloadType    = ch->pt;
  pi.clockRate      = 90000;
  pi.sequenceNumber = whep_random32() & 0xffff;
  pi.timestamp      = 0;
  r = rtcSetOpusPacketizer(t->tr, &pi);     /* one message = one RTP packet */
  if (r == 0)
    r = rtcChainRtcpSrReporter(t->tr);
  if (r == 0)
    r = rtcChainRtcpNackResponder(t->tr, RTC_DEFAULT_MAX_STORED_PACKET_COUNT);
  if (r == 0)
    r = whep_chain_pacer(t->tr);
  if (r < 0) {
    tvherror(LS_WEBRTC, "whep: setting up media handlers for %s failed: %d", trackid, r);
    return -1;
  }
  return 0;
}

/*
 * The media description of an audio m-line: every payload type of the
 * client's offer which carries a format we can send (the client has to know
 * what each type means; "first" is listed first, the preferred one), one
 * packetizer chain (SRTP, RTCP sender reports, NACK) serves all of them, the
 * payload type and the marker bit are set per packet.
 */
static void
whep_audio_sdp(const whep_session_t *ws, const whep_track_t *t, int first, int inactive,
               const char *cname, char *sdp, size_t size)
{
  char pts[96] = "", maps[1600] = "";
  size_t n = 0;
  int i, k;

  for (k = -1; k < WA_NUM; k++) {
    i = k < 0 ? first : k;
    if (i < 0 || (k >= 0 && i == first))
      continue;
    const whep_acodec_t *a = &ws->ws_ac[i];

    if (!a->offered)
      continue;
    snprintf(pts + strlen(pts), sizeof(pts) - strlen(pts), " %d", a->pt);
    tvh_strlcatf(maps, sizeof(maps), n, "a=rtpmap:%d %s/%d", a->pt, a->name, a->clock);
    if (a->chans > 0)
      tvh_strlcatf(maps, sizeof(maps), n, "/%d", a->chans);
    tvh_strlcatf(maps, sizeof(maps), n, "\r\n");
    if (a->fmtp[0])
      tvh_strlcatf(maps, sizeof(maps), n, "a=fmtp:%d %s\r\n", a->pt, a->fmtp);
  }
  snprintf(sdp, size,
           "m=audio 9 UDP/TLS/RTP/SAVPF%s\r\nc=IN IP4 0.0.0.0\r\na=mid:%s\r\n"
           "a=%s\r\na=ssrc:%u cname:%s\r\na=ssrc:%u msid:tvheadend audio%s%s\r\n"
           "a=msid:tvheadend audio%s%s\r\na=rtcp-mux\r\n%s",
           pts, t->mid, inactive ? "inactive" : "sendonly", t->ssrc, cname, t->ssrc,
           t == &ws->ws_audio ? "" : "-", t == &ws->ws_audio ? "" : t->mid,
           t == &ws->ws_audio ? "" : "-", t == &ws->ws_audio ? "" : t->mid, maps);
}

/* the format an m-line lists first: the one of the initial exchange, or the format of the stream */
static int
whep_audio_first(const whep_session_t *ws, const whep_track_t *t)
{
  int i, first = -1, k;

  if (t->p.valid && (k = whep_akind_for(ws, t->p.sct)) >= 0)
    return k;
  for (i = 0; i < WA_NUM; i++) {
    if (!ws->ws_ac[i].offered)
      continue;
    if (first < 0 || i == WA_OPUS)
      first = i;
  }
  return first;
}

/* packetizer chain of an audio track */
static int
whep_audio_chain(whep_session_t *ws, whep_track_t *t, int first, const char *cname)
{
  rtcPacketizerInit pi;
  int r;

  t->rtp_off = whep_random32();
  t->clock = ws->ws_ac[first].clock;

  memset(&pi, 0, sizeof(pi));
  pi.ssrc           = t->ssrc;
  pi.cname          = cname;
  pi.payloadType    = ws->ws_ac[first].pt;
  pi.clockRate      = t->clock;
  pi.sequenceNumber = whep_random32() & 0xffff;
  pi.timestamp      = 0;
  r = rtcSetOpusPacketizer(t->tr, &pi);     /* one message = one RTP packet: payloads are built by whep_apacketize() */
  if (r == 0)
    r = rtcChainRtcpSrReporter(t->tr);
  if (r == 0)
    r = rtcChainRtcpNackResponder(t->tr, RTC_DEFAULT_MAX_STORED_PACKET_COUNT);
  if (r < 0) {
    tvherror(LS_WEBRTC, "whep: setting up media handlers for audio failed: %d", r);
    return -1;
  }
  return 0;
}

static int
whep_setup_audio(whep_session_t *ws, const whep_choice_t *ch, const char *cname)
{
  char sdp[2400];
  int i, first;
  whep_track_t *t = &ws->ws_audio;

  first = -1;
  for (i = 0; i < WA_NUM; i++) {
    if (!ch->ac[i].offered)
      continue;
    if (first < 0 || i == WA_OPUS)
      first = i;
  }
  strlcpy(t->mid, ch->mid, sizeof(t->mid));
  t->ssrc = whep_random32() | 1;
  t->want = 1;
  for (i = 0; i < WA_NUM; i++)
    if (ch->ac[i].offered)
      t->ack_mask |= 1U << i;
  whep_audio_sdp(ws, t, first, 0, cname, sdp, sizeof(sdp));
  t->tr = rtcAddTrack(ws->ws_pc, sdp);
  if (t->tr < 0) {
    tvherror(LS_WEBRTC, "whep: rtcAddTrack(audio) failed: %d", t->tr);
    t->tr = -1;
    return -1;
  }
  ws->ws_naud = 1;
  return whep_audio_chain(ws, t, first, cname);
}

/* ------------------------------------------------------------------ */
/* SDP renegotiation of the audio m-lines                              */
/* ------------------------------------------------------------------ */

/*
 * The server is the only party which makes offers (the client never does:
 * with "perfect negotiation" the server is the impolite peer, an offer from
 * the client is refused). Messages over the control DataChannel:
 *   server -> client {"type":"offer","sdp":"..."}
 *   client -> server {"type":"answer","sdp":"..."}
 * The offer has one sendonly audio m-line per audio stream of the channel
 * (best first, m-lines of the previous offer are reused, extra ones are
 * a=inactive) with a=lang and the title in the i= line. An m-line the answer
 * takes (recvonly, port != 0) is fed with its stream.
 */

static void
whep_cname(const whep_session_t *ws, char *cname, size_t size)
{
  snprintf(cname, size, "tvh-%.8s", ws->ws_id);
}

/* describe the track anew on the PeerConnection (same mid, same Track object) */
static int
whep_audio_redescribe(whep_session_t *ws, whep_track_t *t, int inactive)
{
  char sdp[2400], cname[40];
  int first = whep_audio_first(ws, t), tr;

  whep_cname(ws, cname, sizeof(cname));
  whep_audio_sdp(ws, t, first, inactive, cname, sdp, sizeof(sdp));
  tr = rtcAddTrack(ws->ws_pc, sdp);
  if (tr < 0) {
    tvhwarn(LS_WEBRTC, "whep: session %s: re-describing audio m-line %s failed: %d", ws->ws_id, t->mid, tr);
    return -1;
  }
  /*
   * The same Track as before, but a second handle. The packetizer
   * configuration and the SR reporter are known by the first handle only:
   * t->tr stays, the new handle is kept (every one, the library has no
   * way to find it again) until the session ends.
   */
  tvh_mutex_lock(&ws->ws_mutex);
  if (ws->ws_noldh >= ws->ws_aoldh) {
    ws->ws_aoldh = ws->ws_aoldh ? ws->ws_aoldh * 2 : 16;
    ws->ws_oldh = tvh_realloc(ws->ws_oldh, ws->ws_aoldh * sizeof(ws->ws_oldh[0]));
  }
  ws->ws_oldh[ws->ws_noldh++] = tr;
  t->inactive = inactive;
  tvh_mutex_unlock(&ws->ws_mutex);
  return 0;
}

/* a new audio m-line (mid "tvh-a<n>") */
static int
whep_audio_add(whep_session_t *ws, int n)
{
  whep_track_t *t = &ws->ws_aux[n - 1];
  char sdp[2400], cname[40];
  int first;

  whep_cname(ws, cname, sizeof(cname));
  snprintf(t->mid, sizeof(t->mid), "tvh-a%d", n);
  t->ssrc = whep_random32() | 1;
  t->want = 0;
  t->ack_mask = 0;
  first = whep_audio_first(ws, t);
  if (first < 0)
    return -1;
  whep_audio_sdp(ws, t, first, 0, cname, sdp, sizeof(sdp));
  t->tr = rtcAddTrack(ws->ws_pc, sdp);
  if (t->tr < 0) {
    tvherror(LS_WEBRTC, "whep: rtcAddTrack(audio %s) failed: %d", t->mid, t->tr);
    t->tr = -1;
    return -1;
  }
  if (whep_audio_chain(ws, t, first, cname)) {
    rtcDeleteTrack(t->tr);
    t->tr = -1;
    return -1;
  }
  return 0;
}

/*
 * The offer text with the media titles (i=, RFC 8866 5.4) and the languages
 * (a=lang, RFC 8866 6.x) of the audio m-lines. libdatachannel does not know
 * both lines, they are only in the text the client sees.
 */
static char *
whep_sdp_annotate(whep_session_t *ws, const char *sdp)
{
  size_t size = strlen(sdp) + 160 * WHEP_MAX_ATR + 1, n = 0;
  char *out = tvh_malloc(size), *copy = tvh_strdup(sdp), *line;
  char *sections[WHEP_MAX_MEDIA + 1] = { NULL };
  int ns = 0, i, j;
  whep_track_t *t;

  out[0] = '\0';
  /* split into the session part and the m-line sections */
  for (line = copy; *line; ) {
    char *e = strstr(line, "\nm=");
    if (ns == 0)
      sections[ns++] = line;
    if (e == NULL)
      break;
    e++;
    if (ns >= WHEP_MAX_MEDIA)
      break;
    sections[ns++] = e;
    line = e + 1;
  }
  for (i = 0; i < ns; i++) {
    char *beg = sections[i], *end = i + 1 < ns ? sections[i + 1] : beg + strlen(beg);
    const char *mid = NULL, *eol;
    size_t len = end - beg;
    char midbuf[64] = "";
    char *p;

    if (i > 0 && !strncmp(beg, "m=audio", 7)) {
      p = memmem(beg, len, "a=mid:", 6);
      if (p) {
        sscanf(p + 6, "%63[^\r\n]", midbuf);
        mid = midbuf;
      }
    }
    t = NULL;
    if (mid)
      WHEP_FOREACH_ATR(ws, t, j)
        if (!strcmp(t->mid, mid))
          break;
    if (mid && t && j < ws->ws_naud && t->p.valid && t->p.title[0] && !t->inactive) {
      const char *tag = whep_lang_tag(t->p.lang);

      eol = memchr(beg, '\n', len);
      if (eol == NULL)
        eol = beg + len - 1;
      eol++;
      tvh_strlcatf(out, size, n, "%.*si=%s\r\n", (int)(eol - beg), beg, t->p.title);
      len -= eol - beg;
      beg = (char *)eol;
      if (tag) {
        /* append a=lang to the section (before the next m-line) */
        while (len > 0 && (beg[len - 1] == '\n' || beg[len - 1] == '\r'))
          len--;
        tvh_strlcatf(out, size, n, "%.*s\r\na=lang:%s\r\n", (int)len, beg, tag);
        continue;
      }
    }
    tvh_strlcatf(out, size, n, "%.*s", (int)len, beg);
  }
  free(copy);
  return out;
}

/* ws_mutex must be held */
static void
whep_reneg_fail(whep_session_t *ws, const char *why)
{
  tvhwarn(LS_WEBRTC, "whep: session %s: audio renegotiation: %s; the fast start audio continues",
          ws->ws_id, why);
}

/*
 * Which stream goes to which m-line: an m-line keeps its stream when the
 * stream is still there (same index and type, then same type and language,
 * then same language and kind), the other streams take the free m-lines,
 * then new ones. slot[j] is the stream of m-line j (index into l) or -1
 * (inactive). While only one stream is offered (ws_bwe_aone) it stays on the
 * m-line which is fed with it, else it goes to a free one the client takes
 * (one it rejected only when there is none). Returns the number of m-lines
 * (at most WHEP_MAX_ATR). ws_mutex must be held.
 */
static int
whep_reneg_slots(const whep_session_t *ws, const streaming_start_component_t **l, int nl,
                 int *slot)
{
  const whep_track_t *t, *pt = ws->ws_bwe_aone ? whep_audio_primary(ws) : NULL;
  unsigned used = 0;
  int pass, i, k, m = ws->ws_naud, taken = ws->ws_bwe_aone && ws->ws_reneg_done;

  for (i = 0; i < WHEP_MAX_ATR; i++)
    slot[i] = -1;
  for (i = 0; pt && nl > 0 && i < ws->ws_naud; i++)
    if (whep_atr_c(ws, i) == pt && pt->es_index == l[0]->es_index) {
      slot[i] = 0;
      used = 1;
    }
  for (pass = 0; pass < 3; pass++)
    for (i = 0; i < ws->ws_naud; i++) {
      t = i == 0 ? &ws->ws_audio : &ws->ws_aux[i - 1];
      if (slot[i] >= 0 || !t->d.valid || (taken && !t->want))
        continue;
      for (k = 0; k < nl; k++) {
        if (used & (1U << k))
          continue;
        if (!whep_lang_eq(t->d.lang, l[k]->es_lang) && (t->d.lang[0] || l[k]->es_lang[0]))
          continue;
        if (pass == 0 && !(l[k]->es_index == t->d.index && l[k]->es_type == t->d.sct))
          continue;
        if (pass == 1 && !(l[k]->es_type == t->d.sct && l[k]->es_audio_type == t->d.atype))
          continue;
        if (pass == 2 && l[k]->es_audio_type != t->d.atype)
          continue;
        slot[i] = k;
        used |= 1U << k;
        break;
      }
    }
  for (k = 0; k < nl; k++) {
    if (used & (1U << k))
      continue;
    for (i = 0; i < ws->ws_naud && (slot[i] >= 0 || (taken && !whep_atr_c(ws, i)->want)); i++)
      ;
    if (i >= ws->ws_naud && taken)      /* none the client takes is free: any free one */
      for (i = 0; i < ws->ws_naud && slot[i] >= 0; i++)
        ;
    if (i >= ws->ws_naud) {
      if (m >= WHEP_MAX_ATR)
        break;
      i = m++;
    }
    slot[i] = k;
    used |= 1U << k;
  }
  return m;
}

/* an offer can be made now; ws_mutex must be held */
static int
whep_reneg_ready(const whep_session_t *ws)
{
  return !ws->ws_reneg_sent && ws->ws_reneg_req && ws->ws_cap_reneg && !ws->ws_closing &&
         ws->ws_state == RTC_CONNECTED && ws->ws_dc >= 0 && ws->ws_naud > 0 &&
         ws->ws_cur != NULL && ws->ws_cur->su_ss != NULL &&
         getmonoclock() - ws->ws_reneg_when >= ms2mono(200);
}

/* housekeeping thread: make the offer for the audio streams of the active subscription */
static void
whep_reneg_offer(whep_session_t *ws)
{
  const streaming_start_component_t *l[WHEP_MAX_ATR];
  streaming_start_t *ss = NULL;
  char sig[sizeof(ws->ws_aud_sig)], *sdp, *ann;
  whep_track_t *t;
  int i, nl, m, naud, slot[WHEP_MAX_ATR];
  htsmsg_t *msg;

  tvh_mutex_lock(&ws->ws_mutex);
  if (!whep_reneg_ready(ws))
    goto unlock;
  ss = streaming_start_copy(ws->ws_cur->su_ss);
  ws->ws_reneg_req = 0;
  nl = whep_audio_list(ws, ss, l, WHEP_MAX_ATR);
  whep_audio_sig(ws, ss, sig, sizeof(sig));
  if (!strcmp(sig, ws->ws_aud_sig))
    goto unlock;              /* nothing changed */
  naud = ws->ws_naud;
  m = whep_reneg_slots(ws, l, nl, slot);
  /* what the m-lines stand for; m-lines without a stream are inactive */
  for (i = 0; i < m; i++) {
    t = whep_atr(ws, i);
    if (slot[i] >= 0)
      whep_mdesc_set(&t->p, l[slot[i]]);
    else
      memset(&t->p, 0, sizeof(t->p));
  }
  tvh_mutex_unlock(&ws->ws_mutex);

  /* m-lines beyond the existing ones need tracks (not fed before the answer) */
  for (i = naud; i < m; i++) {
    if (whep_audio_add(ws, i)) {
      m = i;
      break;
    }
    tvh_mutex_lock(&ws->ws_mutex);
    ws->ws_naud = i + 1;
    tvh_mutex_unlock(&ws->ws_mutex);
  }
  for (i = 0; i < naud && i < m; i++) {
    t = whep_atr(ws, i);
    if (t->inactive != !t->p.valid)
      whep_audio_redescribe(ws, t, !t->p.valid);
  }

  if (rtcSetLocalDescription(ws->ws_pc, "offer") < 0 ||
      (sdp = whep_local_description(ws->ws_pc)) == NULL) {
    tvh_mutex_lock(&ws->ws_mutex);
    whep_reneg_fail(ws, "unable to create the offer");
    goto unlock;
  }
  ann = whep_sdp_annotate(ws, sdp);
  free(sdp);
  msg = htsmsg_create_map();
  htsmsg_add_str(msg, "type", "offer");
  htsmsg_add_str(msg, "sdp", ann);
  free(ann);
  tvh_mutex_lock(&ws->ws_mutex);
  strlcpy(ws->ws_aud_sig, sig, sizeof(ws->ws_aud_sig));
  ws->ws_reneg_sent = 1;
  ws->ws_reneg_when = getmonoclock();
  ws->ws_reneg_n++;
  tvhinfo(LS_WEBRTC, "whep: session %s: audio offer #%d sent: %d audio m-line(s) (%d stream(s))",
          ws->ws_id, ws->ws_reneg_n, m, nl);
  whep_dc_send_msg(ws, msg);
unlock:
  tvh_mutex_unlock(&ws->ws_mutex);
  if (ss)
    streaming_start_unref(ss);
}

/* housekeeping thread: client answer */
static void
whep_reneg_answer(whep_session_t *ws, htsmsg_t *m)
{
  const char *sdp = htsmsg_get_str(m, "sdp");
  whep_offer_t *ans;
  whep_track_t *t;
  int i, j, k, r, n;
  char ev[640];

  tvh_mutex_lock(&ws->ws_mutex);
  r = ws->ws_reneg_sent;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (!r || sdp == NULL) {
    tvhwarn(LS_WEBRTC, "whep: session %s: answer without an offer in flight ignored", ws->ws_id);
    return;
  }
  ans = tvh_malloc(sizeof(*ans));
  if (whep_parse_offer(sdp, ans)) {
    free(ans);
    tvh_mutex_lock(&ws->ws_mutex);
    ws->ws_reneg_sent = 0;
    whep_reneg_fail(ws, "invalid answer");
    tvh_mutex_unlock(&ws->ws_mutex);
    rtcSetLocalDescription(ws->ws_pc, "rollback");
    return;
  }
  r = rtcSetRemoteDescription(ws->ws_pc, sdp, "answer");
  if (r < 0) {
    free(ans);
    tvh_mutex_lock(&ws->ws_mutex);
    ws->ws_reneg_sent = 0;
    snprintf(ev, sizeof(ev), "answer refused (%d)", r);
    whep_reneg_fail(ws, ev);
    tvh_mutex_unlock(&ws->ws_mutex);
    rtcSetLocalDescription(ws->ws_pc, "rollback");
    return;
  }

  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_reneg_sent = 0;
  n = 0;
  WHEP_FOREACH_ATR(ws, t, i) {
    const whep_media_t *am = NULL;

    for (j = 0; j < ans->nmedia; j++)
      if (!strcmp(ans->media[j].mid, t->mid) && !strcmp(ans->media[j].kind, "audio")) {
        am = &ans->media[j];
        break;
      }
    t->want = am && am->port != 0 && (am->dir == 2 || am->dir == 0) && t->p.valid;
    t->ack_mask = 0;
    if (am && t->want)
      for (j = 0; j < am->ncodecs; j++)
        for (k = 0; k < WA_NUM; k++)
          if (ws->ws_ac[k].offered && !strcasecmp(am->codecs[j].name, whep_akind_sdp[k]) &&
              am->codecs[j].pt == ws->ws_ac[k].pt)
            t->ack_mask |= 1U << k;
    if (t->want && !t->ack_mask)
      t->want = 0;
    t->d = t->p;
    if (!t->want) {
      t->es_index = -1;
      whep_queue_free(t);
    } else {
      n++;
    }
    tvhinfo(LS_WEBRTC, "whep: session %s: m-line %s: %s%s%s (formats 0x%x)", ws->ws_id, t->mid,
            t->p.valid ? "stream " : "no stream, ", t->p.valid ? t->p.title : "",
            t->want ? ", accepted" : ", not accepted", t->ack_mask);
  }
  free(ans);
  ws->ws_reneg_done = 1;
  if (ws->ws_cur && ws->ws_cur->su_ss) {
    whep_audio_assign(ws, ws->ws_cur->su_ss, 1);
    WHEP_FOREACH_ATR(ws, t, i) {
      const streaming_start_component_t *as;
      char ab[400];

      if (t->es_index < 0 ||
          (as = streaming_start_component_find_by_index(ws->ws_cur->su_ss, t->es_index)) == NULL)
        continue;
      whep_audio_json(ws, t, as, t->akind, ab, sizeof(ab));
      tvhinfo(LS_WEBRTC, "whep: session %s: audio %s", ws->ws_id, ab);
      snprintf(ev, sizeof(ev), "{\"type\":\"audio\",\"epoch\":%u,\"mid\":\"%s\",\"audio\":%s}",
               ws->ws_epoch, t->mid, ab);
      whep_dc_send_str(ws, ev);
    }
  }
  tvh_mutex_unlock(&ws->ws_mutex);
}

/* housekeeping thread: no answer in time */
static void
whep_reneg_check(whep_session_t *ws)
{
  int rollback = 0;

  tvh_mutex_lock(&ws->ws_mutex);
  if (ws->ws_reneg_sent && getmonoclock() - ws->ws_reneg_when > WHEP_RENEG_TIMEOUT) {
    ws->ws_reneg_sent = 0;
    if (!ws->ws_reneg_done)
      ws->ws_cap_reneg = 0;         /* this client does not answer: no offers */
    else {
      ws->ws_reneg_req = 1;         /* try again later */
      ws->ws_aud_sig[0] = '\0';
      ws->ws_reneg_when = getmonoclock() + WHEP_RENEG_RETRY;
    }
    whep_reneg_fail(ws, "no answer to the offer");
    rollback = 1;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (rollback)
    rtcSetLocalDescription(ws->ws_pc, "rollback");
}

/* work for the housekeeping thread; ws_mutex must be held */
static int
whep_reneg_due(const whep_session_t *ws)
{
  if (ws->ws_reneg_sent)
    return getmonoclock() - ws->ws_reneg_when > WHEP_RENEG_TIMEOUT;
  return whep_reneg_ready(ws);
}

/* HTTP --------------------------------------------------------------- */

/* link: the value of a Link header (draft-ietf-wish-whep, ICE servers), NULL none */
static void
whep_reply_link(http_connection_t *hc, int rc, const char *content,
                const char *location, const char *link)
{
  size_t size = hc->hc_reply.hq_size;
  http_arg_list_t args;

  TAILQ_INIT(&args);
  if (rc == HTTP_STATUS_SERVICE)
    http_arg_set(&args, "Retry-After", "5");
  if (link && link[0]) {
    http_arg_set(&args, "Link", link);
    if (config.cors_origin && config.cors_origin[0])
      http_arg_set(&args, "Access-Control-Expose-Headers", "Location, Link");
  }
  http_send_begin(hc);
  http_send_header(hc, rc, content, size ? (int64_t)size : INT64_MIN,
                   NULL, location, 0, NULL, NULL, &args);
  http_arg_flush(&args);
  if (!hc->hc_no_output && size)
    tcp_write_queue(hc->hc_fd, &hc->hc_reply);
  http_send_end(hc);
}

static void
whep_reply(http_connection_t *hc, int rc, const char *content,
           const char *location)
{
  whep_reply_link(hc, rc, content, location, NULL);
}

/*
 * OPTIONS on the WHEP endpoints (draft-ietf-wish-whep): the ICE servers of the configuration with
 * credentials for this client, only for clients which are allowed to use the endpoint (the
 * recording one: the recorder rights, as for its POST; else the streaming right).
 */
int
whep_http_options(http_connection_t *hc)
{
  whep_ice_server_t srv[WHEP_ICE_MAX];
  const char *u = hc->hc_url ?: "", *q;
  size_t wl = tvheadend_webroot ? strlen(tvheadend_webroot) : 0;
  char *link = NULL;
  int n, mask = ACCESS_STREAMING;

  if (wl && strncmp(u, tvheadend_webroot, wl) == 0)
    u += wl;
  if (strncmp(u, "/whep/recording", 15) == 0 && (u[15] == '\0' || u[15] == '/' || u[15] == '?'))
    mask = ACCESS_OR | ACCESS_HTSP_RECORDER | ACCESS_RECORDER;
  /* OPTIONS is not routed: take the query arguments (?auth=) from the URL */
  if ((q = strchr(u, '?')) != NULL && http_args_empty(&hc->hc_req_args))
    http_parse_args(&hc->hc_req_args, tvh_strdupa(q + 1));
  if (!http_access_verify(hc, mask)) {
    n = whep_ice_current("whep", srv, WHEP_ICE_MAX);
    link = n > 0 ? whep_ice_link(srv, n) : NULL;
  }
  whep_reply_link(hc, HTTP_STATUS_OK, NULL, NULL, link);
  free(link);
  access_destroy(hc->hc_access);
  hc->hc_access = NULL;
  return 0;
}

/* the verified account: hc_username is the header's claim, also with a ?ticket= or ?auth= */
static const char *
whep_user(http_connection_t *hc)
{
  const char *u = hc->hc_access ? hc->hc_access->aa_username : NULL;
  return u ?: "";
}

static channel_t *
whep_find_channel(const char *id)
{
  channel_t *ch = channel_find_by_uuid(id);
  if (ch == NULL && strncmp(id, "id-", 3) == 0)
    ch = channel_find_by_id(strtoul(id + 3, NULL, 10)); /* HTSP channelId */
  if (ch == NULL)
    ch = channel_find_by_number(id);
  return ch;
}

static int
whep_content_type_sdp(http_connection_t *hc)
{
  const char *ct = http_arg_get(&hc->hc_args, "Content-Type");
  return ct && strncasecmp(ct, "application/sdp", 15) == 0;
}

static int
whep_wait_gathering(whep_session_t *ws)
{
  int64_t until = getmonoclock() + ms2mono(WHEP_GATHER_TIMEOUT_MS);
  int r;

  tvh_mutex_lock(&ws->ws_mutex);
  while (!ws->ws_gathered && !ws->ws_closing && getmonoclock() < until)
    tvh_cond_timedwait(&ws->ws_cond, &ws->ws_mutex, until);
  r = ws->ws_gathered;
  tvh_mutex_unlock(&ws->ws_mutex);
  return r;
}

/*
 * A client in one of the server's subnets: drop its host candidates which
 * are not (its global IPv6 address of another subnet, say), so the media
 * goes the direct way instead of through a router. Server reflexive and
 * relay candidates stay. Returns a new offer, or NULL to use the original.
 */
static char *
whep_offer_onlink(whep_session_t *ws, const char *sdp)
{
  struct ifaddrs *ifa0 = NULL;
  const char *l, *e;
  char addr[64], typ[16], *out, *o;
  int onlink = 0, dropped = 0, pass, r;

  if (getifaddrs(&ifa0) < 0)
    return NULL;
  out = o = malloc(strlen(sdp) + 1);
  for (pass = 0; pass < 2; pass++) {
    for (l = sdp; *l; l = e) {
      e = strchr(l, '\n');
      e = e ? e + 1 : l + strlen(l);
      r = -1;
      if (strncmp(l, "a=candidate:", 12) == 0 &&
          sscanf(l, "a=candidate:%*s %*s %*s %*s %63s %*s typ %15s", addr, typ) == 2 &&
          strcmp(typ, "host") == 0)
        r = whep_ice_addr_onlink(addr, ifa0);
      if (pass == 0) {
        if (r == 1)
          onlink = 1;
        continue;
      }
      if (r == 0) {
        dropped++;
        continue;
      }
      memcpy(o, l, e - l);
      o += e - l;
    }
    if (pass == 0 && !onlink)
      break;
  }
  freeifaddrs(ifa0);
  if (!onlink || !dropped) {
    free(out);
    return NULL;
  }
  *o = '\0';
  tvhinfo(LS_WEBRTC, "whep: session %s: client in a local subnet, %d host candidate%s "
          "outside of it not used", ws->ws_id, dropped, dropped == 1 ? "" : "s");
  return out;
}

static char *
whep_local_description(int pc)
{
  int size = 8192, r;
  char *buf = NULL;

  while (size <= 256 * 1024) {
    buf = tvh_realloc(buf, size);
    r = rtcGetLocalDescription(pc, buf, size);
    if (r >= 0)
      return buf;
    if (r != RTC_ERR_TOO_SMALL)
      break;
    size *= 2;
  }
  free(buf);
  return NULL;
}

/* control messages --------------------------------------------------- */

static htsmsg_t *
whep_ctl_reply_new(int64_t id, int has_id, int ok, const char *error)
{
  htsmsg_t *r = htsmsg_create_map();

  if (has_id)
    htsmsg_add_s64(r, "id", id);
  htsmsg_add_str(r, "type", "reply");
  htsmsg_add_bool(r, "ok", ok);
  if (error)
    htsmsg_add_str(r, "error", error);
  return r;
}

static void
whep_ctl_reply_send(whep_session_t *ws, htsmsg_t *r)
{
  tvh_mutex_lock(&ws->ws_mutex);
  whep_dc_send_msg(ws, r);
  tvh_mutex_unlock(&ws->ws_mutex);
}

/* seconds of the timeshift buffer of a subscription, 0: the server has no timeshift */
static uint32_t
whep_ts_period(void)
{
#if ENABLE_TIMESHIFT
  if (!timeshift_conf.enabled)
    return 0;
  return timeshift_conf.unlimited_period ? ~0U : timeshift_conf.max_period * 60;
#else
  return 0;
#endif
}

/* global_lock held: the profile (NULL automatic) and timeshift of the client's channel tune, kept for a retune */
static void
whep_tune_set(whep_session_t *ws, const char *pro, int want_ts)
{
  char *p = pro ? tvh_strdup(pro) : NULL;

  free(ws->ws_tune_pro);
  ws->ws_tune_pro = p;
  ws->ws_tune_ts = want_ts;
}

/*
 * Subscribe to the channel (profile choice as described at
 * whep_pick_profile) and make it the active one; the previous active
 * subscription is kept as a zap-back one. A prepared subscription of the
 * channel is activated instead of subscribing anew (*prepared = 1). With
 * standby the new subscription waits for the connection (its media is
 * cached meanwhile). want_ts: 0 the subscription gets a timeshift buffer if
 * the server has timeshift enabled and the session wants it; 1 a timeshift
 * buffer is required; -1 none. A prepared subscription is used when its buffer
 * matches that choice. global_lock must be held.
 * Returns 0 or the whep_sub_create() code; with -1 (profile not allowed) the
 * current subscription is left as it is.
 */
static int
whep_do_tune(whep_session_t *ws, channel_t *ch, const char *explicit_pro,
             int switch_tc, int standby, int want_ts, int *prepared, int *error)
{
  const char *mode, *vmode, *pname;
  char chuuid[UUID_HEX_SIZE];
  int src_audio, src_video, transcode, vtc, bdet, rc, fresh;
  uint32_t ts_period;
  whep_sub_t *su;

  *prepared = 0;
  idnode_uuid_as_str(&ch->ch_id, chuuid);
  src_audio = whep_best_audio_type(ws, ch);
  src_video = whep_source_video(ch);
  pname = whep_pick_profile(ws, chuuid, src_audio, src_video, explicit_pro, switch_tc,
                            &transcode, &vtc, &bdet, &mode, &vmode);
  tvhinfo(LS_WEBRTC, "whep: session %s: channel '%s': source audio %s video %s, %s, %s, profile '%s'",
          ws->ws_id, channel_get_name(ch, channel_blank_name),
          src_audio == SCT_NONE ? "unknown" : streaming_component_type2txt(src_audio),
          src_video == SCT_NONE ? "unknown" : streaming_component_type2txt(src_video),
          mode, vmode, pname);
  /* a profile which cannot be used fails before the current channel is dropped */
  if (whep_profile_allowed(ws, pname, vtc, src_audio, whep_audio_types(ch)) == NULL)
    return -1;

  tvh_mutex_lock(&ws->ws_mutex);
  if (want_ts == 0 && !ws->ws_ts_on)
    want_ts = -1;
  ts_period = want_ts >= 0 ? whep_ts_period() : 0;
  fresh = switch_tc || ws->ws_force_new;
  ws->ws_force_new = 0;
  su = (explicit_pro || fresh || standby) ? NULL : whep_prep_find(ws, chuuid, pname);
  if (su && want_ts >= 0 && ts_period && whep_prch_timeshift(&su->su_prch) == NULL)
    su = NULL;                  /* a timeshift buffer is required: this one has none */
  if (su && want_ts < 0 && whep_prch_timeshift(&su->su_prch))
    su = NULL;                  /* no timeshift wanted: this one has a buffer (on-demand timeshift) */
  if (su) {
    /* off the list (whep_demote_cur() trims it), classified as activating until it is active:
     * its stream messages meanwhile neither fail it as a prepared one nor leave work for the trim */
    TAILQ_REMOVE(&ws->ws_preps, su, su_link);
    su->su_expire = 0;
    su->su_listed = 0;
    su->su_bdet = bdet;
    ws->ws_activating = su;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  whep_demote_cur(ws, chuuid, !fresh && !standby);
  if (su) {
    int wake;

    subscription_change_weight(su->su_sub, 0);   /* the weight of a normal viewer */
    tvh_mutex_lock(&ws->ws_mutex);
    ws->ws_activating = NULL;
    wake = whep_activate_locked(ws, su);
    tvh_mutex_unlock(&ws->ws_mutex);
    if (wake)
      whep_wakeup();
    *prepared = 1;
    return 0;
  }

  rc = whep_sub_create(ws, ch, pname, src_audio, transcode, vtc, bdet, 0, ts_period, &su, error);
  if (rc)
    return rc;
  if (standby) {
    tvh_mutex_lock(&ws->ws_mutex);
    ws->ws_standby = su;
    ws->ws_nosub_since = 0;
    if (ws->ws_connected)
      ws->ws_activate_req = 1;
    tvh_mutex_unlock(&ws->ws_mutex);
    if (ws->ws_activate_req)
      whep_wakeup();
  } else {
    whep_activate(ws, su);
  }
  return 0;
}

static void
whep_ctl_tune(whep_session_t *ws, htsmsg_t *m, int64_t id, int has_id)
{
  const char *chid = htsmsg_get_str(m, "channel");
  const char *explicit_pro = htsmsg_get_str(m, "profile");
  const char *err = NULL;
  char chname[256] = "", chuuid[UUID_HEX_SIZE] = "";
  channel_t *ch;
  htsmsg_t *r;
  int rc, error = 0, had_sub = 0, prepared = 0, want_ts = 0, b, same = 0;
  uint32_t epoch = 0;

  if (!htsmsg_get_bool(m, "timeshift", &b))
    want_ts = b ? 1 : -1;

  explicit_pro = whep_profile_arg(explicit_pro);
  if (chid == NULL || chid[0] == '\0') {
    err = "missing channel";
    chid = "";
  } else {
    tvh_mutex_lock(&global_lock);
    ch = whep_find_channel(chid);
    if (ch == NULL) {
      err = "unknown channel";
    } else if (access_verify2(ws->ws_access, ACCESS_STREAMING) ||
               !channel_access(ch, ws->ws_access, 0)) {
      err = "no access";
    } else {
      strlcpy(chname, channel_get_name(ch, channel_blank_name), sizeof(chname));
      idnode_uuid_as_str(&ch->ch_id, chuuid);
      had_sub = ws->ws_cur != NULL;
      tvh_mutex_lock(&ws->ws_mutex);
      same = want_ts > 0 && !explicit_pro && ws->ws_cur && !ws->ws_cur->su_failed &&
             !ws->ws_cur->su_explicit && whep_prch_timeshift(&ws->ws_cur->su_prch) &&
             !strcmp(ws->ws_chuuid, chuuid);
      tvh_mutex_unlock(&ws->ws_mutex);
      if (same)
        rc = 0;                 /* the running subscription has the timeshift already: keep it */
      else
        rc = whep_do_tune(ws, ch, explicit_pro, 0, 0, want_ts, &prepared, &error);
      if (rc == 0)
        whep_tune_set(ws, explicit_pro, want_ts);
      if (rc == -1) {
        err = "profile not allowed";
        had_sub = 0;            /* checked first: the current channel plays on */
      } else if (rc == -2)
        err = "unable to create the profile chain";
      else if (rc == -3)
        err = streaming_code2txt(error);
      epoch = ws->ws_epoch;
    }
    tvh_mutex_unlock(&global_lock);
  }

  if (err == NULL) {
    tvh_mutex_lock(&ws->ws_mutex);
    free(ws->ws_channel);
    ws->ws_channel = tvh_strdup(chname);
    tvh_mutex_unlock(&ws->ws_mutex);
  } else if (chuuid[0] && had_sub) {
    /* the old subscription is gone, the new one failed */
    tvh_mutex_lock(&ws->ws_mutex);
    whep_dc_event_stop(ws, "error", err);
    tvh_mutex_unlock(&ws->ws_mutex);
  }
  if (err)
    tvhinfo(LS_WEBRTC, "whep: session %s: tune user '%s' channel '%s' (%s): failed: %s",
            ws->ws_id, ws->ws_username, chid, chname[0] ? chname : "-", err);
  else
    tvhinfo(LS_WEBRTC, "whep: session %s: tune user '%s' channel '%s' (%s): ok, epoch %u%s",
            ws->ws_id, ws->ws_username, chid, chname, epoch, prepared ? " (prepared)" : "");
  r = whep_ctl_reply_new(id, has_id, err == NULL, err);
  if (err == NULL) {
    htsmsg_add_u32(r, "epoch", epoch);
    htsmsg_add_str(r, "channel", chuuid);
    htsmsg_add_bool(r, "prepared", prepared);
  }
  whep_ctl_reply_send(ws, r);
}

/*
 * audio {"index":n} or {"lang":"deu"}: switch the audio stream of the
 * subscription. The streams are listed in the start event. With a
 * transcoded session only the streams the transcoder delivers (the profile
 * limits them) can be chosen.
 */
static void
whep_ctl_audio(whep_session_t *ws, htsmsg_t *m, int64_t id)
{
  const char *lang = htsmsg_get_str(m, "lang"), *err = NULL;
  int64_t idx = -1;
  int has_idx = htsmsg_get_s64(m, "index", &idx) == 0, k, kind = -1, i, ai;
  const streaming_start_component_t *ssc, *sel = NULL;
  streaming_start_t *ss;
  whep_track_t *at;
  char buf[512];
  htsmsg_t *r, *a;

  tvh_mutex_lock(&ws->ws_mutex);
  ss = ws->ws_cur ? ws->ws_cur->su_ss : NULL;
  if (ss == NULL || ws->ws_audio.tr < 0) {
    err = "not streaming";
  } else if (!ws->ws_audio.want) {
    err = "the first audio m-line is not negotiated (choose the stream in the SDP answer)";
  } else if (!has_idx && (lang == NULL || lang[0] == '\0')) {
    err = "index or lang required";
  } else {
    for (i = 0; i < ss->ss_num_components; i++) {
      ssc = &ss->ss_components[i];
      if (ssc->ssc_disabled || !SCT_ISAUDIO(ssc->es_type) || ssc->es_receiver_mix)
        continue;
      if (has_idx ? ssc->es_index != idx : !whep_lang_eq(ssc->es_lang, lang))
        continue;
      if ((k = whep_akind_acked(ws, ssc->es_type, ws->ws_audio.ack_mask)) < 0) {
        err = "codec of the audio stream is not in the offer";
        continue;
      }
      if (!(ws->ws_audio.ack_mask & (1U << k))) {
        err = "codec of the audio stream is not accepted in the answer";
        continue;
      }
      sel = ssc;
      kind = k;
      err = NULL;
      break;
    }
    if (sel == NULL && err == NULL)
      err = "no such audio stream";
    /* a stream feeds one m-line only (the packets go to the first which has it) */
    if (sel) {
      WHEP_FOREACH_ATR(ws, at, ai) {
        if (at != &ws->ws_audio && at->es_index == sel->es_index) {
          sel = NULL;
          err = "the audio stream is on another audio m-line";
          break;
        }
      }
    }
  }
  if (sel) {
    if (lang && lang[0])
      strlcpy(ws->ws_alang, lang, sizeof(ws->ws_alang));
    ws->ws_aindex = sel->es_index;
    ws->ws_apid = sel->es_pid;
    strlcpy(ws->ws_aclang, sel->es_lang, sizeof(ws->ws_aclang));
    ws->ws_aatype = sel->es_audio_type;
    whep_queue_free(&ws->ws_audio);
    whep_audio_apply(ws, &ws->ws_audio, sel, kind);
    ws->ws_audio.epoch_frames = 0;
    if (ws->ws_reneg_done)
      whep_mdesc_set(&ws->ws_audio.d, sel);   /* a tune finds the stream again */
    whep_audio_json(ws, &ws->ws_audio, sel, kind, buf, sizeof(buf));
    tvhinfo(LS_WEBRTC, "whep: session %s: audio switched: %s", ws->ws_id, buf);
    {
      char ev[640];

      snprintf(ev, sizeof(ev), "{\"type\":\"audio\",\"epoch\":%u,\"mid\":\"%s\",\"audio\":%s}",
               ws->ws_epoch, ws->ws_audio.mid, buf);
      whep_dc_send_str(ws, ev);
    }
  }
  r = whep_ctl_reply_new(id, 1, sel != NULL, err);
  if (sel && (a = htsmsg_json_deserialize(buf)) != NULL)
    htsmsg_add_msg(r, "audio", a);
  whep_dc_send_msg(ws, r);
  tvh_mutex_unlock(&ws->ws_mutex);
}

/*
 * prepare {"channels":[...]}: keep up to two channels subscribed with a low
 * weight (they never take a tuner from viewers or recordings), the list
 * replaces the previous one. The zap-back subscription stays until it
 * expires.
 */
static void
whep_ctl_prepare(whep_session_t *ws, htsmsg_t *m, int64_t id)
{
  htsmsg_t *cc = htsmsg_get_list(m, "channels"), *r, *out;
  htsmsg_field_t *f;
  channel_t *chs[WHEP_PREP_MAX];
  char uu[WHEP_PREP_MAX][UUID_HEX_SIZE];
  const char *c;
  int n = 0, i, error, transcode, vtc, bdet, src_audio, rc;
  int64_t now = getmonoclock();
  const char *mode, *vmode, *pname;
  whep_sub_t *su, *next;

  if (cc == NULL) {
    whep_ctl_reply_send(ws, whep_ctl_reply_new(id, 1, 0, "channels required"));
    return;
  }
  tvh_mutex_lock(&global_lock);
  HTSMSG_FOREACH(f, cc) {
    c = htsmsg_field_get_str(f);
    if (c == NULL || n >= WHEP_PREP_MAX)
      continue;
    chs[n] = whep_find_channel(c);
    if (chs[n] == NULL || access_verify2(ws->ws_access, ACCESS_STREAMING) ||
        !channel_access(chs[n], ws->ws_access, 0))
      continue;
    idnode_uuid_as_str(&chs[n]->ch_id, uu[n]);
    for (i = 0; i < n; i++)
      if (!strcmp(uu[i], uu[n]))
        break;
    if (i < n || (ws->ws_cur && !strcmp(ws->ws_cur->su_chuuid, uu[n])))
      continue;
    n++;
  }

  /* release the ones which are not wanted (the zap-back one stays) */
  tvh_mutex_lock(&ws->ws_mutex);
  for (su = TAILQ_FIRST(&ws->ws_preps); su; su = next) {
    next = TAILQ_NEXT(su, su_link);
    for (i = 0; i < n; i++)
      if (!strcmp(su->su_chuuid, uu[i]))
        break;
    su->su_listed = i < n;
    if (i < n)
      su->su_expire = 0;
  }
  tvh_mutex_unlock(&ws->ws_mutex);

  out = htsmsg_create_list();
  for (i = 0; i < n; i++) {
    src_audio = whep_best_audio_type(ws, chs[i]);
    pname = whep_pick_profile(ws, uu[i], src_audio, whep_source_video(chs[i]), NULL, 0,
                              &transcode, &vtc, &bdet, &mode, &vmode);
    tvh_mutex_lock(&ws->ws_mutex);
    su = whep_prep_find(ws, uu[i], pname);
    if (su)
      su->su_listed = 1;
    tvh_mutex_unlock(&ws->ws_mutex);
    if (su == NULL) {
      error = 0;
      rc = whep_sub_create(ws, chs[i], pname, src_audio, transcode, vtc, bdet,
                           WHEP_PREP_WEIGHT, whep_prep_ts_period(ws), &su, &error);
      if (rc) {
        tvhinfo(LS_WEBRTC, "whep: session %s: unable to prepare '%s' (%d)", ws->ws_id,
                channel_get_name(chs[i], channel_blank_name), rc);
        continue;
      }
      tvhinfo(LS_WEBRTC, "whep: session %s: channel '%s' prepared: %s, %s, profile '%s'",
              ws->ws_id, su->su_chname, mode, vmode, pname);
      su->su_listed = 1;
      tvh_mutex_lock(&ws->ws_mutex);
      TAILQ_INSERT_TAIL(&ws->ws_preps, su, su_link);
      tvh_mutex_unlock(&ws->ws_mutex);
    }
    htsmsg_add_str(out, NULL, uu[i]);
  }
  /* unlisted without zap-back time left, and too many */
  tvh_mutex_lock(&ws->ws_mutex);
  for (su = TAILQ_FIRST(&ws->ws_preps); su; su = next) {
    next = TAILQ_NEXT(su, su_link);
    if (!su->su_listed && !su->su_expire)
      su->su_expire = 1;              /* due */
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  whep_prep_trim(ws, now);
  tvh_mutex_unlock(&global_lock);

  r = whep_ctl_reply_new(id, 1, 1, NULL);
  htsmsg_add_msg(r, "channels", out);
  whep_ctl_reply_send(ws, r);
}

/* housekeeping thread: subscribe again (the start message of the running subscription lacks
   audio streams (early start), or hello asked for a timeshift buffer) */
static void
whep_retune_run(whep_session_t *ws)
{
  channel_t *ch;
  int retune, error = 0, prepared;

  tvh_mutex_lock(&ws->ws_mutex);
  retune = ws->ws_retune && ws->ws_cur && !ws->ws_closing;
  if (retune)
    ws->ws_retune = 0;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (!retune)
    return;
  tvh_mutex_lock(&global_lock);
  ch = channel_find_by_uuid(ws->ws_chuuid);
  if (ch)       /* the profile the client asked for stays */
    whep_do_tune(ws, ch, ws->ws_tune_pro, 0, 0, ws->ws_tune_ts, &prepared, &error);
  tvh_mutex_unlock(&global_lock);
}

/*
 * pause, resume, speed, seek, live: the requests go to the timeshift reader
 * of the active subscription; the reply comes with its answer (the effective
 * speed, or the position seeked to).
 */
static void
whep_ctl_timeshift(whep_session_t *ws, htsmsg_t *m, int64_t id, const char *type)
{
  whep_sub_t *su;
  const char *err = NULL;
  streaming_skip_t skip;
  int speed = 100, isspeed = 1, kind = WHEP_PEND_SPEED;
  int64_t v;

  whep_retune_run(ws);        /* the buffer a hello queued with this request asked for */
  memset(&skip, 0, sizeof(skip));
  if (!strcmp(type, "pause")) {
    speed = 0;
  } else if (!strcmp(type, "speed")) {
    if (htsmsg_get_s32(m, "speed", &speed))
      err = "speed required";
    speed = MINMAX(speed, -WHEP_TS_SPEED_MAX, WHEP_TS_SPEED_MAX);
  } else if (!strcmp(type, "seek") || !strcmp(type, "seekabs")) {
    isspeed = 0;
    kind = WHEP_PEND_SKIP;
    if (!htsmsg_get_s64(m, "time", &v))
      skip.type = SMT_SKIP_ABS_TIME;
    else if (strcmp(type, "seekabs") && !htsmsg_get_s64(m, "relative", &v))
      skip.type = SMT_SKIP_REL_TIME;
    else
      err = "time or relative required";
    skip.time = v * 90;                /* ms -> 90 kHz */
  } else if (!strcmp(type, "live")) {
    isspeed = 0;
    kind = WHEP_PEND_LIVE;
    skip.type = SMT_SKIP_LIVE;
  }                                    /* resume: speed 100 */
  /* the sound is sent at normal speed only: without a video m-line pause and resume only */
  if (err == NULL && isspeed && speed != 0 && speed != 100 && ws->ws_video.tr < 0)
    err = "no video: pause and resume only";

  tvh_mutex_lock(&global_lock);
  su = ws->ws_cur;
  if (err == NULL && su && su->su_rec && kind == WHEP_PEND_LIVE)
    err = "a recording has no live position";
  if (err == NULL && (su == NULL || (su->su_rec == NULL &&
                                     (su->su_sub == NULL || whep_prch_timeshift(&su->su_prch) == NULL))))
    err = ws->ws_ts_on ? "no timeshift in this tune" : "timeshift is off";
  if (err == NULL && su->su_rec == NULL && su->su_sub->ths_service == NULL)
    err = "not started";      /* subscription_set_speed/skip() would drop the request */
  if (err == NULL && isspeed && speed != 0 && speed != 100) {
    /* a video track without a video stream for it is no picture either */
    tvh_mutex_lock(&ws->ws_mutex);
    if (ws->ws_video.es_index < 0)
      err = "no video: pause and resume only";
    tvh_mutex_unlock(&ws->ws_mutex);
  }
  if (err == NULL && su->su_rec && whep_rec_cmd_busy(su->su_rec, !isspeed, speed))
    err = "busy";             /* the reader takes one command of a kind at a time */
  if (err == NULL) {
    tvh_mutex_lock(&ws->ws_mutex);
    /* the recording reader marks its own changes: any speed answers a request to it */
    if (whep_pend_add(ws, id, kind, su->su_rec ? WHEP_PEND_ANY : speed)) {
      err = "busy";
    } else if (su->su_rec) {
      /* with the reply waiting: the reader answers each command, its own changes are marked */
      tvhdebug(LS_WEBRTC, "whep: session %s: timeshift %s", ws->ws_id, type);
      if (isspeed) {
        whep_rec_set_speed(su->su_rec, speed);
      } else {
        whep_rec_seek(su->su_rec, skip.type == SMT_SKIP_REL_TIME, skip.time / 90);
      }
    }
    if (err == NULL && !isspeed) {
      /* no bandwidth switch while seeks come and for a while after the last one; the keyframe
         burst of each new position is no congestion */
      ws->ws_bwe_seek = getmonoclock();
      tvh_mutex_lock(&ws->ws_bwe_mutex);
      ws->ws_bwe.nocong_us = ws->ws_bwe_seek + WHEP_BWE_SEEK_HOLD;
      tvh_mutex_unlock(&ws->ws_bwe_mutex);
    }
    tvh_mutex_unlock(&ws->ws_mutex);
  }
  if (err == NULL && su->su_rec == NULL) {
    tvhdebug(LS_WEBRTC, "whep: session %s: timeshift %s", ws->ws_id, type);
    su->su_ts_used = 1;
    if (isspeed)
      subscription_set_speed(su->su_sub, speed);
    else
      subscription_set_skip(su->su_sub, &skip);
  }
  tvh_mutex_unlock(&global_lock);
  if (err)
    whep_ctl_reply_send(ws, whep_ctl_reply_new(id, 1, 0, err));
}

static void
whep_ctl_message(whep_session_t *ws, const char *text)
{
  htsmsg_t *m, *r, *l;
  const char *type;
  int64_t id = 0;
  int has_id;

  m = htsmsg_json_deserialize(text);
  if (m == NULL) {
    tvhwarn(LS_WEBRTC, "whep: session %s: invalid control message", ws->ws_id);
    whep_ctl_reply_send(ws, whep_ctl_reply_new(0, 0, 0, "invalid message"));
    return;
  }
  has_id = htsmsg_get_s64(m, "id", &id) == 0;
  type = htsmsg_get_str(m, "type");
  tvhtrace(LS_WEBRTC, "whep: session %s: control rx: %s", ws->ws_id, text);

  if (type && strcmp(type, "answer") == 0) {
    whep_reneg_answer(ws, m);             /* answer to the offer of the server (no id) */
  } else if (type && strcmp(type, "offer") == 0) {
    /* glare: the server is the only one which makes offers (impolite peer, W3C perfect negotiation) */
    tvhwarn(LS_WEBRTC, "whep: session %s: offer of the client refused", ws->ws_id);
    r = whep_ctl_reply_new(id, has_id, 0, "offers of the client are not accepted, "
                                          "the server is the only one which makes offers");
    whep_ctl_reply_send(ws, r);
  } else if (!has_id || type == NULL) {
    r = whep_ctl_reply_new(id, has_id, 0, "id and type required");
    whep_ctl_reply_send(ws, r);
  } else if (strcmp(type, "hello") == 0) {
    htsmsg_t *cc = htsmsg_get_list(m, "caps"), *acc = htsmsg_create_list();
    htsmsg_field_t *f;
    const char *cap, *hl = htsmsg_get_str(m, "lang");
    int has_ts = 0;

    if (hl && hl[0]) {
      tvh_mutex_lock(&ws->ws_mutex);
      strlcpy(ws->ws_alang, hl, sizeof(ws->ws_alang));   /* preferred audio language */
      tvh_mutex_unlock(&ws->ws_mutex);
    }

    if (cc)
      HTSMSG_FOREACH(f, cc) {
        cap = htsmsg_field_get_str(f);
        if (cap == NULL)
          continue;
        tvh_mutex_lock(&ws->ws_mutex);
        if (strcmp(cap, "bframes") == 0)
          ws->ws_bframes_ok = 1;
        else if (strcmp(cap, "audio-tracks") == 0) {
          ws->ws_early = 0;     /* all audio streams in the start message (no early start) */
          if (ws->ws_cur && ws->ws_cur->su_early)
            ws->ws_retune = 1;  /* also for the channel the POST tuned */
        }
        else if (strcmp(cap, "renegotiation") == 0 && ws->ws_naud > 0) {
          /* the server offers the audio streams as m-lines; it needs all of them in the start message */
          ws->ws_cap_reneg = 1;
          ws->ws_early = 0;
          ws->ws_reneg_req = 1;
          if (ws->ws_cur && ws->ws_cur->su_early)
            ws->ws_retune = 1;
        }
        else if (strcmp(cap, "noidr") == 0)
          ws->ws_idr_rewrite = 0;
        else if (strcmp(cap, "status") == 0)
          ws->ws_cap_status = 1;
        else if (strcmp(cap, "timeshift") == 0 && whep_ts_period())
          has_ts = 1;
        else
          cap = NULL;
        tvh_mutex_unlock(&ws->ws_mutex);
        if (cap)
          htsmsg_add_str(acc, NULL, cap);
      }
    if (cc) {
      /* the timeshift capability enables the buffers (also for the channel the POST tuned without
         one: subscribed again); without it the session option (timeshift=1 in the POST) stays */
      tvh_mutex_lock(&global_lock);
      tvh_mutex_lock(&ws->ws_mutex);
      ws->ws_ts_on |= has_ts;
      if (has_ts && ws->ws_tune_ts == 0 && ws->ws_cur && !ws->ws_cur->su_rec &&
          whep_prch_timeshift(&ws->ws_cur->su_prch) == NULL)
        ws->ws_retune = 1;
      tvh_mutex_unlock(&ws->ws_mutex);
      tvh_mutex_unlock(&global_lock);
    }
    r = whep_ctl_reply_new(id, 1, 1, NULL);
    htsmsg_add_u32(r, "version", 1);
    tvh_mutex_lock(&ws->ws_mutex);
    tvh_mutex_unlock(&ws->ws_mutex);
    l = htsmsg_create_list();
    htsmsg_add_str(l, NULL, "tune");
    htsmsg_add_str(l, NULL, "stop");
    htsmsg_add_str(l, NULL, "bframes");
    htsmsg_add_str(l, NULL, "transcode");
    htsmsg_add_str(l, NULL, "prepare");
    htsmsg_add_str(l, NULL, "audio-passthrough");
    htsmsg_add_str(l, NULL, "audio");
    htsmsg_add_str(l, NULL, "audio-tracks");
    htsmsg_add_str(l, NULL, "renegotiation");
    htsmsg_add_str(l, NULL, "status");
    if (whep_ts_period()) {
      htsmsg_t *tsm = htsmsg_create_map();

      htsmsg_add_str(l, NULL, "timeshift");
      /* seconds of buffer per subscription, 0: unlimited */
      htsmsg_add_u32(tsm, "max_period", whep_ts_period() == ~0U ? 0 : whep_ts_period());
      htsmsg_add_msg(r, "timeshift", tsm);
    }
    htsmsg_add_msg(r, "caps", l);
    htsmsg_add_msg(r, "accepted", acc);
    whep_ctl_reply_send(ws, r);
    tvh_mutex_lock(&ws->ws_mutex);
    if (ws->ws_cap_status && ws->ws_cur && ws->ws_video.es_index < 0 && !ws->ws_sub_failed) {
      /* the subscription of the POST is still starting (the client waits for its first media) */
      ws->ws_status_key[0] = '\0';
      whep_dc_event_status(ws, "tuning", 0, -1, 1);
    }
    tvh_mutex_unlock(&ws->ws_mutex);
  } else if (strcmp(type, "tune") == 0) {
    whep_ctl_tune(ws, m, id, has_id);
  } else if (strcmp(type, "prepare") == 0) {
    whep_ctl_prepare(ws, m, id);
  } else if (strcmp(type, "audio") == 0) {
    whep_ctl_audio(ws, m, id);
  } else if (!strcmp(type, "pause") || !strcmp(type, "resume") || !strcmp(type, "speed") ||
             !strcmp(type, "seek") || !strcmp(type, "seekabs") || !strcmp(type, "live")) {
    whep_ctl_timeshift(ws, m, id, type);
  } else if (strcmp(type, "stop") == 0) {
    int had;
    tvh_mutex_lock(&global_lock);
    had = ws->ws_cur != NULL;
    whep_unsubscribe_playing(ws);
    tvh_mutex_unlock(&global_lock);
    tvhinfo(LS_WEBRTC, "whep: session %s: stop user '%s'%s", ws->ws_id,
            ws->ws_username, had ? "" : " (not subscribed)");
    tvh_mutex_lock(&ws->ws_mutex);
    if (had)
      whep_dc_event_stop(ws, "client", "stopped by client");
    whep_dc_send_msg(ws, whep_ctl_reply_new(id, 1, 1, NULL));
    tvh_mutex_unlock(&ws->ws_mutex);
  } else {
    whep_ctl_reply_send(ws, whep_ctl_reply_new(id, 1, 0, "unknown type"));
  }
  htsmsg_destroy(m);
}

/*
 * Make before break. A change of the profile (passthrough <-> transcoding, the size, QP or bitrate
 * of the VAAPI encoder, the audio codec) starts the new subscription next to the active one, which
 * keeps sending. When the new one has a keyframe (and audio) it takes over at that picture: no
 * stop of the stream, no wait for a keyframe, the RTP timeline goes on (see whep_rebase()).
 */
#define WHEP_NEXT_TIMEOUT  10000000   /* us: the new subscription gets no keyframe: the old way */

/* ws_mutex held */
static int
whep_next_due_locked(whep_session_t *ws, int64_t now)
{
  return ws->ws_next && (ws->ws_next_ready || ws->ws_next->su_failed ||
                         now - ws->ws_next_since > WHEP_NEXT_TIMEOUT);
}

static int
whep_next_due(whep_session_t *ws, int64_t now)
{
  return whep_next_due_locked(ws, now);
}

/*
 * global_lock held: the profile of a replacement. The bandwidth keeps the profile the client
 * asked for (the estimate sets its rate control, see whep_sub_create()); a switch to video
 * transcoding (B frames, a source codec the client cannot decode, a VAAPI encoder that does not
 * work) has no picture from that profile: the automatic choice.
 */
static const char *
whep_replace_pro(whep_session_t *ws, int sw)
{
  return sw ? NULL : ws->ws_tune_pro;
}

/* global_lock held: the old way, the active subscription is replaced after a stop */
static void
whep_switch_hard(whep_session_t *ws, int sw)
{
  channel_t *ch;
  int error = 0, prepared;

  tvh_mutex_lock(&ws->ws_mutex);
  if (sw)
    whep_dc_event_stop(ws, "codec-change", "switching to video transcoding");
  else
    whep_dc_event_stop(ws, "bandwidth", "adapting to the bandwidth of the client");
  ws->ws_force_new = 1;
  tvh_mutex_unlock(&ws->ws_mutex);
  ch = ws->ws_cur ? channel_find_by_uuid(ws->ws_chuuid) : NULL;
  if (!ch || whep_do_tune(ws, ch, whep_replace_pro(ws, sw), sw, 0, ws->ws_tune_ts, &prepared, &error)) {
    if (ch) {
      tvh_mutex_lock(&ws->ws_mutex);
      whep_dc_event_stop(ws, "error", "unable to switch to video transcoding");
      tvh_mutex_unlock(&ws->ws_mutex);
    }
  }
}

/* ws_mutex held: a bandwidth change is dropped, the subscription su stays and so do its modes */
static void
whep_bwe_keep_locked(whep_session_t *ws, const whep_sub_t *su)
{
  ws->ws_bwe_tc = su->su_bwe_tc;
  ws->ws_bwe_atc = su->su_bwe_atc;
  ws->ws_bwe_vkbps = su->su_bwe_vkbps;
  ws->ws_bwe_qp = su->su_bwe_qp;
  ws->ws_bwe_h = su->su_bwe_h;
}

/*
 * global_lock held: a bandwidth replacement which did not start. Paused or away from live the
 * active subscription stays (the old way would resume at live), the controller may ask again
 * back at live. 1 if it stays.
 */
static int
whep_bwe_keep(whep_session_t *ws, int sw)
{
  int away;

  if (sw)
    return 0;
  tvh_mutex_lock(&ws->ws_mutex);
  away = ws->ws_cur && whep_bwe_away(ws, 0);
  if (away)
    whep_bwe_keep_locked(ws, ws->ws_cur);
  tvh_mutex_unlock(&ws->ws_mutex);
  if (away)
    tvhinfo(LS_WEBRTC, "whep: session %s: bandwidth change dropped: paused, seeking or off live",
            ws->ws_id);
  return away;
}

/* global_lock held: start the new subscription. Returns 0 if it runs, -1: do it the old way */
static int
whep_next_start(whep_session_t *ws, int sw)
{
  const char *mode, *vmode, *pname;
  char chuuid[UUID_HEX_SIZE];
  int src_audio, src_video, transcode, vtc, bdet, rc, error = 0;
  uint32_t ts_period;
  whep_sub_t *su = NULL;
  channel_t *ch;

  tvh_mutex_lock(&ws->ws_mutex);
  rc = ws->ws_cur == NULL || ws->ws_cur->su_rec || (sw ? whep_ts_away(ws) : whep_bwe_away(ws, 0)) ||
       ws->ws_next || ws->ws_connected == 0;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (rc) {
    return -1;
  }
  ch = channel_find_by_uuid(ws->ws_chuuid);
  if (ch == NULL)
    return -1;
  idnode_uuid_as_str(&ch->ch_id, chuuid);
  src_audio = whep_best_audio_type(ws, ch);
  src_video = whep_source_video(ch);
  pname = whep_pick_profile(ws, chuuid, src_audio, src_video, whep_replace_pro(ws, sw), sw,
                            &transcode, &vtc, &bdet, &mode, &vmode);
  tvhinfo(LS_WEBRTC, "whep: session %s: channel '%s': source audio %s video %s, %s, %s, profile '%s' (make before break)",
          ws->ws_id, channel_get_name(ch, channel_blank_name),
          src_audio == SCT_NONE ? "unknown" : streaming_component_type2txt(src_audio),
          src_video == SCT_NONE ? "unknown" : streaming_component_type2txt(src_video),
          mode, vmode, pname);
  /* the timeshift of the client's tune, else the session option (as whep_do_tune()) */
  ts_period = (ws->ws_tune_ts ? ws->ws_tune_ts > 0 : ws->ws_ts_on) ? whep_ts_period() : 0;
  if (whep_sub_create(ws, ch, pname, src_audio, transcode, vtc, bdet, 0, ts_period, &su, &error))
    return -1;
  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_next = su;
  ws->ws_next_since = getmonoclock();
  ws->ws_next_ready = 0;
  ws->ws_next_sw = sw;
  tvh_mutex_unlock(&ws->ws_mutex);
  return 0;
}

/*
 * Housekeeping thread, global_lock held: the one switch of the subscription, for the bandwidth
 * (sw 0) or to video transcoding (sw 1), live TV, timeshift and recordings alike. A bandwidth
 * change which cannot be made now (whep_bwe_away()) is dropped, the controller asks again. The
 * mechanics: a recording restarts at its position, a live subscription is replaced make before
 * break (at live), else the old way.
 */
static void
whep_switch(whep_session_t *ws, int sw)
{
  if (whep_bwe_keep(ws, sw))
    return;
  if (ws->ws_cur && ws->ws_cur->su_rec)
    whep_rec_restart(ws, sw);
  else if (whep_next_start(ws, sw))
    whep_switch_hard(ws, sw);
}

/* housekeeping thread, global_lock held, ws_next is due */
static void
whep_next_finish(whep_session_t *ws)
{
  whep_sub_t *next, *old;
  int ready, sw, away;
  int64_t since;

  tvh_mutex_lock(&ws->ws_mutex);
  next = ws->ws_next;
  ready = ws->ws_next_ready;
  sw = ws->ws_next_sw;
  since = ws->ws_next_since;
  old = ws->ws_cur;
  /* bandwidth: paused or moved away from live since the start, a takeover would resume at live */
  away = !sw && next && old && whep_bwe_away(ws, 0);
  if (away)
    whep_bwe_keep_locked(ws, old);  /* the controller may ask again back at live */
  if (next == NULL || ws->ws_closing || old == NULL || away) {
    tvh_mutex_unlock(&ws->ws_mutex);
    if (away)
      tvhinfo(LS_WEBRTC, "whep: session %s: make before break dropped: paused, seeking or off live",
              ws->ws_id);
    if (next)
      whep_next_drop(ws);
    return;
  }
  ws->ws_next_ready = 0;
  if (ready && !next->su_failed) {      /* a failed one is dropped (or prepared again) below */
    int wake;

    tvhinfo(LS_WEBRTC, "whep: session %s: make before break: profile '%s' takes over after %"PRId64" ms (%u cached pictures)",
            ws->ws_id, next->su_profile, (getmonoclock() - since) / 1000, next->su_gop_n);
    ws->ws_next = NULL;
    next->su_expire = 0;
    next->su_listed = 0;
    ws->ws_mbb = 1;
    wake = whep_activate_locked(ws, next);
    ws->ws_mbb = 0;
    tvh_mutex_unlock(&ws->ws_mutex);
    if (wake)
      whep_wakeup();
    whep_sub_destroy(old);
    return;
  }
  if (!next->su_failed && getmonoclock() - since <= WHEP_NEXT_TIMEOUT) {
    /* its cache was cleared since it was due: it waits for the next keyframe */
    tvh_mutex_unlock(&ws->ws_mutex);
    return;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (next->su_redo) {
    /* B frames found in the passthrough video: the profile is chosen again (now with the transcoder) */
    whep_next_drop(ws);
    whep_switch(ws, sw);
    return;
  }
  tvhinfo(LS_WEBRTC, "whep: session %s: the new subscription did not start (%s): switching the old way",
          ws->ws_id, next->su_failed ? next->su_fail_txt : "no keyframe");
  whep_next_drop(ws);
  if (!whep_bwe_keep(ws, sw))
    whep_switch_hard(ws, sw);
}

/*
 * The channel the session tuned to failed at its start (the access-rights fallback delivers
 * no audio of the offer, see whep_start()): the channel that tune displaced plays on when its
 * zap-back subscription still runs. A tune which displaced none (after a stop) restores
 * nothing. global_lock held.
 */
static void
whep_zap_back(whep_session_t *ws)
{
  whep_sub_t *su, *s;
  int64_t now = getmonoclock();
  int wake;

  tvh_mutex_lock(&ws->ws_mutex);
  su = NULL;
  TAILQ_FOREACH(s, &ws->ws_preps, su_link)      /* the channel the failed tune displaced */
    if (s->su_back && !s->su_listed && s->su_expire > now && !s->su_failed && s->su_ss)
      su = s;
  if (su && ws->ws_cur == NULL && ws->ws_standby == NULL && !ws->ws_closing) {
    TAILQ_REMOVE(&ws->ws_preps, su, su_link);
    su->su_expire = 0;
    ws->ws_activating = su;
  } else {
    su = NULL;
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (su == NULL)
    return;
  tvhinfo(LS_WEBRTC, "whep: session %s: back to channel '%s'", ws->ws_id, su->su_chname);
  whep_tune_set(ws, su->su_explicit ? su->su_want : NULL, whep_prch_timeshift(&su->su_prch) ? 1 : -1);
  subscription_change_weight(su->su_sub, 0);
  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_activating = NULL;
  wake = whep_activate_locked(ws, su);
  tvh_mutex_unlock(&ws->ws_mutex);
  if (wake)
    whep_wakeup();
}

/* housekeeping thread, ws_ctl_busy is set */
static void
whep_ctl_run(whep_session_t *ws)
{
  whep_ctl_msg_t *cm;
  int failed, fail_back, sw, bw, prep_work, nextdue, wake = 0;

  tvh_mutex_lock(&ws->ws_mutex);
  failed = ws->ws_sub_failed;
  fail_back = failed && ws->ws_fail_back;
  ws->ws_fail_back = 0;
  sw = ws->ws_switch_tc;
  ws->ws_switch_tc = 0;
  bw = ws->ws_bwe_req;
  ws->ws_bwe_req = 0;
  prep_work = whep_prep_due(ws, getmonoclock());
  whep_pend_expire(ws, getmonoclock());
  if (ws->ws_activate_req) {
    /* in the same hold: a B picture meanwhile must not make it a failed prepared subscription */
    whep_sub_t *standby = ws->ws_standby;

    ws->ws_standby = NULL;
    ws->ws_activate_req = 0;
    if (standby)
      wake = whep_activate_locked(ws, standby);
  }
  tvh_mutex_unlock(&ws->ws_mutex);
  if (wake)
    whep_wakeup();
  if (prep_work) {
    tvh_mutex_lock(&global_lock);
    whep_prep_trim(ws, getmonoclock());
    tvh_mutex_unlock(&global_lock);
  }
  if ((sw || bw) && !failed) {
    tvh_mutex_lock(&global_lock);
    whep_switch(ws, sw);
    tvh_mutex_unlock(&global_lock);
  }
  tvh_mutex_lock(&ws->ws_mutex);
  nextdue = whep_next_due_locked(ws, getmonoclock());
  tvh_mutex_unlock(&ws->ws_mutex);
  if (nextdue && !failed) {
    tvh_mutex_lock(&global_lock);
    whep_next_finish(ws);
    tvh_mutex_unlock(&global_lock);
  }
  if (failed) {
    tvh_mutex_lock(&global_lock);
    whep_unsubscribe(ws);
    if (fail_back)
      whep_zap_back(ws);
    tvh_mutex_unlock(&global_lock);
  }

  for (;;) {
    tvh_mutex_lock(&ws->ws_mutex);
    cm = ws->ws_closing ? NULL : TAILQ_FIRST(&ws->ws_ctlq);
    if (cm) {
      TAILQ_REMOVE(&ws->ws_ctlq, cm, cm_link);
      ws->ws_ctl_n--;
    }
    tvh_mutex_unlock(&ws->ws_mutex);
    if (cm == NULL)
      break;
    whep_ctl_message(ws, cm->cm_text);
    free(cm->cm_text);
    free(cm);
  }

  /* audio streams: offer to a client which renegotiates */
  whep_reneg_check(ws);
  whep_reneg_offer(ws);

  whep_retune_run(ws);
}

/* POST ---------------------------------------------------------------- */

/* chid == NULL: session without a channel (the client tunes over the DataChannel) */
/* limits ---------------------------------------------------------------- */

/* sessions being set up count against the limits (whep_mutex) */
typedef struct whep_resv {
  TAILQ_ENTRY(whep_resv) wr_link;
  char                  *wr_user;       /* the full name, as ws_username */
} whep_resv_t;

static TAILQ_HEAD(, whep_resv) whep_resvs = TAILQ_HEAD_INITIALIZER(whep_resvs);

/* NULL: a limit is reached (whep_mutex not held) */
static whep_resv_t *
whep_resv_get(const char *user)
{
  whep_session_t *ws;
  whep_resv_t *r;
  unsigned all = 0, mine = 0;

  tvh_mutex_lock(&whep_mutex);
  TAILQ_FOREACH(ws, &whep_sessions, ws_link) {
    all++;
    if (strcmp(ws->ws_username, user) == 0)
      mine++;
  }
  TAILQ_FOREACH(r, &whep_resvs, wr_link) {
    all++;
    if (strcmp(r->wr_user, user) == 0)
      mine++;
  }
  if ((config.webrtc_max_sessions && all >= config.webrtc_max_sessions) ||
      (config.webrtc_max_sessions_per_user && mine >= config.webrtc_max_sessions_per_user)) {
    tvh_mutex_unlock(&whep_mutex);
    return NULL;
  }
  r = tvh_calloc(1, sizeof(*r));
  r->wr_user = tvh_strdup(user);
  TAILQ_INSERT_TAIL(&whep_resvs, r, wr_link);
  tvh_mutex_unlock(&whep_mutex);
  return r;
}

/* whep_mutex held */
static void
whep_resv_release_locked(whep_resv_t *r)
{
  TAILQ_REMOVE(&whep_resvs, r, wr_link);
  free(r->wr_user);
  free(r);
}

static void
whep_resv_release(whep_resv_t *r)
{
  tvh_mutex_lock(&whep_mutex);
  whep_resv_release_locked(r);
  tvh_mutex_unlock(&whep_mutex);
}

#define WHEP_OFFER_MAX 131072         /* largest SDP offer accepted */
#define WHEP_PATCH_MAX 65536          /* largest PATCH body (not used: 405) */

static int
whep_post(http_connection_t *hc, const char *chid_in, whep_rec_t **recp)
{
  whep_rec_t *rec = recp ? *recp : NULL;
  whep_offer_t *offer = NULL;
  whep_choice_t video, audio, mpv, mp2t;
  int src_video = SCT_NONE;
  whep_session_t *ws = NULL;
  whep_resv_t *resv = NULL;
  channel_t *ch = NULL;
  rtcConfiguration cfg;
  char *chid = NULL, *sdp = NULL, chname[256] = "", chuuid[UUID_HEX_SIZE] = "", cname[40];
  char wsid[WHEP_ID_SIZE];
  const char *explicit_pro;
  int rc = HTTP_STATUS_SERVICE, r, gathered, error = 0, i, prepared, dc_offered;
  char alist[96] = "";

  if (hc->hc_cmd != HTTP_CMD_POST)
    return HTTP_STATUS_NOT_ALLOWED;
  if (!whep_content_type_sdp(hc))
    return HTTP_STATUS_UNSUPPORTED;
  if (hc->hc_post_data == NULL || hc->hc_post_len == 0)
    return HTTP_STATUS_BAD_REQUEST;
  if (hc->hc_post_len > WHEP_OFFER_MAX)
    return HTTP_STATUS_ENTITY_OVER;

  /* authorization for the channel (a recording was checked by the caller) */
  if (rec) {
    htsmsg_t *ri = whep_rec_info(rec);

    strlcpy(chname, htsmsg_get_str(ri, "title") ?: "", sizeof(chname));
    htsmsg_destroy(ri);
    src_video = whep_rec_src_video(rec);
  } else if (chid_in) {
    chid = tvh_strdupa(chid_in);
    http_deescape(chid);
    tvh_mutex_lock(&global_lock);
    ch = whep_find_channel(chid);
    if (ch == NULL) {
      tvh_mutex_unlock(&global_lock);
      return HTTP_STATUS_NOT_FOUND;
    }
    if (http_access_verify_channel(hc, ACCESS_STREAMING, ch)) {
      tvh_mutex_unlock(&global_lock);
      return hc->hc_access ? HTTP_STATUS_FORBIDDEN : HTTP_STATUS_UNAUTHORIZED;
    }
    strlcpy(chname, channel_get_name(ch, channel_blank_name), sizeof(chname));
    idnode_uuid_as_str(&ch->ch_id, chuuid);
    src_video = whep_source_video(ch);
    tvh_mutex_unlock(&global_lock);
  } else if (!rec && http_access_verify(hc, ACCESS_STREAMING)) {
    return hc->hc_access ? HTTP_STATUS_FORBIDDEN : HTTP_STATUS_UNAUTHORIZED;
  }
  if (hc->hc_access == NULL)
    return HTTP_STATUS_UNAUTHORIZED;

  /* the offer */
  offer = tvh_malloc(sizeof(*offer));
  if (whep_parse_offer(hc->hc_post_data, offer)) {
    free(offer);
    return HTTP_STATUS_BAD_REQUEST;
  }
  whep_choose(offer, src_video, &video, &audio, &mpv, &mp2t);
  dc_offered = whep_offer_has_dc(offer);
  free(offer);
  for (i = 0; i < WA_NUM; i++)
    if (audio.ac[i].offered)
      snprintf(alist + strlen(alist), sizeof(alist) - strlen(alist), "%s%s(pt %d)",
               alist[0] ? "," : "", whep_akind_name[i], audio.ac[i].pt);
  if (!video.found && !audio.found && !mpv.found) {
    tvhwarn(LS_WEBRTC, "whep: offer from %s has neither H264/H265/MPV video nor supported audio",
            hc->hc_peer_ipstr);
    return HTTP_STATUS_BAD_REQUEST;
  }

  if (!whep_running)
    return HTTP_STATUS_SERVICE;

  /* session limits (503 + Retry-After) */
  resv = whep_resv_get(whep_user(hc));
  if (resv == NULL) {
    tvhwarn(LS_WEBRTC, "whep: session limit reached (user '%s' from %s): 503",
            whep_user(hc), hc->hc_peer_ipstr);
    whep_reply(hc, HTTP_STATUS_SERVICE, NULL, NULL);
    return 0;
  }

  /* the PeerConnection with sendonly tracks matching the offered mids and
   * payload types; libdatachannel keeps tracks that exist already when the
   * remote description is applied */
  ws = whep_session_alloc(whep_user(hc), chname);
  ws->ws_access = access_copy(hc->hc_access);
  if (hc->hc_auth_type == HC_AUTH_TICKET && http_arg_get(&hc->hc_req_args, "ticket"))
    ws->ws_ticket = tvh_strdup(http_arg_get(&hc->hc_req_args, "ticket"));
  ws->ws_peer = tvh_strdup(hc->hc_peer_ipstr);
  ws->ws_ua = tvh_strdup(http_arg_get(&hc->hc_args, "User-Agent") ?: "");
  memcpy(ws->ws_ac, audio.ac, sizeof(ws->ws_ac));
  ws->ws_xkind = whep_xcode_kind(ws);
  {
    const char *a = http_arg_get(&hc->hc_req_args, "h264_idr_rewrite");
    if (a && a[0])
      ws->ws_idr_rewrite = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "test_noeq");
    if (a && a[0])
      ws->ws_noeq = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "test_noahold");
    if (a && a[0])
      ws->ws_noahold = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "lang");
    if (a && a[0])
      strlcpy(ws->ws_alang, a, sizeof(ws->ws_alang));
    a = http_arg_get(&hc->hc_req_args, "playout_max");
    if (a && a[0])
      ws->ws_playout_max = atoi(a);
    a = http_arg_get(&hc->hc_req_args, "test_noanchor");
    if (a && a[0])
      ws->ws_noanchor = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "audio_first");
    if (a && a[0])
      ws->ws_audio_first = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "standby");
    if (a && a[0])
      ws->ws_standby_ok = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "playout_delay");
    if (a && a[0] && atoi(a) == 0)
      video.playout_id = audio.playout_id = 0;
    a = http_arg_get(&hc->hc_req_args, "early_start");
    if (a && a[0])
      ws->ws_early = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "bframes");
    if (a && a[0])
      ws->ws_bframes_ok = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "timeshift");
    if (a && a[0])
      ws->ws_ts_on = atoi(a) != 0;
    a = http_arg_get(&hc->hc_req_args, "h264_drop_b");
    if (a && a[0])
      ws->ws_drop_b = atoi(a) != 0;
    if (rec) {
      ws->ws_early = 0;        /* all audio streams are in the start message */
      ws->ws_ts_on = 1;
    }
  }
  snprintf(cname, sizeof(cname), "tvh-%.8s", ws->ws_id);

  memset(&cfg, 0, sizeof(cfg));
  cfg.disableAutoNegotiation = true;   /* the answer is made below, offers only by whep_reneg_offer() */
  {
    /* STUN/TURN servers of the configuration for the server side (libdatachannel notation) */
    whep_ice_server_t srv[WHEP_ICE_MAX];
    static __thread char ice_buf[WHEP_ICE_MAX][1200];
    const char *ice[WHEP_ICE_MAX];
    int n = whep_ice_current("tvh", srv, WHEP_ICE_MAX), k;

    for (k = 0; k < n; k++) {
      whep_ice_rtc(&srv[k], ice_buf[k], sizeof(ice_buf[k]));
      ice[k] = ice_buf[k];
    }
    cfg.iceServers = n > 0 ? ice : NULL;
    cfg.iceServersCount = n;
    ws->ws_pc = rtcCreatePeerConnection(&cfg);
  }
  if (ws->ws_pc < 0) {
    tvherror(LS_WEBRTC, "whep: rtcCreatePeerConnection failed: %d", ws->ws_pc);
    ws->ws_pc = -1;
    rc = HTTP_STATUS_INTERNAL;
    goto fail;
  }
  rtcSetUserPointer(ws->ws_pc, ws);
  rtcSetStateChangeCallback(ws->ws_pc, whep_cb_state);
  rtcSetGatheringStateChangeCallback(ws->ws_pc, whep_cb_gathering);
  rtcSetDataChannelCallback(ws->ws_pc, whep_cb_datachannel);
  ws->ws_dc_offered = dc_offered;

  if (video.found) {
    ws->ws_have_video_pt = 1;
    ws->ws_vcodec = video.vcodec;
    if (whep_setup_track(ws, &ws->ws_video, &video,
                         video.vcodec == SCT_HEVC ? RTC_CODEC_H265 : RTC_CODEC_H264,
                         video.fmtp[0] ? video.fmtp : NULL, "video", cname)) {
      rc = HTTP_STATUS_INTERNAL;
      goto fail;
    }
  }
  if (mpv.found) {
    ws->ws_have_mpv = 1;
    ws->ws_mpv_pt = mpv.pt;
    if (whep_setup_raw(ws, &ws->ws_vother, &mpv, "MPV", "video-mpv", cname)) {
      rc = HTTP_STATUS_INTERNAL;
      goto fail;
    }
  }
  if (mp2t.found) {
    ws->ws_have_mp2t = 1;
    ws->ws_mp2t_pt = mp2t.pt;
    if (whep_setup_raw(ws, &ws->ws_mp2t, &mp2t, "MP2T", "data-mp2t", cname)) {
      rc = HTTP_STATUS_INTERNAL;
      goto fail;
    }
  }
  if (audio.found) {
    ws->ws_have_audio_pt = 1;
    if (whep_setup_audio(ws, &audio, cname)) {
      rc = HTTP_STATUS_INTERNAL;
      goto fail;
    }
  }

  {
    char *offer = whep_offer_onlink(ws, hc->hc_post_data);
    r = rtcSetRemoteDescription(ws->ws_pc, offer ?: hc->hc_post_data, "offer");
    free(offer);
  }
  if (r < 0) {
    tvhwarn(LS_WEBRTC, "whep: invalid offer from %s (%d)", hc->hc_peer_ipstr, r);
    rc = HTTP_STATUS_BAD_REQUEST;
    goto fail;
  }

  r = rtcSetLocalDescription(ws->ws_pc, "answer");
  if (r < 0) {
    tvherror(LS_WEBRTC, "whep: unable to create the answer (%d)", r);
    rc = HTTP_STATUS_INTERNAL;
    goto fail;
  }

  whep_bwe_mem_load(ws);

  /* the initial subscription (not for POST /whep/session) */
  if (rec) {
    int64_t start_ms = 0;
    const char *a = http_arg_get(&hc->hc_req_args, "start");

    if (a && a[0])
      start_ms = MAX(atoll(a), 0);
    explicit_pro = whep_profile_arg(http_arg_get(&hc->hc_req_args, "profile"));
    tvh_mutex_lock(&global_lock);
    r = whep_do_rec(ws, rec, explicit_pro, 0, start_ms, &error);
    if (r == 0)
      *recp = NULL;                         /* the subscription owns it now */
    tvh_mutex_unlock(&global_lock);
    if (r == -1)
      rc = HTTP_STATUS_FORBIDDEN;
    else if (r == -4)
      rc = HTTP_STATUS_NOT_ACCEPTABLE;
    if (r)
      goto fail;
  } else if (chid_in) {
    explicit_pro = whep_profile_arg(http_arg_get(&hc->hc_req_args, "profile"));
    tvh_mutex_lock(&global_lock);
    ch = channel_find_by_uuid(chuuid);
    if (ch == NULL) {
      rc = HTTP_STATUS_NOT_FOUND;
    } else {
      /* standby: the media is cached until the connection is up */
      r = whep_do_tune(ws, ch, explicit_pro, 0, ws->ws_standby_ok, 0, &prepared, &error);
      if (r == 0)
        whep_tune_set(ws, explicit_pro, 0);
      if (r == -1)
        rc = HTTP_STATUS_FORBIDDEN;
      else if (r == -3)
        tvhwarn(LS_WEBRTC, "whep: subscription for '%s' failed: %s", chname,
                streaming_code2txt(error));
    }
    tvh_mutex_unlock(&global_lock);
    if (ws->ws_standby == NULL && ws->ws_cur == NULL)
      goto fail;
  }

  /* wait for the candidates, there is no trickle ICE */
  gathered = whep_wait_gathering(ws);
  if (!gathered)
    /* the host and STUN candidates found so far usually do, a slow TURN server must not fail it */
    tvhwarn(LS_WEBRTC, "whep: session %s: ICE gathering not complete after %d ms, "
            "answering with the candidates found", ws->ws_id, WHEP_GATHER_TIMEOUT_MS);
  sdp = whep_local_description(ws->ws_pc);
  if (sdp == NULL) {
    tvherror(LS_WEBRTC, "whep: unable to get the local description");
    rc = HTTP_STATUS_INTERNAL;
    goto fail;
  }
  {
    int dropped;
    char *a = whep_ice_answer_onlink(hc->hc_post_data, sdp, hc->hc_peer, &dropped);

    if (a) {
      free(sdp);
      sdp = a;
      tvhinfo(LS_WEBRTC, "whep: session %s: client in a local subnet, %d server host "
              "candidate%s outside of it not announced", ws->ws_id, dropped, dropped == 1 ? "" : "s");
    }
  }

  /* once published, the session may be destroyed at any time */
  strlcpy(wsid, ws->ws_id, sizeof(wsid));

  /* publish the session (unless it died in the meantime) */
  tvh_mutex_lock(&whep_mutex);
  tvh_mutex_lock(&ws->ws_mutex);
  r = ws->ws_closing || whep_exit;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (!r) {
    TAILQ_INSERT_TAIL(&whep_sessions, ws, ws_link);
    ws->ws_in_list = 1;
  }
  whep_resv_release_locked(resv);        /* the session counts by itself now */
  resv = NULL;
  tvh_mutex_unlock(&whep_mutex);
  if (r) {
    rc = HTTP_STATUS_SERVICE;
    goto fail;
  }

  tvhinfo(LS_WEBRTC, "whep: session %s started: user '%s' %s '%s' from %s, "
          "offered video=%s%s%s audio=%s data=%s",
          wsid, whep_user(hc), rec ? "recording" : "channel",
          chid_in || rec ? chname : "(none, tune over DataChannel)",
          hc->hc_peer_ipstr, video.found ? (video.pt264 > 0 && video.pt265 > 0 ? "H264+H265" : (video.vcodec == SCT_HEVC ? "H265" : "H264")) : "no",
          mpv.found ? "+MPV" : "", mp2t.found ? "+MP2T" : "", audio.found ? alist : "no",
          strstr(hc->hc_post_data, "m=application") ? "yes" : "no");

  htsbuf_append_str(&hc->hc_reply, sdp);
  free(sdp);
  {
    whep_ice_server_t srv[WHEP_ICE_MAX];
    char *link = NULL;
    int n = whep_ice_current(wsid, srv, WHEP_ICE_MAX);
    const char *root = tvheadend_webroot ?: "";
    size_t ll = strlen(root) + sizeof("/whep/session/") + strlen(wsid);
    char *location = tvh_malloc(ll);      /* the webroot has no length limit */

    snprintf(location, ll, "%s/whep/session/%s", root, wsid);
    if (n > 0)
      link = whep_ice_link(srv, n);
    whep_reply_link(hc, HTTP_STATUS_CREATED, "application/sdp", location, link);
    free(location);
    free(link);
  }
  return 0;

fail:
  free(sdp);
  if (ws)
    whep_session_destroy(ws);
  if (resv)
    whep_resv_release(resv);
  return rc;
}

static int
whep_channel_post(http_connection_t *hc, const char *remain, void *opaque)
{
  if (hc->hc_cmd != HTTP_CMD_POST)
    return HTTP_STATUS_NOT_ALLOWED;
  if (remain == NULL || remain[0] == '\0')
    return HTTP_STATUS_BAD_REQUEST;
  return whep_post(hc, remain, NULL);
}

/* global_lock held: the files of a recording in their order (several when it was restarted
   without a clone), copied; the count in *n */
static char **
whep_dvr_files(dvr_entry_t *de, int *n)
{
  htsmsg_field_t *f;
  htsmsg_t *m;
  const char *fn;
  char **v;
  int c = 0;

  *n = 0;
  if (de->de_files == NULL)
    return NULL;
  HTSMSG_FOREACH(f, de->de_files)
    if ((m = htsmsg_field_get_map(f)) != NULL && htsmsg_get_str(m, "filename") != NULL)
      c++;
  if (c == 0)
    return NULL;
  v = tvh_calloc(c, sizeof(*v));
  HTSMSG_FOREACH(f, de->de_files)
    if ((m = htsmsg_field_get_map(f)) != NULL && (fn = htsmsg_get_str(m, "filename")) != NULL &&
        *n < c)
      v[(*n)++] = tvh_strdup(fn);
  return v;
}

static void
whep_dvr_files_free(char **v, int n)
{
  int i;

  for (i = 0; i < n; i++)
    free(v[i]);
  free(v);
}

/*
 * POST /whep/recording/<dvr entry id|uuid>: the access is the one of the HTSP
 * file access (or the web interface dvrfile): recorder rights and the
 * recording must be visible to the user (dvr_entry_verify).
 */
static int
whep_recording_post(http_connection_t *hc, const char *remain, void *opaque)
{
  dvr_entry_t *de;
  whep_rec_t *rec;
  const char *err = NULL;
  char *id, **paths, title[256], uuid[UUID_HEX_SIZE];
  int rc, num, npaths;

  if (hc->hc_cmd != HTTP_CMD_POST)
    return HTTP_STATUS_NOT_ALLOWED;
  if (remain == NULL || remain[0] == '\0')
    return HTTP_STATUS_BAD_REQUEST;
  if (hc->hc_access == NULL ||
      access_verify2(hc->hc_access, ACCESS_OR | ACCESS_HTSP_RECORDER | ACCESS_RECORDER))
    return hc->hc_access && hc->hc_access->aa_username && hc->hc_access->aa_username[0] ?
           HTTP_STATUS_FORBIDDEN : HTTP_STATUS_UNAUTHORIZED;
  id = tvh_strdupa(remain);
  http_deescape(id);

  tvh_mutex_lock(&global_lock);
  de = dvr_entry_find_by_uuid(id);
  if (de == NULL && id[0] >= '0' && id[0] <= '9') {
    /* HTSP short id: idnode_get_short_uuid() is a positive 31 bit value */
    char *ep = NULL;
    unsigned long ul;

    errno = 0;
    ul = strtoul(id, &ep, 10);
    if (errno == 0 && ep && *ep == '\0' && ul <= (unsigned long)INT_MAX)
      de = dvr_entry_find_by_id((int)ul);
  }
  if (de == NULL) {
    tvh_mutex_unlock(&global_lock);
    return HTTP_STATUS_NOT_FOUND;
  }
  if (dvr_entry_verify(de, hc->hc_access, 1)) {
    tvh_mutex_unlock(&global_lock);
    return HTTP_STATUS_FORBIDDEN;
  }
  paths = whep_dvr_files(de, &npaths);
  if (paths == NULL) {
    tvh_mutex_unlock(&global_lock);
    return HTTP_STATUS_NOT_FOUND;
  }
  idnode_uuid_as_str(&de->de_id, uuid);
  {
    const char *t = lang_str_get(de->de_title, NULL);

    strlcpy(title, t ?: "", sizeof(title));
  }
  num = idnode_get_short_uuid(&de->de_id);
  tvh_mutex_unlock(&global_lock);

  rec = whep_rec_probe((const char * const *)paths, npaths, uuid, num, title, &err);
  if (rec == NULL)
    tvhwarn(LS_WEBRTC, "whep: recording '%s' (%s, %d file%s): %s", title, paths[npaths - 1],
            npaths, npaths > 1 ? "s" : "", err ?: "unreadable");
  else if (npaths > 1)
    tvhinfo(LS_WEBRTC, "whep: recording '%s': %d files, played as one", title, npaths);
  whep_dvr_files_free(paths, npaths);
  if (rec == NULL)
    return HTTP_STATUS_UNSUPPORTED;
  rc = whep_post(hc, NULL, &rec);
  if (rec)
    whep_rec_destroy(rec);        /* not taken over */
  return rc;
}

static int
whep_session_request(http_connection_t *hc, const char *remain, void *opaque)
{
  whep_session_t *ws;
  char *id;
  int rc = 0;

  if (hc->hc_cmd == HTTP_CMD_POST && (remain == NULL || remain[0] == '\0'))
    return whep_post(hc, NULL, NULL);
  if (hc->hc_cmd == HTTP_CMD_PATCH)       /* trickle ICE is not supported */
    return hc->hc_post_len > WHEP_PATCH_MAX ? HTTP_STATUS_ENTITY_OVER : HTTP_STATUS_NOT_ALLOWED;
  if (hc->hc_cmd != HTTP_CMD_DELETE)
    return HTTP_STATUS_NOT_ALLOWED;
  if (remain == NULL || remain[0] == '\0')
    return HTTP_STATUS_NOT_FOUND;

  id = tvh_strdupa(remain);
  http_deescape(id);

  tvh_mutex_lock(&whep_mutex);
  TAILQ_FOREACH(ws, &whep_sessions, ws_link)
    if (strcmp(ws->ws_id, id) == 0)
      break;
  if (ws == NULL)
    rc = HTTP_STATUS_NOT_FOUND;
  else if (strcmp(ws->ws_username, whep_user(hc)))
    rc = HTTP_STATUS_FORBIDDEN;
  else {
    TAILQ_REMOVE(&whep_sessions, ws, ws_link);
    ws->ws_in_list = 0;
  }
  tvh_mutex_unlock(&whep_mutex);
  if (rc)
    return rc;

  tvhinfo(LS_WEBRTC, "whep: session %s: deleted by %s", ws->ws_id, hc->hc_peer_ipstr);
  whep_session_destroy(ws);
  whep_reply(hc, HTTP_STATUS_OK, NULL, NULL);
  return 0;
}

/* init/done ---------------------------------------------------------- */

void
whep_init(void)
{
  http_path_t *hp;

  tvh_mutex_init(&whep_mutex, NULL);
  tvh_mutex_init(&whep_bwe_mem_lock, NULL);
  tvh_mutex_init(&whep_bcache_mutex, NULL);
  tvh_cond_init(&whep_cond, 1);
  TAILQ_INIT(&whep_sessions);
  whep_exit = 0;
  /* without the housekeeping thread no session is served: POST answers 503 */
  if (tvh_thread_create(&whep_tid, NULL, whep_thread, NULL, "whep"))
    tvherror(LS_WEBRTC, "whep: unable to start the housekeeping thread, WHEP is off");
  else
    whep_running = 1;
#if ENABLE_LIBAV
  whep_create_profiles();
#endif

  hp = http_path_add("/whep/channel", NULL, whep_channel_post, ACCESS_STREAMING);
  hp->hp_flags |= HTTP_PATH_QUERY_ARGS | HTTP_PATH_BEARER;
  hp = http_path_add("/whep/recording", NULL, whep_recording_post,
                     ACCESS_OR | ACCESS_HTSP_RECORDER | ACCESS_RECORDER);
  hp->hp_flags |= HTTP_PATH_QUERY_ARGS | HTTP_PATH_BEARER;
  /* DELETE: the owner of a session; whep_post() asks for the streaming right of a new live session itself */
  hp = http_path_add("/whep/session", NULL, whep_session_request,
                     ACCESS_OR | ACCESS_STREAMING | ACCESS_HTSP_RECORDER | ACCESS_RECORDER);
  hp->hp_flags |= HTTP_PATH_QUERY_ARGS | HTTP_PATH_BEARER;
  whep_player_init();
}

void
whep_done(void)
{
  whep_session_t *ws;

  if (!whep_running)
    return;
  tvh_mutex_lock(&whep_mutex);
  whep_exit = 1;
  tvh_cond_signal(&whep_cond, 1);
  tvh_mutex_unlock(&whep_mutex);
  pthread_join(whep_tid, NULL);

  tvh_mutex_lock(&whep_mutex);
  whep_running = 0;
  while ((ws = TAILQ_FIRST(&whep_sessions)) != NULL) {
    TAILQ_REMOVE(&whep_sessions, ws, ws_link);
    tvh_mutex_unlock(&whep_mutex);
    whep_session_destroy(ws);
    tvh_mutex_lock(&whep_mutex);
  }
  tvh_mutex_unlock(&whep_mutex);
  memset(whep_bwe_mem, 0, sizeof(whep_bwe_mem));
  tvh_mutex_destroy(&whep_bwe_mem_lock);
}
