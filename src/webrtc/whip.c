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

/*
 * A publisher (OBS, ffmpeg, a browser, a camera) POSTs an SDP offer to
 * /whip/<name>; the answer is returned with 201 and a Location of
 * /whip/<name>/<id> which takes PATCH (trickle ICE) and DELETE (end).
 * The media is depacketized by libdatachannel and handed to the consumer
 * which is attached to <name> (the IPTV input whip://<name>, see iptv_whip.c).
 *
 * Accepted: H.264 / H.265 video, Opus / PCMU / PCMA audio. The offer is
 * reduced to one codec per media section before libdatachannel sees it, so
 * the answer selects exactly what the consumer can process.
 *
 * Locks: whip_mutex (session and name lists) -> entry em (consumer calls).
 * ws_mutex only protects the state fields and is a leaf. Neither is held
 * while a session is torn down, because that waits for running callbacks.
 */

#include "tvheadend.h"
#include "http.h"
#include "access.h"
#include "tcp.h"
#include "config.h"
#include "webrtc/whip.h"
#include "webrtc/whep_ice.h"
#include <ctype.h>
#include <rtc/rtc.h>

#define WHIP_NAME_MAX         64
#define WHIP_ID_SIZE          33
#define WHIP_GATHER_TIMEOUT   sec2mono(3)
#define WHIP_CONNECT_TIMEOUT  sec2mono(30)
#define WHIP_CLOSE_TIMEOUT    sec2mono(2)
#define WHIP_DISCONNECT_TO    sec2mono(10)
#define WHIP_STALE_TO         sec2mono(15)    /* connected, but no media */
#define WHIP_REPLACE_TO       sec2mono(5)     /* connected, no media: a new POST replaces it */
#define WHIP_PATCH_MAX        65536           /* largest PATCH body (trickle ICE fragments) */
#define WHIP_RETRY_AFTER      5

typedef struct whip_ts {
  int       init;
  int       clock;
  uint32_t  last;
  int64_t   unw, first, off, last_pts;
} whip_ts_t;

typedef struct whip_session whip_session_t;

typedef struct whip_entry {
  TAILQ_ENTRY(whip_entry) we_link;
  char                    we_name[WHIP_NAME_MAX];
  tvh_mutex_t             we_mutex;    /* consumer + session pointer */
  whip_session_t         *we_session;  /* the active publisher */
  const whip_sink_ops_t  *we_ops;
  void                   *we_opaque;
  int                     we_started;
  int                     we_got_key;
  int64_t                 we_pli;
  int                     we_refs;     /* sessions + consumer; the entry is freed at 0 (whip_mutex) */
} whip_entry_t;

struct whip_session {
  TAILQ_ENTRY(whip_session) ws_link;
  char             ws_id[WHIP_ID_SIZE];
  char            *ws_user;
  whip_entry_t    *ws_entry;
  int              ws_pc, ws_vtr, ws_atr;
  int              ws_otr[16], ws_notr;  /* tracks of sections which are not ingested */
  whip_stream_info_t ws_info;
  char             ws_mid0[32];
  char             ws_ufrag[260];    /* ICE username fragment of the offer */
  int64_t          ws_created, ws_t0;

  tvh_mutex_t      ws_mutex;
  tvh_cond_t       ws_cond;
  rtcState         ws_state;
  int              ws_gathered, ws_connected, ws_closing;
  int              ws_negotiating;   /* POST in progress, the watchdog leaves it alone (whip_mutex) */
  int64_t          ws_disconnected;
  int64_t          ws_last_media;
  uint64_t         ws_vframes, ws_aframes, ws_vbytes, ws_abytes;
  whip_ts_t        ws_vts, ws_ats;
};

static TAILQ_HEAD(, whip_entry)   whip_entries  = TAILQ_HEAD_INITIALIZER(whip_entries);
static TAILQ_HEAD(, whip_session) whip_sessions = TAILQ_HEAD_INITIALIZER(whip_sessions);
static tvh_mutex_t whip_mutex;
static tvh_cond_t  whip_cond;
static pthread_t   whip_tid;
static int         whip_running, whip_exit;
static int         whip_handlers;     /* HTTP requests in progress */
static int         whip_has_sink;     /* a consumer can take the media */

/* names ---------------------------------------------------------------- */

static int
whip_name_ok(const char *n)
{
  size_t l = n ? strlen(n) : 0, i;

  if (l == 0 || l >= WHIP_NAME_MAX)
    return 0;
  for (i = 0; i < l; i++)
    if (!isalnum((unsigned char)n[i]) && n[i] != '.' && n[i] != '_' && n[i] != '-')
      return 0;
  return 1;
}

/* whip_mutex held */
static whip_entry_t *
whip_entry_find(const char *name, int create)
{
  whip_entry_t *e;

  TAILQ_FOREACH(e, &whip_entries, we_link)
    if (strcmp(e->we_name, name) == 0)
      return e;
  if (!create)
    return NULL;
  e = tvh_calloc(1, sizeof(*e));
  strlcpy(e->we_name, name, sizeof(e->we_name));
  tvh_mutex_init(&e->we_mutex, NULL);
  TAILQ_INSERT_TAIL(&whip_entries, e, we_link);
  return e;
}

/* frees an entry nobody refers to (whip_mutex held) */
static void
whip_entry_gc(whip_entry_t *e)
{
  if (e->we_refs > 0 || e->we_ops || e->we_session)
    return;
  TAILQ_REMOVE(&whip_entries, e, we_link);
  tvh_mutex_destroy(&e->we_mutex);
  free(e);
}

