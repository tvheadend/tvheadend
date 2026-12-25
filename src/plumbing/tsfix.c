/**
 *  Timestamp fixup
 *  Copyright (C) 2010 Andreas Öman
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
#include "streaming.h"
#include "tsfix.h"
#include "config.h"

#define REF_OK       0
#define REF_ERROR    1
#define REF_DROP     2

LIST_HEAD(tfstream_list, tfstream);

/**
 *
 */
typedef struct tfstream {

  LIST_ENTRY(tfstream) tfs_link;

  int tfs_index;

  streaming_component_type_t tfs_type;
  uint8_t tfs_video;
  uint8_t tfs_audio;
  uint8_t tfs_subtitle;
  uint8_t tfs_ait;
  uint8_t tfs_own_clock;

  int tfs_bad_dts;
  int64_t tfs_local_ref;
  int64_t tfs_local_base;
  int64_t tfs_last_dts_norm;
  int64_t tfs_dts_epoch;

  int64_t tfs_last_dts_in;
  int64_t tfs_disc_last;      /* last corrected input DTS (not reset by error packets) */
  int64_t tfs_last_in_time;   /* mclk() of the last packet with a DTS (due time if late) */
  int64_t tfs_disc_in;        /* last corrected input DTS while dropping the overlap */
  int64_t tfs_disc_adj;       /* timeline correction added to the input timestamps */
  int64_t tfs_last_step;      /* last regular DTS step */
  int64_t tfs_disc_pend;      /* input DTS of a jump not yet confirmed */
  int64_t tfs_disc_pend_el;   /* elapsed time before that packet (90 kHz) */
  int tfs_disc_skip;          /* dropping the overlap after joining a correction */
  int tfs_disc_late;          /* the last packet arrived long after its DTS */
  int tfs_disc_first;         /* joined a correction with its first packet */
  int tfs_disc_gen;           /* generation of the shared correction taken or declined */
  tvhlog_limit_t tfs_disc_log; /* discontinuity log limiter */

  int tfs_seen;

  struct tfstream *tfs_parent;

} tfstream_t;


/**
 *
 */
typedef struct tsfix {
  streaming_target_t tf_input;

  streaming_target_t *tf_output;

  struct tfstream_list tf_streams;
  int tf_hasvideo;
  int tf_wait_for_video;
  int64_t tf_tsref;
  int64_t tf_last_dts_norm;
  int64_t tf_start_time;
  int64_t dts_offset;
  int dts_offset_apply;

  int64_t tf_disc_adj;        /* timeline correction of the latest discontinuity */
  int64_t tf_disc_adj_prev;   /* the correction before it */
  int64_t tf_disc_time;       /* mclk() of the latest discontinuity, 0 = none */
  int tf_disc_gen;            /* generation of tf_disc_adj, 0 = none */

  struct th_pktref_queue tf_ptsq;
  struct th_pktref_queue tf_backlog;

} tsfix_t;


/**
 * Compute the timestamp deltas
 */
static int64_t
tsfix_ts_diff(int64_t ts1, int64_t ts2)
{
  int64_t r;
  ts1 &= PTS_MASK;
  ts2 &= PTS_MASK;

  r = llabs(ts1 - ts2);
  if (r > (PTS_MASK / 2)) {
    /* try to wrap the lowest value */
    if (ts1 < ts2)
      ts1 += PTS_MASK + 1;
    else
      ts2 += PTS_MASK + 1;
    return llabs(ts1 - ts2);
  }
  return r;
}

/**
 * Offset of a timestamp from the 33 bit reference clock, folded into
 * [0, PTS_MASK]. The wrap of the result is compensated by the
 * tfs_dts_epoch handling in normalize_ts().
 */
static int64_t
tsfix_ts_offset(int64_t ref, int64_t ts)
{
  return (ts - ref) & PTS_MASK;
}

/**
 * Fold a difference of two 33 bit timestamps into the shortest step
 * around the cycle, [-(PTS_MASK + 1) / 2, PTS_MASK / 2].
 */
static int64_t
tsfix_ts_fold(int64_t d)
{
  return ((d + PTS_MASK / 2 + 1) & PTS_MASK) - (PTS_MASK / 2 + 1);
}

/**
 * Whether a step from the last normalised DTS of a stream is continuous.
 */
static int
tsfix_ts_step_ok(const tfstream_t *tfs, int64_t step)
{
  const int64_t nlimit =      -1; /* allow negative values - rounding errors? */
  int64_t low          =   90000; /* one second */

  if (tfs->tfs_subtitle || tfs->tfs_ait) {
    /*
     * special conditions for subtitles and the AIT, because they may be
     * broadcasted with large time gaps
     */
    low = PTS_MASK / 2; /* more than 13 hours */
  }

  return step >= nlimit && step <= low;
}

/**
 * Place an offset from the reference clock in the 33 bit cycle nearest
 * the stream's own last DTS when that gives a continuous step. Otherwise
 * use the timeline the stream follows: the session position for streams
 * on the shared reference, the stream it borrows its clock from, or its
 * own last DTS. A stream on its own clock starts at the session position
 * recorded when its reference was chosen.
 */
static int64_t
tsfix_ts_place(const tsfix_t *tf, const tfstream_t *tfs, int64_t dts)
{
  const tfstream_t *parent = tfs->tfs_parent;
  int64_t last = tfs->tfs_last_dts_norm;
  int64_t d = 0;

  if (last != PTS_UNSET) {
    d = last + tsfix_ts_fold(dts + tfs->tfs_dts_epoch - last);
    if (tsfix_ts_step_ok(tfs, d - last))
      return d;
  }
  if (!tfs->tfs_own_clock)
    return tf->tf_last_dts_norm + tsfix_ts_fold(dts - tf->tf_last_dts_norm);
  if (parent && parent->tfs_last_dts_norm != PTS_UNSET)
    return parent->tfs_last_dts_norm +
           tsfix_ts_fold(dts + parent->tfs_dts_epoch - parent->tfs_last_dts_norm);
  if (last != PTS_UNSET)
    return d;
  return tfs->tfs_local_base + tsfix_ts_fold(dts);
}

/**
 *
 */
static void
tsfix_destroy_streams(tsfix_t *tf)
{
  tfstream_t *tfs;
  pktref_clear_queue(&tf->tf_ptsq);
  pktref_clear_queue(&tf->tf_backlog);
  while((tfs = LIST_FIRST(&tf->tf_streams)) != NULL) {
    LIST_REMOVE(tfs, tfs_link);
    free(tfs);
  }
}


static tfstream_t *
tfs_find(tsfix_t *tf, th_pkt_t *pkt)
{
  tfstream_t *tfs;
  LIST_FOREACH(tfs, &tf->tf_streams, tfs_link)
    if(pkt->pkt_componentindex == tfs->tfs_index)
      break;
  return tfs;
}

/**
 *
 */
static tfstream_t *
tsfix_add_stream(tsfix_t *tf, int index, streaming_component_type_t type)
{
  tfstream_t *tfs = tvh_calloc(1, sizeof(tfstream_t));

  tfs->tfs_type = type;
  if (SCT_ISVIDEO(type))
    tfs->tfs_video = 1;
  else if (SCT_ISAUDIO(type))
    tfs->tfs_audio = 1;
  else if (SCT_ISSUBTITLE(type))
    tfs->tfs_subtitle = 1;
  else if (type == SCT_HBBTV)
    tfs->tfs_ait = 1;

  tfs->tfs_index = index;
  tfs->tfs_local_ref = PTS_UNSET;
  tfs->tfs_last_dts_norm = PTS_UNSET;
  tfs->tfs_last_dts_in = PTS_UNSET;
  tfs->tfs_last_in_time = 0;
  tfs->tfs_disc_last = PTS_UNSET;
  tfs->tfs_disc_in = PTS_UNSET;
  tfs->tfs_disc_adj = 0;
  tfs->tfs_last_step = 0;
  tfs->tfs_disc_pend = PTS_UNSET;
  tfs->tfs_disc_pend_el = 0;
  tfs->tfs_disc_skip = 0;
  tfs->tfs_disc_late = 0;
  tfs->tfs_disc_first = 0;
  tfs->tfs_disc_gen = 0;
  tvhlog_limit_reset(&tfs->tfs_disc_log);
  tfs->tfs_dts_epoch = 0;
  tfs->tfs_seen = 0;

  LIST_INSERT_HEAD(&tf->tf_streams, tfs, tfs_link);
  return tfs;
}


/**
 *
 */
static void
tsfix_start(tsfix_t *tf, streaming_start_t *ss)
{
  int i, hasvideo = 0, vwait = 0;
  tfstream_t *tfs;

  for(i = 0; i < ss->ss_num_components; i++) {
    const streaming_start_component_t *ssc = &ss->ss_components[i];
    tfs = tsfix_add_stream(tf, ssc->es_index, ssc->es_type);
    if (tfs->tfs_video) {
      if (ssc->es_width == 0 || ssc->es_height == 0)
        /* only first video stream may be valid */
        vwait = !hasvideo ? 1 : 0;
      hasvideo = 1;
    }
  }

  TAILQ_INIT(&tf->tf_ptsq);
  TAILQ_INIT(&tf->tf_backlog);

  tf->tf_tsref = PTS_UNSET;
  tf->tf_disc_adj = 0;
  tf->tf_disc_adj_prev = 0;
  tf->tf_disc_time = 0;
  tf->tf_disc_gen = 0;
  tf->tf_last_dts_norm = tf->dts_offset_apply ? tf->dts_offset : 0;
  tf->tf_hasvideo = hasvideo;
  tf->tf_wait_for_video = vwait;
}


/**
 *
 */
static void
tsfix_stop(tsfix_t *tf)
{
  tsfix_destroy_streams(tf);
}


/**
 *
 */
static void
tsfix_packet_drop(tfstream_t *tfs, th_pkt_t *pkt, const char *reason)
{
  if (tvhtrace_enabled()) {
    char buf[64];
    snprintf(buf, sizeof(buf), "drop %s", reason);
    pkt_trace(LS_TSFIX, pkt, buf);
  }
  pkt_ref_dec(pkt);
}

/**
 *
 */