static unsigned
whip_session_count(void)
{
  whip_session_t *ws;
  unsigned n = 0;

  TAILQ_FOREACH(ws, &whip_sessions, ws_link)
    n++;
  return n;
}

/* timestamps ----------------------------------------------------------- */

/* RTP timestamp to microseconds on the clock of the session */
static int64_t
whip_pts(whip_ts_t *t, uint32_t ts, int64_t arrival)
{
  int64_t rel, cand, pts;

  if (!t->init) {
    t->init = 1;
    t->unw = t->first = ts;
    t->last = ts;
    t->off = INT64_MAX;
  } else {
    t->unw += (int32_t)(ts - t->last);
    t->last = ts;
  }
  rel = (t->unw - t->first) * 1000000LL / t->clock;
  /* the offset of the (late) arrival to the sender clock: the smallest one is the best */
  cand = arrival - rel;
  if (cand < t->off)
    t->off = cand;
  pts = rel + t->off;
  if (pts < t->last_pts)
    pts = t->last_pts;
  t->last_pts = pts;
  return pts;
}

static int
whip_is_key(int vcodec, const uint8_t *d, size_t n)
{
  size_t i;

  for (i = 0; i + 4 < n; i++) {
    if (d[i] || d[i + 1] || d[i + 2] != 1)
      continue;
    if (vcodec == WHIP_V_H264) {
      int t = d[i + 3] & 0x1f;
      if (t == 5)
        return 1;
    } else {
      int t = (d[i + 3] >> 1) & 0x3f;
      if (t >= 16 && t <= 21)
        return 1;
    }
    i += 2;
  }
  return 0;
}

/* whip_mutex held: the publisher (or a POST replacing a stale one) is live, no other may take over */
static int
whip_session_busy(whip_session_t *o)
{
  int busy;

  tvh_mutex_lock(&o->ws_mutex);
  busy = o->ws_negotiating || (!o->ws_closing && !o->ws_disconnected &&
         (o->ws_connected ? getmonoclock() - o->ws_last_media < WHIP_REPLACE_TO
                          : getmonoclock() - o->ws_created < WHIP_CONNECT_TIMEOUT));
  tvh_mutex_unlock(&o->ws_mutex);
  return busy;
}

/* libdatachannel callbacks --------------------------------------------- */

static void
whip_cb_state(int pc, rtcState state, void *ptr)
{
  whip_session_t *ws = ptr;

  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_state = state;
  if (state == RTC_CONNECTED) {
    ws->ws_connected = 1;
    ws->ws_disconnected = 0;
    ws->ws_last_media = getmonoclock();
  } else if (state == RTC_DISCONNECTED) {
    ws->ws_disconnected = getmonoclock();
  } else if (state == RTC_FAILED || state == RTC_CLOSED) {
    ws->ws_closing = 1;
  }
  tvhtrace(LS_WEBRTC, "whip: session %s: state %d", ws->ws_id, state);
  if (state == RTC_CLOSED)      /* whip_session_destroy() waits for it */
    tvh_cond_signal(&ws->ws_cond, 1);
  tvh_mutex_unlock(&ws->ws_mutex);  /* ws is not used after this */
  if (state == RTC_FAILED || state == RTC_CLOSED) {
    tvh_mutex_lock(&whip_mutex);
    tvh_cond_signal(&whip_cond, 1);
    tvh_mutex_unlock(&whip_mutex);
  }
}

static void
whip_cb_gathering(int pc, rtcGatheringState state, void *ptr)
{
  whip_session_t *ws = ptr;

  if (state != RTC_GATHERING_COMPLETE)
    return;
  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_gathered = 1;
  tvh_cond_signal(&ws->ws_cond, 1);
  tvh_mutex_unlock(&ws->ws_mutex);
}

static void
whip_cb_frame(int tr, const char *data, int size, const rtcFrameInfo *fi, void *ptr)
{
  whip_session_t *ws = ptr;
  whip_entry_t *e = ws->ws_entry;
  int video = (tr == ws->ws_vtr), key = 0;
  unsigned pm;
  int64_t now = getmonoclock(), pts;

  if (size <= 0)
    return;
  /* media of a section the offer did not send in (inactive, recvonly): not ingested */
  if (video ? ws->ws_info.vcodec == WHIP_V_NONE : ws->ws_info.acodec == WHIP_A_NONE)
    return;
  tvh_mutex_lock(&ws->ws_mutex);
  ws->ws_last_media = now;
  if (video) {
    ws->ws_vframes++;
    ws->ws_vbytes += size;
  } else {
    ws->ws_aframes++;
    ws->ws_abytes += size;
  }
  pts = whip_pts(video ? &ws->ws_vts : &ws->ws_ats, fi->timestamp, now - ws->ws_t0);
  tvh_mutex_unlock(&ws->ws_mutex);

  tvh_mutex_lock(&e->we_mutex);
  if (e->we_session != ws || e->we_ops == NULL)
    goto out;
  if (!e->we_started) {
    if (e->we_ops->start(e->we_opaque, &ws->ws_info))
      goto out;
    e->we_started = 1;
    e->we_got_key = ws->ws_info.vcodec == WHIP_V_NONE;
  }
  if (video) {
    key = whip_is_key(ws->ws_info.vcodec, (const uint8_t *)data, size);
    if (!e->we_got_key) {
      if (!key) {
        if (now - e->we_pli > sec2mono(1)) {
          e->we_pli = now;
          rtcRequestKeyframe(tr);
        }
        goto out;
      }
      e->we_got_key = 1;
    }
    pm = whip_vparam_types(ws->ws_info.vcodec, (const uint8_t *)data, size);
    if (pm) {
      /* in band (an update may reuse an ID): they replace the known ones of their type, the
         others stay */
      uint8_t ps[WHIP_VPARAM_MAX];
      size_t pl = whip_vparam_merge(ws->ws_info.vcodec, ws->ws_info.vparam, ws->ws_info.vparam_len,
                                    (const uint8_t *)data, size, ps, sizeof(ps));

      memcpy(ws->ws_info.vparam, ps, pl);
      ws->ws_info.vparam_len = pl;
    }
    if (key && ws->ws_info.vparam_len && pm != WHIP_VPARAM_ALL(ws->ws_info.vcodec)) {
      /* parameter sets out of band (RFC 6184 8.4, RFC 7798 7.2.2) or only some in band: the mux
         needs all of them in band, the latest ones (of the SDP or of the stream) go first */
      size_t pl = ws->ws_info.vparam_len;
      uint8_t *au = malloc(pl + size);

      if (au) {
        memcpy(au, ws->ws_info.vparam, pl);
        memcpy(au + pl, data, size);
        e->we_ops->video(e->we_opaque, au, pl + size, pts, key);
        free(au);
        goto out;
      }
    }
    e->we_ops->video(e->we_opaque, (const uint8_t *)data, size, pts, key);
  } else if (e->we_got_key) {
    e->we_ops->audio(e->we_opaque, (const uint8_t *)data, size, pts);
  }
out:
  tvh_mutex_unlock(&e->we_mutex);
}