static void
normalize_ts(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt, int backlog)
{
  int64_t ref, dts, odts, opts, d;
  int64_t epoch;

  if(tf->tf_tsref == PTS_UNSET) {
    if (backlog) {
      if (pkt->pkt_dts != PTS_UNSET)
        tfs->tfs_seen = 1;
      pktref_enqueue(&tf->tf_backlog, pkt);
    } else
      pkt_ref_dec(pkt);
    return;
  }

  ref = tfs->tfs_local_ref != PTS_UNSET ? tfs->tfs_local_ref : tf->tf_tsref;
  odts = pkt->pkt_dts;
  opts = pkt->pkt_pts;

  if (pkt->pkt_dts == PTS_UNSET) {
    if (pkt->pkt_pts != PTS_UNSET)
      pkt->pkt_dts = pkt->pkt_pts;
    else
      goto deliver;
  }

  pkt->pkt_dts &= PTS_MASK;

  /* Subtract the transport wide start offset */
  if (tf->dts_offset_apply)
    dts = tsfix_ts_offset(ref, pkt->pkt_dts + tf->dts_offset);
  else
    dts = tsfix_ts_offset(ref, pkt->pkt_dts);

  d = tsfix_ts_place(tf, tfs, dts);

  if (tfs->tfs_last_dts_norm == PTS_UNSET) {
    if (d < 0 || pkt->pkt_err) {
      /* Early packet with negative time stamp, drop those */
      tsfix_packet_drop(tfs, pkt, "negative/error");
      return;
    }
  } else {
    if (!tsfix_ts_step_ok(tfs, d - tfs->tfs_last_dts_norm)) {
      if (pkt->pkt_err) {
        tsfix_packet_drop(tfs, pkt, "possible wrong discontinuity");
        return;
      }
      tfs->tfs_bad_dts++;
      if (tfs->tfs_bad_dts < 5) {
        tvhwarn(LS_TSFIX,
                "transport stream %s, DTS discontinuity. "
                "DTS = %" PRId64 ", last = %" PRId64,
                streaming_component_type2txt(tfs->tfs_type),
                d, tfs->tfs_last_dts_norm);
      }
    } else {
      tfs->tfs_bad_dts = 0;
    }
  }

  epoch = d - dts;
  dts = d;

  if(pkt->pkt_pts != PTS_UNSET) {
    /* Compute delta between PTS and DTS (and watch out for 33 bit wrap) */
    d = ((pkt->pkt_pts & PTS_MASK) - pkt->pkt_dts) & PTS_MASK;
    pkt->pkt_pts = dts + d;
  }
  if(pkt->pkt_pcr != PTS_UNSET) {
    /* Compute delta between PCR and DTS (and watch out for 33 bit wrap) */
    d = ((pkt->pkt_pcr & PTS_MASK) - pkt->pkt_dts) & PTS_MASK;
    if (d > PTS_MASK / 2)
      d = -(PTS_MASK - d);
    pkt->pkt_pcr = dts + d;
  }

  pkt->pkt_dts = dts;

  if (pkt->pkt_pts < 0 || pkt->pkt_dts < 0 || pkt->pkt_pcr < 0) {
    tsfix_packet_drop(tfs, pkt, "negative2/error");
    return;
  }

  tfs->tfs_dts_epoch = epoch;
  tfs->tfs_last_dts_norm = dts;
  if (!tfs->tfs_own_clock && (tfs->tfs_video || tfs->tfs_audio))
    tf->tf_last_dts_norm = dts;

deliver:
  if (tvhtrace_enabled()) {
    char _odts[22], _opts[22];
    pkt_trace(LS_TSFIX, pkt,
              "deliver odts %s opts %s ref %"PRId64" epoch %"PRId64,
              pts_to_string(odts, _odts), pts_to_string(opts, _opts),
              ref, tfs->tfs_dts_epoch);
  }

  streaming_message_t *sm = streaming_msg_create_pkt(pkt);
  streaming_target_deliver2(tf->tf_output, sm);
  pkt_ref_dec(pkt);
}

/**
 *
 */
static inline int
txfix_need_to_update_ref(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt)
{
  return tfs->tfs_local_ref == PTS_UNSET &&
         tf->tf_tsref != PTS_UNSET &&
         pkt->pkt_dts != PTS_UNSET;
}

/**
 *
 */
static int
tsfix_update_ref(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt)
{
  tfstream_t *tfs2;
  int64_t diff;
  int64_t now;
  int64_t in;

  if (pkt->pkt_err)
    return REF_ERROR;

  /* Session position and packet DTS on the input clock with the
   * transport wide offset applied, as normalize_ts() sees them */
  now = tf->tf_tsref + tf->tf_last_dts_norm;
  in = pkt->pkt_dts;
  if (tf->dts_offset_apply)
    in += tf->dts_offset;
  in &= PTS_MASK;

  if (tfs->tfs_audio) {
    diff = tsfix_ts_diff(now, in);
    if (diff > 3 * 90000) {
      tvhwarn(LS_TSFIX, "The timediff for %s is big (%"PRId64"), using current dts",
              streaming_component_type2txt(tfs->tfs_type), diff);
      tfs->tfs_local_ref = in;
      tfs->tfs_local_base = tf->tf_last_dts_norm;
      tfs->tfs_own_clock = 1;
    } else {
      tfs->tfs_local_ref = tf->tf_tsref;
    }
  } else if (tfs->tfs_type == SCT_DVBSUB || tfs->tfs_type == SCT_TEXTSUB) {
    /* find first valid audio stream and check the dts timediffs */
    LIST_FOREACH(tfs2, &tf->tf_streams, tfs_link)
      if (tfs2->tfs_audio && tfs2->tfs_last_dts_in != PTS_UNSET) {
        diff = tsfix_ts_diff(tfs2->tfs_last_dts_in, pkt->pkt_dts);
        if (diff > 6 * 90000) {
          tvhwarn(LS_TSFIX, "The timediff for %s is big (%"PRId64"), using audio dts",
                  streaming_component_type2txt(tfs->tfs_type), diff);
          tfs->tfs_parent = tfs2;
          tfs->tfs_local_ref = tfs2->tfs_local_ref;
          tfs->tfs_local_base = tfs2->tfs_local_base;
          tfs->tfs_own_clock = tfs2->tfs_own_clock;
        } else {
          tfs->tfs_local_ref = tf->tf_tsref;
        }
        break;
      }
    if (tfs2 == NULL)
      return REF_DROP;
  } else if (tfs->tfs_type == SCT_TELETEXT) {
    diff = tsfix_ts_diff(now, in);
    if (diff > 2 * 90000) {
      tvhwarn(LS_TSFIX, "The timediff for TELETEXT is big (%"PRId64"), using current dts", diff);
      tfs->tfs_local_ref = in;
      tfs->tfs_local_base = tf->tf_last_dts_norm;
      tfs->tfs_own_clock = 1;
    } else {
      tfs->tfs_local_ref = tf->tf_tsref;
    }
  }
  return REF_OK;
}

/**
 *
 */
static void
tsfix_backlog(tsfix_t *tf)
{
  th_pkt_t *pkt;
  tfstream_t *tfs;
  int r;

  while((pkt = pktref_get_first(&tf->tf_backlog)) != NULL) {
    tfs = tfs_find(tf, pkt);
    if (txfix_need_to_update_ref(tf, tfs, pkt)) {
      r = tsfix_update_ref(tf, tfs, pkt);
      if (r != REF_OK) {
        tsfix_packet_drop(tfs, pkt, r == REF_ERROR ? "bckle" : "bckld");
        continue;
      }
    }
    normalize_ts(tf, tfs, pkt, 0);
  }
}


/**
 *
 */
static int64_t
tsfix_backlog_diff(tsfix_t *tf)
{
  th_pkt_t *pkt;
  th_pktref_t *pr;
  tfstream_t *tfs;
  int64_t res = 0;

  PKTREF_FOREACH(pr, &tf->tf_backlog) {
    pkt = pr->pr_pkt;
    if (pkt->pkt_dts == PTS_UNSET) continue;
    if (pkt->pkt_dts >= tf->tf_tsref) continue;
    if (tf->tf_tsref > (PTS_MASK * 3) / 4 &&
        pkt->pkt_dts < PTS_MASK / 4) continue;
    tfs = tfs_find(tf, pkt);
    if (!tfs->tfs_audio && !tfs->tfs_video) continue;
    res = MAX(tsfix_ts_diff(pkt->pkt_dts, tf->tf_tsref), res);
  }
  return res;
}


/**
 *
 * Recover unset PTS.
 *
 * MPEG2 DTS/PTS example (rpts = result pts):
 * 01: I dts 4922701936 pts 4922712736 rpts 4922712736
 * 02: B dts 4922705536 pts <unset>    rpts 4922705536
 * 03: B dts 4922709136 pts <unset>    rpts 4922709136
 * 04: P dts 4922712736 pts <unset>    rpts 4922723536
 * 05: B dts 4922716336 pts <unset>    rpts 4922716336
 * 06: B dts 4922719936 pts <unset>    rpts 4922719936
 * 07: P dts 4922723536 pts <unset>    rpts 4922734336
 * 08: B dts 4922727136 pts <unset>    rpts 4922727136
 * 09: B dts 4922730736 pts <unset>    rpts 4922730736
 * 10: P dts 4922734336 pts <unset>    rpts 4922745136
 * 11: B dts 4922737936 pts <unset>    rpts 4922737936
 * 12: B dts 4922741536 pts <unset>    rpts 4922741536
 * 13: I dts 4922745136 pts 4922755936 rpts 4922755936
 */
static void
recover_pts(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt)
{
  th_pktref_t *srch;
  int total;

  pktref_enqueue(&tf->tf_ptsq, pkt);
  while((pkt = pktref_get_first(&tf->tf_ptsq)) != NULL) {
    tfs = tfs_find(tf, pkt);

    switch(tfs->tfs_type) {

    case SCT_MPEG2VIDEO:

      switch(pkt->v.pkt_frametype) {
      case PKT_B_FRAME:
        if (pkt->pkt_pts == PTS_UNSET) {
	  /* B-frames have same PTS as DTS, pass them on */
	  tvhtrace(LS_TSFIX, "%-12s PTS b-frame set to %"PRId64" (old %"PRId64")",
		   streaming_component_type2txt(tfs->tfs_type),
		   pkt->pkt_dts, pkt->pkt_pts);
	  pkt->pkt_pts = pkt->pkt_dts;
        }
	break;
      
      case PKT_I_FRAME:
      case PKT_P_FRAME:
        if (pkt->pkt_pts == PTS_UNSET) {
	  /* Presentation occurs at DTS of next I or P frame,
	     try to find it */
          total = 0;
          PKTREF_FOREACH(srch, &tf->tf_ptsq) {
            if (pkt->pkt_componentindex != tfs->tfs_index)
              continue;
            total++;
            if (srch->pr_pkt->v.pkt_frametype <= PKT_P_FRAME &&
                pts_is_greater_or_equal(pkt->pkt_dts, srch->pr_pkt->pkt_dts) > 0 &&
                pts_diff(pkt->pkt_dts, srch->pr_pkt->pkt_dts) < 10 * 90000) {
              tvhtrace(LS_TSFIX, "%-12s PTS *-frame set to %"PRId64" (old %"PRId64"), DTS %"PRId64,
                          streaming_component_type2txt(tfs->tfs_type),
                          srch->pr_pkt->pkt_dts, pkt->pkt_pts, pkt->pkt_dts);
              pkt->pkt_pts = srch->pr_pkt->pkt_dts;
              break;
            }	  
          }
          if (srch == NULL) {
            if (total < 50) {
              /* return packet back to tf_ptsq */
              pktref_insert_head(&tf->tf_ptsq, pkt);
            } else {
              tsfix_packet_drop(tfs, pkt, "mpeg2video overflow");
            }
            return; /* not arrived yet or invalid, wait */
          }
        }
      }
      break;

    default:
      break;
    }

    normalize_ts(tf, tfs, pkt, 1);
  }
}


/**
 * Compute PTS (if not known)
 */