static void
whip_cb_track(int pc, int tr, void *ptr)
{
  whip_session_t *ws = ptr;
  char desc[2048], mid[64];
  const char *want;
  int video;

  if (rtcGetTrackDescription(tr, desc, sizeof(desc)) < 0)
    return;
  video = strncmp(desc, "m=video", 7) == 0;
  if (!video && strncmp(desc, "m=audio", 7))
    return;
  /* the section whip_sdp_filter() chose (by its MID, the first one of the kind without one) */
  want = video ? ws->ws_info.vmid : ws->ws_info.amid;
  if (want[0] ? (rtcGetTrackMid(tr, mid, sizeof(mid)) < 0 || strcmp(mid, want)) :
                (video ? ws->ws_vtr : ws->ws_atr) > 0) {
    tvhtrace(LS_WEBRTC, "whip: session %s: %s track not ingested", ws->ws_id, video ? "video" : "audio");
    if (ws->ws_notr < (int)ARRAY_SIZE(ws->ws_otr))
      ws->ws_otr[ws->ws_notr++] = tr;     /* answered, deleted with the session */
    return;
  }
  rtcSetUserPointer(tr, ws);
  if (video) {
    ws->ws_vtr = tr;
    if (ws->ws_info.vcodec == WHIP_V_H265)
      rtcSetH265Depacketizer(tr, RTC_NAL_SEPARATOR_LONG_START_SEQUENCE);
    else
      rtcSetH264Depacketizer(tr, RTC_NAL_SEPARATOR_LONG_START_SEQUENCE);
  } else {
    ws->ws_atr = tr;
    switch (ws->ws_info.acodec) {
    case WHIP_A_PCMU: rtcSetPCMUDepacketizer(tr); break;
    case WHIP_A_PCMA: rtcSetPCMADepacketizer(tr); break;
    default:          rtcSetOpusDepacketizer(tr); break;
    }
  }
  rtcChainRtcpReceivingSession(tr);
  rtcSetFrameCallback(tr, whip_cb_frame);
  tvhtrace(LS_WEBRTC, "whip: session %s: %s track", ws->ws_id, video ? "video" : "audio");
}

/* sessions ------------------------------------------------------------- */

/* detaches the session from its name and informs the consumer */
static void
whip_session_unpublish(whip_session_t *ws)
{
  whip_entry_t *e = ws->ws_entry;

  tvh_mutex_lock(&e->we_mutex);
  if (e->we_session == ws) {
    e->we_session = NULL;
    if (e->we_started && e->we_ops)
      e->we_ops->stop(e->we_opaque);
    e->we_started = 0;
  }
  tvh_mutex_unlock(&e->we_mutex);
}

static void
whip_session_destroy(whip_session_t *ws)
{
  whip_entry_t *e = ws->ws_entry;
  char name[WHIP_NAME_MAX] = "";
  int closed = 1;

  if (e)
    strlcpy(name, e->we_name, sizeof(name));
  if (e)
    whip_session_unpublish(ws);
  /*
   * Clearing a callback waits for a call that is running, deleting does
   * not. The closed state is reported through a copy of the callback,
   * so it is awaited instead. No lock is held here, so a running
   * callback can finish.
   */
  if (ws->ws_pc > 0) {
    int64_t until = getmonoclock() + WHIP_CLOSE_TIMEOUT;
    rtcClosePeerConnection(ws->ws_pc);
    tvh_mutex_lock(&ws->ws_mutex);
    while (ws->ws_state != RTC_CLOSED && getmonoclock() < until)
      tvh_cond_timedwait(&ws->ws_cond, &ws->ws_mutex, until);
    closed = ws->ws_state == RTC_CLOSED;
    tvh_mutex_unlock(&ws->ws_mutex);
    rtcSetTrackCallback(ws->ws_pc, NULL);
    rtcSetStateChangeCallback(ws->ws_pc, NULL);
    rtcSetGatheringStateChangeCallback(ws->ws_pc, NULL);
  }
  if (ws->ws_vtr > 0) {
    rtcSetFrameCallback(ws->ws_vtr, NULL);
    rtcDeleteTrack(ws->ws_vtr);
  }
  if (ws->ws_atr > 0) {
    rtcSetFrameCallback(ws->ws_atr, NULL);
    rtcDeleteTrack(ws->ws_atr);
  }
  while (ws->ws_notr > 0)
    rtcDeleteTrack(ws->ws_otr[--ws->ws_notr]);
  if (ws->ws_pc > 0)
    rtcDeletePeerConnection(ws->ws_pc);
  tvhinfo(LS_WEBRTC, "whip: session %s '%s' ended: video %"PRIu64" frames/%"PRIu64" bytes, "
          "audio %"PRIu64" frames/%"PRIu64" bytes", ws->ws_id, name,
          ws->ws_vframes, ws->ws_vbytes, ws->ws_aframes, ws->ws_abytes);
  if (closed) {
    tvh_mutex_destroy(&ws->ws_mutex);
    tvh_cond_destroy(&ws->ws_cond);
    free(ws->ws_user);
    free(ws);
  } else {
    /* the state callback with the closed state may still come: it keeps its memory */
    tvhwarn(LS_WEBRTC, "whip: session %s: not closed in time, its memory is not freed", ws->ws_id);
  }
  if (e) {                  /* the name is free again when nobody uses it */
    tvh_mutex_lock(&whip_mutex);
    e->we_refs--;
    whip_entry_gc(e);
    tvh_mutex_unlock(&whip_mutex);
  }
}

static void *
whip_thread(void *aux)
{
  TAILQ_HEAD(, whip_session) victims = TAILQ_HEAD_INITIALIZER(victims);
  whip_session_t *ws, *next;
  int64_t now;
  int dead;

  tvh_mutex_lock(&whip_mutex);
  while (!whip_exit) {
    tvh_cond_timedwait(&whip_cond, &whip_mutex, getmonoclock() + ms2mono(500));
    if (whip_exit)
      break;
    now = getmonoclock();
    for (ws = TAILQ_FIRST(&whip_sessions); ws; ws = next) {
      next = TAILQ_NEXT(ws, ws_link);
      if (ws->ws_negotiating)
        continue;
      tvh_mutex_lock(&ws->ws_mutex);
      dead = ws->ws_closing;
      if (!dead && ws->ws_disconnected && now - ws->ws_disconnected > WHIP_DISCONNECT_TO) {
        tvhinfo(LS_WEBRTC, "whip: session %s: disconnected for more than 10 s", ws->ws_id);
        dead = 1;
      }
      if (!dead && ws->ws_connected && now - ws->ws_last_media > WHIP_STALE_TO) {
        tvhinfo(LS_WEBRTC, "whip: session %s: no media for more than 15 s", ws->ws_id);
        dead = 1;
      }
      if (!dead && !ws->ws_connected && now - ws->ws_created > WHIP_CONNECT_TIMEOUT) {
        tvhinfo(LS_WEBRTC, "whip: session %s: no connection established", ws->ws_id);
        dead = 1;
      }
      tvh_mutex_unlock(&ws->ws_mutex);
      if (dead) {
        TAILQ_REMOVE(&whip_sessions, ws, ws_link);
        TAILQ_INSERT_TAIL(&victims, ws, ws_link);
      }
    }
    while ((ws = TAILQ_FIRST(&victims)) != NULL) {
      TAILQ_REMOVE(&victims, ws, ws_link);
      tvh_mutex_unlock(&whip_mutex);
      whip_session_destroy(ws);
      tvh_mutex_lock(&whip_mutex);
    }
  }
  tvh_mutex_unlock(&whip_mutex);
  return NULL;
}

/* HTTP ----------------------------------------------------------------- */

static void
whip_reply(http_connection_t *hc, int rc, const char *content, const char *location,
           const char *link, const char *etag)
{
  size_t size = hc->hc_reply.hq_size;
  http_arg_list_t args;

  TAILQ_INIT(&args);
  if (rc == HTTP_STATUS_SERVICE) {
    char ra[16];

    snprintf(ra, sizeof(ra), "%d", WHIP_RETRY_AFTER);
    http_arg_set(&args, "Retry-After", ra);
  }
  if (link && link[0])
    http_arg_set(&args, "Link", link);
  if (etag)
    http_arg_set(&args, "ETag", etag);
  if (config.cors_origin && config.cors_origin[0]) {
    http_arg_set(&args, "Access-Control-Expose-Headers", "Location, Link, ETag");
    http_arg_set(&args, "Access-Control-Allow-Headers", "If-Match");   /* trickle ICE PATCH */
  }
  http_send_begin(hc);
  http_send_header(hc, rc, content, size ? (int64_t)size : INT64_MIN,
                   NULL, location, 0, NULL, NULL, &args);
  http_arg_flush(&args);
  if (!hc->hc_no_output && size)
    tcp_write_queue(hc->hc_fd, &hc->hc_reply);
  http_send_end(hc);
}

int
whip_http_options(http_connection_t *hc)
{
  whep_ice_server_t srv[WHEP_ICE_MAX];
  char *link = NULL;
  int n;

  if (whip_running && !http_access_verify(hc, ACCESS_WHIP_PUBLISH) &&
      hc->hc_auth_type != HC_AUTH_ADDR) {
    n = whep_ice_current("whip", srv, WHEP_ICE_MAX);
    link = n > 0 ? whep_ice_link(srv, n) : NULL;
  }
  whip_reply(hc, HTTP_STATUS_OK, NULL, NULL, link, NULL);
  free(link);
  access_destroy(hc->hc_access);
  hc->hc_access = NULL;
  return 0;
}