static void
compute_pts(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt)
{
  // If PTS is missing, set it to DTS if not video
  if(pkt->pkt_pts == PTS_UNSET && !tfs->tfs_video) {
    pkt->pkt_pts = pkt->pkt_dts;
    tvhtrace(LS_TSFIX, "%-12s PTS set to %"PRId64,
		streaming_component_type2txt(tfs->tfs_type),
		pkt->pkt_pts);
  }

  /* PTS known and no other packets in queue, deliver at once */
  if(pkt->pkt_pts != PTS_UNSET && TAILQ_FIRST(&tf->tf_ptsq) == NULL)
    normalize_ts(tf, tfs, pkt, 1);
  else
    recover_pts(tf, tfs, pkt);
}


/**
 * Timeline discontinuities (splice points, e.g. at ad breaks): the
 * broadcaster may jump the DTS/PTS/PCR clock of all streams of a service
 * by an arbitrary amount, each stream at its own arrival time.
 *
 * A jump is detected per audio/video stream on the DTS step: backward by
 * more than one second, or forward by more than two seconds beyond the
 * elapsed time. A jump that leaves a stream not corrected yet within two
 * seconds of another audio/video stream is a return to the common
 * timeline (e.g. after a bogus DTS) and stays. The jump counts once the
 * next packet continues it, so a single corrupt DTS does not move the
 * timeline. The first stream that jumps removes the step from its
 * timestamps and publishes the correction; the other streams adopt the
 * same correction when they jump, which keeps their A/V relation.
 */
#define TSFIX_DISC_BACK     90000        /* 1 s */
#define TSFIX_DISC_FWD      (2 * 90000)  /* 2 s */
#define TSFIX_DISC_JOIN     (3 * 90000)  /* accepted gap, when joining */
#define TSFIX_DISC_WINDOW   10000000     /* 10 s (us) */

static int64_t
tsfix_adj(int64_t ts, int64_t adj)
{
  return ts == PTS_UNSET ? PTS_UNSET : ((ts & PTS_MASK) + adj) & PTS_MASK;
}

/* A stream whose DTS lands back next to another audio/video stream has
 * returned to the common timeline (e.g. after a bogus first DTS), it did
 * not make a splice. */
static int
tsfix_disc_resync(tsfix_t *tf, tfstream_t *tfs, int64_t in)
{
  tfstream_t *tfs2;

  if (tfs->tfs_own_clock)
    return 0;
  /* the other stream moved on by its elapsed time (it may be in a gap) */
  LIST_FOREACH(tfs2, &tf->tf_streams, tfs_link)
    if (tfs2 != tfs && (tfs2->tfs_video || tfs2->tfs_audio) &&
        !tfs2->tfs_own_clock && tfs2->tfs_disc_last != PTS_UNSET &&
        llabs(tsfix_ts_fold(in - tfs2->tfs_disc_last -
                            (mclk() - tfs2->tfs_last_in_time) * 9 / 100)) <= TSFIX_DISC_FWD)
      return 1;
  return 0;
}

/* A packet that may still be before the splice (the first one of a stream
 * starting after a correction, a subtitle): the correction adj fits it
 * unless that moves it further than a regular step from the other
 * audio/video streams while it is closer to them with the correction old
 * (the normal A/V lead stays within that). */
static int
tsfix_disc_fits(tsfix_t *tf, tfstream_t *tfs, int64_t dts, int64_t adj, int64_t old)
{
  tfstream_t *tfs2;
  int64_t pos, d_old = INT64_MAX, d_adj = INT64_MAX;

  LIST_FOREACH(tfs2, &tf->tf_streams, tfs_link)
    if (tfs2 != tfs && (tfs2->tfs_video || tfs2->tfs_audio) &&
        !tfs2->tfs_own_clock && tfs2->tfs_disc_last != PTS_UNSET) {
      /* the other stream moved on by its elapsed time */
      pos = tfs2->tfs_disc_last + (mclk() - tfs2->tfs_last_in_time) * 9 / 100;
      d_old = MIN(d_old, llabs(tsfix_ts_fold(tsfix_adj(dts, old) - pos)));
      d_adj = MIN(d_adj, llabs(tsfix_ts_fold(tsfix_adj(dts, adj) - pos)));
    }
  return d_adj < d_old || d_adj <= TSFIX_DISC_FWD;
}

static int
tsfix_disc_jump(int64_t step, int64_t elapsed)
{
  return step < -TSFIX_DISC_BACK ||
         (step > TSFIX_DISC_FWD && step - elapsed > TSFIX_DISC_FWD);
}

/* a source that keeps alternating timelines must not flood the log */
static void
tsfix_disc_log(tfstream_t *tfs, int64_t step, const char *what)
{
  if (tvhlog_limit(&tfs->tfs_disc_log, 10))
    tvhwarn(LS_TSFIX, "%s: timestamp discontinuity, step %"PRId64" ms %s",
            streaming_component_type2txt(tfs->tfs_type), step / 90, what);
  else
    tvhtrace(LS_TSFIX, "%s: timestamp discontinuity, step %"PRId64" ms %s",
             streaming_component_type2txt(tfs->tfs_type), step / 90, what);
}

/* The correction after the step of a stream to the input DTS dts. With
 * commit it is taken over and published, else only returned. */
static int64_t
tsfix_disc_correct(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt, int64_t dts,
                   int64_t step, int64_t elapsed, int shared, int commit)
{
  tfstream_t *tfs2;
  int jump = tsfix_disc_jump(step, elapsed), pub;
  int64_t alt, exp, adj;

  alt = tsfix_ts_fold(tsfix_adj(dts, tf->tf_disc_adj) - tfs->tfs_disc_last);
  /* without a jump of its own only when the shared correction fits the
   * elapsed time better (a packet gap hid the jump) */
  if (shared &&
      (jump || (alt >= 0 && llabs(alt - elapsed) < llabs(step - elapsed))) &&
      alt > -TSFIX_DISC_JOIN && alt - elapsed < TSFIX_DISC_JOIN) {
    /* keep the shared correction, drop the overlap (video up to the next I frame) */
    if (commit) {
      tfs->tfs_disc_skip = alt < 0;
      tfs->tfs_disc_gen = tf->tf_disc_gen;
      tsfix_disc_log(tfs, step, "joined");
    }
    return tf->tf_disc_adj;
  }
  /* no splice: a small step, a first packet before the splice (the step
   * is regular without its correction) or a return to the timeline */
  if (!jump || (tfs->tfs_disc_first &&
                !tsfix_disc_jump(tsfix_ts_fold(step + tfs->tfs_disc_adj), elapsed)) ||
      tsfix_disc_resync(tf, tfs, tsfix_adj(dts, tfs->tfs_disc_adj)))
    return tfs->tfs_disc_adj;
  exp = tfs->tfs_video ? (pkt->pkt_duration >> pkt->v.pkt_field)
                       : pkt->pkt_duration;
  if (exp < 0 || exp > 90000)
    exp = 0;
  if (exp == 0 && tfs->tfs_last_step > 0)
    exp = tfs->tfs_last_step;
  /* a packet gap (longer than a burst) is real time; a delivery stall
   * without loss right at the splice leaves a hole of its length */
  if (elapsed > TSFIX_DISC_FWD)
    exp = MAX(exp, elapsed);
  adj = (tfs->tfs_disc_adj - (step - exp)) & PTS_MASK;
  if (commit) {
    /* a stream on its own clock keeps the correction to itself, so does a
     * stream that did not fit the correction the others share */
    pub = !tfs->tfs_own_clock;
    if (pub && tfs->tfs_disc_adj != tf->tf_disc_adj)
      LIST_FOREACH(tfs2, &tf->tf_streams, tfs_link)
        if (tfs2 != tfs && (tfs2->tfs_video || tfs2->tfs_audio) &&
            !tfs2->tfs_own_clock && tfs2->tfs_disc_adj == tf->tf_disc_adj)
          pub = 0;
    if (pub) {
      tf->tf_disc_adj_prev = tf->tf_disc_adj;
      tf->tf_disc_adj = adj;
      tf->tf_disc_time = mclk();
      tfs->tfs_disc_gen = ++tf->tf_disc_gen;
    }
    tsfix_disc_log(tfs, step, "removed");
  }
  return adj;
}