/* the verified account: hc_username is the header's claim, also with a ?ticket= or ?auth= */
static const char *
whip_user(http_connection_t *hc)
{
  const char *u = hc->hc_access ? hc->hc_access->aa_username : NULL;
  return u ?: "";
}

/* the strong entity tag of the ICE session (RFC 9725 4.3.2): there is no ICE restart, the ID will do */
static void
whip_etag(const whip_session_t *ws, char *buf, size_t size)
{
  snprintf(buf, size, "\"%s\"", ws->ws_id);
}

/* an If-Match field (RFC 9110 13.1.1) matches etag: "*" or a list with it */
static int
whip_if_match(const char *im, const char *etag)
{
  size_t l = strlen(etag);

  for (im += strspn(im, " \t,"); *im; im += strspn(im, " \t,")) {
    if (*im == '*' || (strncmp(im, etag, l) == 0 && strchr(" \t,", im[l])))
      return 1;
    im += strcspn(im, ",");
  }
  return 0;
}

/*
 * The a=ice-ufrag of an SDP that the ICE transport uses (empty if none), as libdatachannel takes
 * it: that of the first media section, else the session level one, else the first one found.
 */
static void
whip_sdp_ufrag(const char *sdp, char *buf, size_t size)
{
  const char *p, *e;
  size_t n;
  int index = -1;

  buf[0] = '\0';
  for (p = sdp; *p; p = *e ? e + 1 : e) {
    e = p + strcspn(p, "\n");
    if (strncmp(p, "m=", 2) == 0)
      index++;
    else if (strncmp(p, "a=ice-ufrag:", 12) == 0 && (!buf[0] || index == 0)) {
      n = strcspn(p + 12, "\r\n");
      if (n < size) {
        memcpy(buf, p + 12, n);
        buf[n] = '\0';
      }
    }
  }
}

static void
whip_session_free_raw(whip_session_t *ws)
{
  tvh_mutex_destroy(&ws->ws_mutex);
  tvh_cond_destroy(&ws->ws_cond);
  free(ws->ws_user);
  free(ws);
}