static int
tsfix_discontinuity(tsfix_t *tf, tfstream_t *tfs, th_pkt_t *pkt)
{
  int64_t now = mclk(), adj = tfs->tfs_disc_adj, in, step = 0, elapsed = 0;
  int shared, ref = 1, back = 0, cont, regular = 0;

  if (!config.tsfix_correct_discontinuities)
    return 0;
  /* an errored packet's DTS is not trusted (tsfix_normalize drops it) */
  if (pkt->pkt_dts == PTS_UNSET || pkt->pkt_err ||
      (!tfs->tfs_video && !tfs->tfs_audio))
    goto apply;

  if (tfs->tfs_disc_last != PTS_UNSET) {
    in = tsfix_adj(pkt->pkt_dts, tfs->tfs_disc_adj);
    step = tsfix_ts_fold(in - (tfs->tfs_disc_skip ? tfs->tfs_disc_in :
                                                    tfs->tfs_disc_last));
    elapsed = (now - tfs->tfs_last_in_time) * 9 / 100; /* us -> 90 kHz */
    if (now - tf->tf_disc_time >= TSFIX_DISC_WINDOW)
      tfs->tfs_disc_first = 0;
    /* a stream on its own clock does not take the shared correction,
     * the others until they take or decline it (also after a long gap) */
    shared = !tfs->tfs_own_clock && tfs->tfs_disc_gen != tf->tf_disc_gen &&
             tfs->tfs_disc_adj != tf->tf_disc_adj;
    /* continues a jump not confirmed yet */
    cont = tfs->tfs_disc_pend != PTS_UNSET &&
           !tsfix_disc_jump(tsfix_ts_fold(pkt->pkt_dts - tfs->tfs_disc_pend), 0);
    /* a step back of more than 1 s (or one that continues a jump), beyond
     * the elapsed time or (with a shared correction) far behind it waits
     * for the next packet: a packet gap can hide the jump of a splice */
    if (step >= -TSFIX_DISC_BACK && step - elapsed <= TSFIX_DISC_BACK &&
        !(shared && step - elapsed < -TSFIX_DISC_BACK) && !(step < 0 && cont)) {
      tfs->tfs_disc_pend = PTS_UNSET;
      regular = 1;
      if (step > 0 && step <= TSFIX_DISC_FWD)
        tfs->tfs_last_step = step;
      /* a small step back (reordered or jittery DTS) passes, the reference
       * stays */
      back = step < 0 && !tfs->tfs_disc_skip;
      /* not taken while the stream had packets: it keeps its timeline */
      if (shared && now - tf->tf_disc_time >= TSFIX_DISC_WINDOW)
        tfs->tfs_disc_gen = tf->tf_disc_gen;
    } else if (!cont) {
      /* not confirmed yet: only this packet gets the correction */
      tfs->tfs_disc_pend = pkt->pkt_dts;
      tfs->tfs_disc_pend_el = elapsed;
      adj = tsfix_disc_correct(tf, tfs, pkt, pkt->pkt_dts, step, elapsed, shared, 0);
      ref = 0;
    } else {
      /* the next packet continues it: correct the step of the first one */
      step += tsfix_ts_fold(tfs->tfs_disc_pend - pkt->pkt_dts);
      adj = tfs->tfs_disc_adj = tsfix_disc_correct(tf, tfs, pkt, tfs->tfs_disc_pend,
                                                   step, tfs->tfs_disc_pend_el,
                                                   shared, 1);
      tfs->tfs_disc_pend = PTS_UNSET;
      tfs->tfs_disc_first = 0;
    }
  } else {
    /* a stream that starts after a correction is on the same timeline
     * (decided again while the first DTS is not confirmed) */
    adj = tfs->tfs_disc_adj = 0;
    tfs->tfs_disc_first = tf->tf_disc_adj != 0 &&
                          tsfix_disc_fits(tf, tfs, pkt->pkt_dts, tf->tf_disc_adj, 0);
    tfs->tfs_disc_gen = tfs->tfs_disc_first ? tf->tf_disc_gen : 0;
    if (tfs->tfs_disc_first)
      adj = tfs->tfs_disc_adj = tf->tf_disc_adj;
    /* a bogus first DTS: it counts once the next packet continues it */
    if (tfs->tfs_disc_pend == PTS_UNSET ||
        tsfix_disc_jump(tsfix_ts_fold(pkt->pkt_dts - tfs->tfs_disc_pend), 0)) {
      tfs->tfs_disc_pend = pkt->pkt_dts;
      ref = 0;
      /* not delivered: the own clock of the stream must not start from it */
      if (tfs->tfs_audio)
        return 1;
    } else {
      tfs->tfs_disc_pend = PTS_UNSET;
    }
  }
  if (ref) {
    /* The video parser delivers the last frame before a data gap only when
     * data resumes. It must not restart the elapsed time, or the next frame
     * looks like a splice (only for a regular step, not a jump). */
    if (regular && elapsed - step > TSFIX_DISC_FWD &&
        (!tfs->tfs_disc_late || step > TSFIX_DISC_FWD)) {
      /* late again after a further gap: it is due its step after the last */
      if (tfs->tfs_disc_late)
        tfs->tfs_last_in_time += step * 100 / 9;
      tfs->tfs_disc_late = 1;
    } else {
      tfs->tfs_disc_late = 0;
      tfs->tfs_last_in_time = now;
    }
  }

apply:
  /* an unconfirmed jump does not step back (e.g. into the overlap) */
  if (!ref && tfs->tfs_disc_last != PTS_UNSET &&
      tsfix_ts_fold(tsfix_adj(pkt->pkt_dts, adj) - tfs->tfs_disc_last) < 0)
    return 1;
  if (tfs->tfs_disc_skip && pkt->pkt_dts != PTS_UNSET) {
    /* an errored or unconfirmed DTS neither ends the overlap nor is
     * measured against */
    if (pkt->pkt_err || !ref)
      return 1;
    tfs->tfs_disc_in = tsfix_adj(pkt->pkt_dts, adj);
    if (tsfix_ts_fold(tfs->tfs_disc_in - tfs->tfs_disc_last) < 0 ||
        (tfs->tfs_video && pkt->v.pkt_frametype != PKT_I_FRAME))
      return 1;
    tfs->tfs_disc_skip = 0;
  }
  /* subtitles, teletext, ... follow the correction of the main streams,
   * the previous one while they are still before the splice (mux skew) */
  if (!tfs->tfs_video && !tfs->tfs_audio &&
      tfs->tfs_disc_adj != tf->tf_disc_adj && pkt->pkt_dts != PTS_UNSET &&
      !pkt->pkt_err) {
    adj = tf->tf_disc_adj;
    if (now - tf->tf_disc_time < TSFIX_DISC_WINDOW &&
        !tsfix_disc_fits(tf, tfs, pkt->pkt_dts, adj, tf->tf_disc_adj_prev))
      adj = tf->tf_disc_adj_prev;
    tfs->tfs_disc_adj = adj;
  }
  if (adj) {
    pkt->pkt_dts = tsfix_adj(pkt->pkt_dts, adj);
    pkt->pkt_pts = tsfix_adj(pkt->pkt_pts, adj);
    pkt->pkt_pcr = tsfix_adj(pkt->pkt_pcr, adj);
  }
  if (ref && !back && pkt->pkt_dts != PTS_UNSET && !pkt->pkt_err)
    tfs->tfs_disc_last = pkt->pkt_dts;
  return 0;
}

/**
 *
 */