static int
whip_post(http_connection_t *hc, const char *name)
{
  whip_session_t *ws = NULL, *old = NULL, *o;
  whip_entry_t *e;
  rtcConfiguration cfg;
  whep_ice_server_t srv[WHEP_ICE_MAX];
  static __thread char ice_buf[WHEP_ICE_MAX][1200];
  const char *ice[WHEP_ICE_MAX], *ct;
  char *sdp = NULL, *answer = NULL, *link = NULL, err[160] = "";
  char *location = NULL, etag[WHIP_ID_SIZE + 2], mid0[32], oldid[sizeof(ws->ws_id)] = "";
  uint8_t id[16];
  int rc = HTTP_STATUS_INTERNAL, r, n, k, size, refuse = 0, admin, gathered;
  unsigned limit;
  int64_t until;

  ct = http_arg_get(&hc->hc_args, "Content-Type");
  if (ct == NULL || strncasecmp(ct, "application/sdp", 15))
    return HTTP_STATUS_UNSUPPORTED;
  if (hc->hc_post_data == NULL || hc->hc_post_len == 0)
    return HTTP_STATUS_BAD_REQUEST;

  ws = tvh_calloc(1, sizeof(*ws));
  sdp = whip_sdp_filter(hc->hc_post_data, &ws->ws_info, mid0, sizeof(mid0), err, sizeof(err));
  if (sdp == NULL) {
    tvhwarn(LS_WEBRTC, "whip: '%s' from %s: %s", name, hc->hc_peer_ipstr,
            err[0] ? err : "invalid offer");
    free(ws);
    return err[0] ? HTTP_STATUS_NOT_ACCEPTABLE : HTTP_STATUS_BAD_REQUEST;
  }
  strlcpy(ws->ws_mid0, mid0, sizeof(ws->ws_mid0));
  whip_sdp_ufrag(sdp, ws->ws_ufrag, sizeof(ws->ws_ufrag));

  uuid_random(id, sizeof(id));
  bin2hex(ws->ws_id, sizeof(ws->ws_id), id, sizeof(id));
  ws->ws_user = tvh_strdup(whip_user(hc));
  ws->ws_pc = ws->ws_vtr = ws->ws_atr = -1;
  ws->ws_created = getmonoclock();
  ws->ws_t0 = ws->ws_created;
  ws->ws_vts.clock = 90000;
  ws->ws_ats.clock = ws->ws_info.arate;
  ws->ws_negotiating = 1;
  tvh_mutex_init(&ws->ws_mutex, NULL);
  tvh_cond_init(&ws->ws_cond, 1);
  admin = !http_access_verify(hc, ACCESS_ADMIN);
  limit = config.webrtc_whip_max_publishers;

  /*
   * One publisher per name. The checks and the registration of the new
   * session are one step under whip_mutex: while it negotiates, it keeps
   * other POSTs for the name off (409), so two cannot both pass the busy
   * check. A stale publisher it replaces stays until the answer is ready.
   */
  tvh_mutex_lock(&whip_mutex);
  e = whip_entry_find(name, 1);
  TAILQ_FOREACH(o, &whip_sessions, ws_link) {
    int busy;

    if (o->ws_entry != e)
      continue;
    busy = whip_session_busy(o);
    if (busy) {                 /* the publisher, or a POST which replaces a stale one */
      refuse = HTTP_STATUS_CONFLICT;
      tvhwarn(LS_WEBRTC, "whip: '%s' from %s: already published (409)", name, hc->hc_peer_ipstr);
      break;
    }
    old = o;
  }
  if (!refuse && old && strcmp(old->ws_user, ws->ws_user) && !admin) {
    /* a stale publisher is only taken over by its own user (or an admin) */
    refuse = HTTP_STATUS_FORBIDDEN;
    tvhwarn(LS_WEBRTC, "whip: '%s' from %s: '%s' may not replace the publisher of '%s' (403)",
            name, hc->hc_peer_ipstr, ws->ws_user, old->ws_user);
  }
  if (!refuse && limit && whip_session_count() - (old ? 1 : 0) >= limit) {
    refuse = HTTP_STATUS_SERVICE;
    tvhwarn(LS_WEBRTC, "whip: '%s' from %s: %u publishers already (503)", name,
            hc->hc_peer_ipstr, limit);
  }
  if (refuse) {
    whip_entry_gc(e);
    tvh_mutex_unlock(&whip_mutex);
    free(sdp);
    whip_session_free_raw(ws);
    if (refuse == HTTP_STATUS_SERVICE) {
      whip_reply(hc, refuse, NULL, NULL, NULL, NULL);
      return 0;
    }
    return refuse;
  }
  if (old)
    strlcpy(oldid, old->ws_id, sizeof(oldid));
  ws->ws_entry = e;
  e->we_refs++;
  TAILQ_INSERT_TAIL(&whip_sessions, ws, ws_link);
  tvh_mutex_unlock(&whip_mutex);

  memset(&cfg, 0, sizeof(cfg));
  cfg.disableAutoNegotiation = true;
  n = whep_ice_current("whip", srv, WHEP_ICE_MAX);
  for (k = 0; k < n; k++) {
    whep_ice_rtc(&srv[k], ice_buf[k], sizeof(ice_buf[k]));
    ice[k] = ice_buf[k];
  }
  cfg.iceServers = n > 0 ? ice : NULL;
  cfg.iceServersCount = n;
  ws->ws_pc = rtcCreatePeerConnection(&cfg);
  if (ws->ws_pc < 0) {
    tvherror(LS_WEBRTC, "whip: rtcCreatePeerConnection failed: %d", ws->ws_pc);
    ws->ws_pc = -1;
    goto fail;
  }
  rtcSetUserPointer(ws->ws_pc, ws);
  rtcSetStateChangeCallback(ws->ws_pc, whip_cb_state);
  rtcSetGatheringStateChangeCallback(ws->ws_pc, whip_cb_gathering);
  rtcSetTrackCallback(ws->ws_pc, whip_cb_track);

  if (rtcSetRemoteDescription(ws->ws_pc, sdp, "offer") < 0) {
    tvhwarn(LS_WEBRTC, "whip: '%s' from %s: the offer was refused", name, hc->hc_peer_ipstr);
    rc = HTTP_STATUS_BAD_REQUEST;
    goto fail;
  }
  if (rtcSetLocalDescription(ws->ws_pc, "answer") < 0) {
    tvherror(LS_WEBRTC, "whip: unable to create the answer");
    goto fail;
  }

  /* the answer carries the candidates (no trickle from our side) */
  until = getmonoclock() + WHIP_GATHER_TIMEOUT;
  tvh_mutex_lock(&ws->ws_mutex);
  while (!ws->ws_gathered && !ws->ws_closing && getmonoclock() < until)
    tvh_cond_timedwait(&ws->ws_cond, &ws->ws_mutex, until);
  gathered = ws->ws_gathered;
  tvh_mutex_unlock(&ws->ws_mutex);
  if (!gathered)
    /* like WHEP: the host and STUN candidates found so far usually do, a slow TURN server must not fail it */
    tvhwarn(LS_WEBRTC, "whip: '%s': ICE gathering not complete after %d ms, answering with the candidates found",
            name, (int)mono2ms(WHIP_GATHER_TIMEOUT));

  size = 16384;
  answer = malloc(size);
  if (answer == NULL)
    goto fail;
  r = rtcGetLocalDescription(ws->ws_pc, answer, size);
  if (r < 0) {
    tvherror(LS_WEBRTC, "whip: no local description");
    goto fail;
  }
  {
    int dropped;
    char *a = whep_ice_answer_onlink(hc->hc_post_data, answer, hc->hc_peer, &dropped);

    if (a) {
      free(answer);
      answer = a;
      tvhinfo(LS_WEBRTC, "whip: session %s: client in a local subnet, %d server host "
              "candidate%s outside of it not announced", ws->ws_id, dropped, dropped == 1 ? "" : "s");
    }
  }

  tvhinfo(LS_WEBRTC, "whip: session %s: '%s' published by '%s' from %s: video %s audio %s",
          ws->ws_id, name, ws->ws_user, hc->hc_peer_ipstr,
          ws->ws_info.vcodec == WHIP_V_H265 ? "H265" : ws->ws_info.vcodec ? "H264" : "no",
          ws->ws_info.acodec == WHIP_A_OPUS ? "Opus" : ws->ws_info.acodec == WHIP_A_PCMU ? "PCMU" :
          ws->ws_info.acodec == WHIP_A_PCMA ? "PCMA" : "no");
  if (ws->ws_info.vparam_len)
    tvhdebug(LS_WEBRTC, "whip: session %s: %zu bytes of video parameter sets from the SDP",
             ws->ws_id, ws->ws_info.vparam_len);

  {
    const char *root = tvheadend_webroot ?: "";
    size_t ll = strlen(root) + sizeof("/whip//") + strlen(name) + strlen(ws->ws_id);

    location = tvh_malloc(ll);          /* the webroot has no length limit */
    snprintf(location, ll, "%s/whip/%s/%s", root, name, ws->ws_id);
  }
  whip_etag(ws, etag, sizeof(etag));
  tvh_mutex_lock(&whip_mutex);
  old = NULL;
  if (oldid[0])                                  /* unless it ended in the meantime */
    TAILQ_FOREACH(old, &whip_sessions, ws_link)
      if (old != ws && old->ws_entry == e && strcmp(old->ws_id, oldid) == 0)
        break;
  if (old && whip_session_busy(old)) {
    /* it resumed while the answer was gathered: it stays, this one is refused */
    tvh_mutex_unlock(&whip_mutex);
    tvhwarn(LS_WEBRTC, "whip: '%s' from %s: the publisher resumed (409)", name, hc->hc_peer_ipstr);
    rc = HTTP_STATUS_CONFLICT;
    goto fail;
  }
  if (old) {
    TAILQ_REMOVE(&whip_sessions, old, ws_link);
    whip_session_unpublish(old);                 /* the consumer sees stop() before start() */
  }
  tvh_mutex_lock(&e->we_mutex);                  /* publish before the client has the answer */
  e->we_session = ws;
  e->we_started = 0;
  tvh_mutex_unlock(&e->we_mutex);
  ws->ws_negotiating = 0;
  tvh_mutex_unlock(&whip_mutex);
  if (old) {
    tvhinfo(LS_WEBRTC, "whip: '%s': session %s replaced by a new publisher", name, old->ws_id);
    whip_session_destroy(old);
  }
  htsbuf_append_str(&hc->hc_reply, answer);
  n = whep_ice_current("whip", srv, WHEP_ICE_MAX);
  link = n > 0 ? whep_ice_link(srv, n) : NULL;
  whip_reply(hc, HTTP_STATUS_CREATED, "application/sdp", location, link, etag);
  free(link);
  free(location);
  free(answer);
  free(sdp);
  return 0;

fail:
  free(location);
  free(answer);
  free(sdp);
  tvh_mutex_lock(&whip_mutex);
  TAILQ_REMOVE(&whip_sessions, ws, ws_link);
  tvh_mutex_unlock(&whip_mutex);
  whip_session_destroy(ws);
  return rc;
}

static int
whip_patch(http_connection_t *hc, whip_session_t *ws)
{
  char *body, *line, *save = NULL;
  const char *mid, *im = http_arg_get(&hc->hc_args, "If-Match");
  char midbuf[40] = "", etag[WHIP_ID_SIZE + 2];
  int ncand = 0, restart = 0;

  whip_etag(ws, etag, sizeof(etag));
  if (im && !whip_if_match(im, etag))
    return HTTP_STATUS_PRECONDITION;
  if (hc->hc_post_data == NULL || hc->hc_post_len == 0)
    return HTTP_STATUS_BAD_REQUEST;
  if (hc->hc_post_len > WHIP_PATCH_MAX)
    return HTTP_STATUS_ENTITY_OVER;
  body = tvh_strndup(hc->hc_post_data, hc->hc_post_len);
  for (line = strtok_r(body, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
    if (strncmp(line, "a=mid:", 6) == 0)
      strlcpy(midbuf, line + 6, sizeof(midbuf));
    else if (strncmp(line, "a=ice-ufrag:", 12) == 0)
      restart |= !ws->ws_ufrag[0] || strcmp(line + 12, ws->ws_ufrag) != 0;
  }
  free(body);
  if (restart)
    return HTTP_STATUS_NOT_IMPLEMENTED;       /* ICE restart is optional in RFC 9725 */
  mid = midbuf[0] ? midbuf : ws->ws_mid0;
  body = tvh_strndup(hc->hc_post_data, hc->hc_post_len);
  save = NULL;
  for (line = strtok_r(body, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
    if (strncmp(line, "a=candidate:", 12) == 0) {
      if (rtcAddRemoteCandidate(ws->ws_pc, line + 2, mid) >= 0)
        ncand++;
    }
  }
  free(body);
  tvhtrace(LS_WEBRTC, "whip: session %s: %d trickled candidates", ws->ws_id, ncand);
  whip_reply(hc, HTTP_STATUS_NO_CONTENT, NULL, NULL, NULL, NULL);
  return 0;
}

static int
whip_request0(http_connection_t *hc, const char *remain)
{
  char *name, *id, *s;
  whip_session_t *ws;
  int rc = 0;

  if (remain == NULL || remain[0] == '\0')
    return HTTP_STATUS_NOT_FOUND;
  name = tvh_strdupa(remain);
  http_deescape(name);
  id = strchr(name, '/');
  if (id)
    *id++ = '\0';
  if (!whip_name_ok(name))
    return HTTP_STATUS_NOT_FOUND;

  if (hc->hc_cmd == HTTP_CMD_POST && (id == NULL || id[0] == '\0'))
    return whip_post(hc, name);

  if (id == NULL || id[0] == '\0' || (s = strchr(id, '/')) != NULL)
    return HTTP_STATUS_NOT_ALLOWED;
  if (hc->hc_cmd != HTTP_CMD_DELETE && hc->hc_cmd != HTTP_CMD_PATCH)
    return HTTP_STATUS_NOT_ALLOWED;

  tvh_mutex_lock(&whip_mutex);
  TAILQ_FOREACH(ws, &whip_sessions, ws_link)
    if (!ws->ws_negotiating && strcmp(ws->ws_id, id) == 0 &&
        strcmp(ws->ws_entry->we_name, name) == 0)
      break;
  if (ws == NULL)
    rc = HTTP_STATUS_NOT_FOUND;
  else if (strcmp(ws->ws_user, whip_user(hc)))
    rc = HTTP_STATUS_FORBIDDEN;
  else if (hc->hc_cmd == HTTP_CMD_DELETE)
    TAILQ_REMOVE(&whip_sessions, ws, ws_link);
  else
    rc = whip_patch(hc, ws);               /* the session cannot go away: whip_mutex is held */
  tvh_mutex_unlock(&whip_mutex);
  if (rc || hc->hc_cmd == HTTP_CMD_PATCH)
    return rc;

  tvhinfo(LS_WEBRTC, "whip: session %s: deleted by %s", ws->ws_id, hc->hc_peer_ipstr);
  whip_session_destroy(ws);
  whip_reply(hc, HTTP_STATUS_OK, NULL, NULL, NULL, NULL);
  return 0;
}

/*
 * A handler may own sessions which are not (or no longer) listed and use
 * their entries: whip_done() waits for all of them before it frees anything.
 */
static int
whip_request(http_connection_t *hc, const char *remain, void *opaque)
{
  int rc;

  /* publishing needs a login or a token: address-only access is not enough */
  if (hc->hc_auth_type == HC_AUTH_ADDR)
    return HTTP_STATUS_UNAUTHORIZED;
  tvh_mutex_lock(&whip_mutex);
  if (whip_exit) {
    tvh_mutex_unlock(&whip_mutex);
    return HTTP_STATUS_SERVICE;
  }
  whip_handlers++;
  tvh_mutex_unlock(&whip_mutex);
  rc = whip_request0(hc, remain);
  tvh_mutex_lock(&whip_mutex);
  if (--whip_handlers == 0)
    tvh_cond_signal(&whip_cond, 1);
  tvh_mutex_unlock(&whip_mutex);
  return rc;
}

/* consumer ------------------------------------------------------------- */

int
whip_sink_attach(const char *name, const whip_sink_ops_t *ops, void *opaque)
{
  whip_entry_t *e;
  whip_session_t *ws;
  int r = 0, tr = -1;

  if (!whip_name_ok(name))
    return WHIP_ATTACH_BADNAME;
  tvh_mutex_lock(&whip_mutex);
  e = whip_entry_find(name, 1);
  tvh_mutex_lock(&e->we_mutex);
  if (e->we_ops)
    r = WHIP_ATTACH_BUSY;
  else {
    e->we_ops = ops;
    e->we_opaque = opaque;
    e->we_refs++;
    e->we_started = 0;
    e->we_got_key = 0;
    ws = e->we_session;
    if (ws)
      tr = ws->ws_vtr;
  }
  tvh_mutex_unlock(&e->we_mutex);
  whip_entry_gc(e);
  tvh_mutex_unlock(&whip_mutex);
  if (tr > 0)
    rtcRequestKeyframe(tr);       /* a publisher is live: start at the next key frame */
  return r;
}

void
whip_sink_detach(const char *name, void *opaque)
{
  whip_entry_t *e;

  tvh_mutex_lock(&whip_mutex);
  e = whip_entry_find(name, 0);
  if (e) {
    tvh_mutex_lock(&e->we_mutex);
    if (e->we_opaque == opaque) {
      if (e->we_started && e->we_ops)
        e->we_ops->stop(e->we_opaque);
      e->we_ops = NULL;
      e->we_opaque = NULL;
      e->we_started = 0;
      e->we_refs--;
      tvh_mutex_unlock(&e->we_mutex);
      whip_entry_gc(e);
    } else
      tvh_mutex_unlock(&e->we_mutex);
  }
  tvh_mutex_unlock(&whip_mutex);
}

/* init/done ------------------------------------------------------------ */

void
whip_sink_available(void)
{
  whip_has_sink = 1;
}

void
whip_init(void)
{
  http_path_t *hp;

  tvh_mutex_init(&whip_mutex, NULL);
  tvh_cond_init(&whip_cond, 1);
  if (!whip_has_sink) {
    tvhinfo(LS_WEBRTC, "whip: ingest disabled (needs IPTV and libavcodec 59 or newer)");
    return;
  }
  whip_exit = 0;
  if (tvh_thread_create(&whip_tid, NULL, whip_thread, NULL, "whip")) {
    tvherror(LS_WEBRTC, "whip: unable to start the housekeeping thread, ingest disabled");
    return;
  }
  whip_running = 1;
  hp = http_path_add("/whip", NULL, whip_request, ACCESS_WHIP_PUBLISH);
  hp->hp_flags |= HTTP_PATH_QUERY_ARGS | HTTP_PATH_BEARER;
}

void
whip_done(void)
{
  whip_session_t *ws;
  whip_entry_t *e;

  if (!whip_running)
    return;
  tvh_mutex_lock(&whip_mutex);
  whip_exit = 1;
  tvh_cond_signal(&whip_cond, 1);
  tvh_mutex_unlock(&whip_mutex);
  pthread_join(whip_tid, NULL);

  tvh_mutex_lock(&whip_mutex);
  whip_running = 0;
  while (whip_handlers > 0)            /* no new ones: whip_exit is set */
    tvh_cond_wait(&whip_cond, &whip_mutex);
  while ((ws = TAILQ_FIRST(&whip_sessions)) != NULL) {
    TAILQ_REMOVE(&whip_sessions, ws, ws_link);
    tvh_mutex_unlock(&whip_mutex);
    whip_session_destroy(ws);
    tvh_mutex_lock(&whip_mutex);
  }
  while ((e = TAILQ_FIRST(&whip_entries)) != NULL) {
    TAILQ_REMOVE(&whip_entries, e, we_link);
    tvh_mutex_destroy(&e->we_mutex);
    free(e);
  }
  tvh_mutex_unlock(&whip_mutex);
}