static void
tsfix_input_packet(tsfix_t *tf, streaming_message_t *sm)
{
  th_pkt_t *pkt;
  tfstream_t *tfs, *tfs2;
  int64_t diff, diff2, threshold;
  int r;

  pkt = pkt_copy_shallow(sm->sm_data);
  tfs = tfs_find(tf, pkt);
  streaming_msg_free(sm);

  if (tfs == NULL || mclk() < tf->tf_start_time) {
    tsfix_packet_drop(tfs, pkt, "start time");
    return;
  }

  if (tsfix_discontinuity(tf, tfs, pkt)) {
    tsfix_packet_drop(tfs, pkt, "discontinuity overlap");
    return;
  }

  if (tf->tf_tsref == PTS_UNSET && pkt->pkt_dts != PTS_UNSET &&
      ((!tf->tf_hasvideo && tfs->tfs_audio) ||
       (tfs->tfs_video && pkt->v.pkt_frametype == PKT_I_FRAME))) {
    if (pkt->pkt_err) {
      tsfix_packet_drop(tfs, pkt, "ref1");
      return;
    }
    threshold = 22500;
    LIST_FOREACH(tfs2, &tf->tf_streams, tfs_link)
      if (tfs != tfs2 && (tfs2->tfs_audio || tfs2->tfs_video) && !tfs2->tfs_seen) {
        threshold = 90000;
        break;
      }
    tf->tf_tsref = pkt->pkt_dts & PTS_MASK;
    if (pts_is_greater_or_equal(pkt->pkt_pcr, pkt->pkt_dts) > 0)
      tf->tf_tsref = pkt->pkt_pcr & PTS_MASK;
    diff = diff2 = tsfix_backlog_diff(tf);
    if (diff > threshold) {
      if (diff > 160000)
        diff = 160000;
      tf->tf_tsref = (tf->tf_tsref - diff) % PTS_MASK;
      tvhtrace(LS_TSFIX, "reference clock set to %"PRId64" (dts %"PRId64" pcr %"PRId64" backlog %"PRId64")", tf->tf_tsref, pkt->pkt_dts, pkt->pkt_pcr, diff2);
      tsfix_backlog(tf);
    } else {
      tvhtrace(LS_TSFIX, "reference clock set to %"PRId64" (dts %"PRId64" pcr %"PRId64" backlog %"PRId64")", tf->tf_tsref, pkt->pkt_dts, pkt->pkt_pcr, diff2);
    }
  } else if (txfix_need_to_update_ref(tf, tfs, pkt)) {
    r = tsfix_update_ref(tf, tfs, pkt);
    if (r != REF_OK) {
      tsfix_packet_drop(tfs, pkt, r == REF_ERROR ? "refe" : "refd");
      return;
    }
  }

  int pdur = pkt->pkt_duration >> pkt->v.pkt_field;

  if (pkt->pkt_dts == PTS_UNSET) {
    if (tfs->tfs_last_dts_in == PTS_UNSET) {
      if (tfs->tfs_type == SCT_TELETEXT) {
        sm = streaming_msg_create_pkt(pkt);
        streaming_target_deliver2(tf->tf_output, sm);
      }
      pkt_ref_dec(pkt);
      return;
    }

    if (pkt->pkt_payload != NULL || pkt->pkt_pts != PTS_UNSET) {
      pkt->pkt_dts = (tfs->tfs_last_dts_in + pdur) & PTS_MASK;
      tvhtrace(LS_TSFIX, "%-12s DTS set to last %"PRId64" +%d == %"PRId64", PTS = %"PRId64,
		streaming_component_type2txt(tfs->tfs_type),
		tfs->tfs_last_dts_in, pdur, pkt->pkt_dts, pkt->pkt_pts);
    }
  }

  if (tfs->tfs_parent)
    pkt->pkt_dts = pkt->pkt_pts = tfs->tfs_parent->tfs_last_dts_in;

  tfs->tfs_last_dts_in = pkt->pkt_dts;

  compute_pts(tf, tfs, pkt);
}


/**
 *
 */
static void
tsfix_input(void *opaque, streaming_message_t *sm)
{
  tsfix_t *tf = opaque;

  switch(sm->sm_type) {
  case SMT_PACKET:
    if (tf->tf_wait_for_video) {
      streaming_msg_free(sm);
      return;
    }
    tsfix_input_packet(tf, sm);
    return;
  case SMT_START:
    tsfix_stop(tf);
    tsfix_start(tf, sm->sm_data);
    if (tf->tf_wait_for_video) {
      streaming_msg_free(sm);
      return;
    }
    break;
  case SMT_STOP:
    tsfix_stop(tf);
    break;
  case SMT_TIMESHIFT_STATUS:
    if(tf->dts_offset == PTS_UNSET) {
      timeshift_status_t *status;
      status = sm->sm_data;
      tf->dts_offset = status->shift;
    }
    streaming_msg_free(sm);
    return;
  case SMT_SKIP:
    if(tf->dts_offset != PTS_UNSET && !tf->dts_offset_apply) {
      tf->dts_offset_apply = 1;
      /* Move the session position to the offset domain that later
       * packets are normalised in */
      tf->tf_last_dts_norm += tf->dts_offset;
    }
    break;
  case SMT_GRACE:
  case SMT_EXIT:
  case SMT_SERVICE_STATUS:
  case SMT_SIGNAL_STATUS:
  case SMT_DESCRAMBLE_INFO:
  case SMT_NOSTART:
  case SMT_NOSTART_WARN:
  case SMT_MPEGTS:
  case SMT_SPEED:
    break;
  }

  streaming_target_deliver2(tf->tf_output, sm);
}

static htsmsg_t *
tsfix_input_info(void *opaque, htsmsg_t *list)
{
  tsfix_t *tf = opaque;
  streaming_target_t *st = tf->tf_output;
  htsmsg_add_str(list, NULL, "tsfix input");
  return st->st_ops.st_info(st->st_opaque, list);
}

static streaming_ops_t tsfix_input_ops = {
  .st_cb   = tsfix_input,
  .st_info = tsfix_input_info
};


/**
 *
 */
streaming_target_t *
tsfix_create(streaming_target_t *output)
{
  tsfix_t *tf = tvh_calloc(1, sizeof(tsfix_t));

  TAILQ_INIT(&tf->tf_ptsq);

  tf->tf_output = output;
  tf->tf_start_time = mclk();
  tf->dts_offset = PTS_UNSET;
  streaming_target_init(&tf->tf_input, &tsfix_input_ops, tf, 0);
  return &tf->tf_input;
}

/**
 *
 */
void
tsfix_destroy(streaming_target_t *pad)
{
  tsfix_t *tf = (tsfix_t *)pad;

  tsfix_destroy_streams(tf);
  free(tf);
}
