/*
 *  tvheadend, WHEP: sender side bandwidth estimation
 *
 *  Google Congestion Control as described in draft-ietf-rmcat-gcc (delay
 *  based: inter-group delay variation, trendline filter, adaptive threshold
 *  and AIMD rate control; loss based) fed with the transport-wide congestion
 *  control feedback of draft-holmer-rmcat-transport-wide-cc-extensions-01.
 *  REMB (draft-alvestrand-rmcat-remb-03) is the fallback when the receiver
 *  sends no transport-wide feedback. Bandwidth probing sends clusters of
 *  padding only RTP packets (RFC 3550 5.1) and compares their arrival rate
 *  with their send rate.
 *
 *  This file has no dependencies besides the C library.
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

#ifndef WHEP_BWE_H__
#define WHEP_BWE_H__

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WHEP_BWE_TWCC_URI \
  "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"

#define WHEP_BWE_WIN 20
#define WHEP_BWE_OVER_WIN 60000000    /* us: window of over_bps */

/* send time (microseconds, any monotonic clock) and size of a packet */
typedef int (*whep_bwe_sent_cb)(void *opaque, uint16_t seq, int64_t *send_us, int *size);

typedef struct whep_bwe_group {
  int     valid;
  int64_t first_send, last_send;     /* us */
  int64_t first_arr, last_arr;       /* us */
} whep_bwe_group_t;

typedef struct whep_bwe_probe {
  int      active;
  uint16_t first_seq;
  int      n;                         /* packets */
  int      bytes;
  int      got;
  int64_t  first_arr, last_arr;
  int64_t  first_send, last_send;     /* of the packets received */
  int      lost;
  int64_t  sent_us;
  int64_t  target;                    /* bits per second */
} whep_bwe_probe_t;

/* a decrease by the delay (overuse), for the log of the caller */
typedef struct whep_bwe_dec {
  double   mt, thr;                   /* modified trend (ms) and adaptive threshold */
  double   loss;                      /* loss fraction */
  int64_t  acked, other, sent;        /* bits per second */
  int64_t  bps;                       /* the new delay based estimate */
} whep_bwe_dec_t;

typedef struct whep_bwe {
  int64_t min_bps, max_bps;
  int     have_twcc;                  /* transport-wide feedback received */
  int     have_remb;
  int64_t start_us;                   /* first feedback */
  int64_t last_fb_us;
  /* inter-arrival, trendline, detector */
  whep_bwe_group_t cur, prev;
  double  acc_delay, smoothed;
  int     num_deltas;
  int64_t first_arr_ms;
  double  win_t[WHEP_BWE_WIN], win_v[WHEP_BWE_WIN];
  int     nwin, wpos;
  double  trend, prev_trend;
  double  thr;
  double  mt;                         /* the last modified trend */
  int64_t thr_us;
  double  time_over;
  int     over_count;
  int     hyp;                        /* -1 under, 0 normal, 1 over */
  /* acked bitrate */
  int64_t ack_arr[1024];
  int64_t ack_send[1024];
  int     ack_size[1024];
  int     ack_n, ack_pos;
  int64_t acked_bps;
  int64_t ack_last;                   /* arrival of the newest packet acked */
  int64_t slow_us;                    /* since when (arrival) the packets of the window arrive slower than
                                         they were sent, 0 not */
  int64_t other_bps;                  /* sent without transport-wide sequence numbers (audio), set by the caller */
  int64_t sent_bps;                   /* sent in all (video and audio), set by the caller (for the log) */
  /* rate control */
  int     state;                      /* 0 hold, 1 increase, 2 decrease */
  int64_t delay_bps;
  int64_t link_bps;                   /* capacity seen at the last overuse with congestion, 0 unknown */
  int64_t over_bps;                   /* the same, kept for WHEP_BWE_OVER_WIN from over_us; an overuse */
  int64_t over_us;                    /* at 0.9 x that or more in the window does not restart it */
  int64_t cong_us;                    /* the last overuse with congestion (slow for 300 ms, or loss) */
  int64_t rc_us;
  int64_t dec_us;
  int64_t quiet_us;                   /* a burst of the sender's own: no decrease by the delay until then (set by the caller) */
  int64_t nocong_us;                  /* overuses until then are no congestion (set by the caller: seeks) */
  /* loss */
  int64_t loss_bps;
  int     loss_sent, loss_lost;
  int64_t loss_us, loss_dec_us;
  double  loss_frac;
  /* REMB */
  int64_t remb_bps;
  int64_t remb_us;
  /* probes */
  whep_bwe_probe_t probe[4];
  int64_t next_probe_us;
  int64_t probe_interval_us;
  int     probes, probes_ok;
  int64_t last_probe_bps;
  int     lp_got, lp_lost, lp_n;
  int64_t lp_span;
  /* result */
  int64_t est_bps;
  int     overuses;
  whep_bwe_dec_t last_dec;            /* the last overuse */
  uint16_t last_seq;
  int     last_seq_valid;
} whep_bwe_t;

void    whep_bwe_init(whep_bwe_t *b, int64_t start_bps, int64_t min_bps, int64_t max_bps);

/* RTCP transport-wide feedback (RTPFB FMT 15) of the receiver: len bytes starting at the RTCP header.
 * Returns the number of packets reported, -1 if it is no valid feedback. */
int     whep_bwe_twcc(whep_bwe_t *b, int64_t now_us, const uint8_t *rtcp, size_t len,
                      whep_bwe_sent_cb sent, void *opaque);

/* REMB (bits per second); used when no transport-wide feedback arrives */
void    whep_bwe_remb(whep_bwe_t *b, int64_t now_us, int64_t bps);

/* the estimate (bits per second): minimum of the delay and loss based estimates, or REMB */
int64_t whep_bwe_estimate(const whep_bwe_t *b, int64_t now_us);

/* a probe cluster is due: its target rate in bits per second, 0 if not; the caller sends the
 * padding packets and registers them with whep_bwe_probe_sent() */
int64_t whep_bwe_probe_due(whep_bwe_t *b, int64_t now_us);
void    whep_bwe_probe_sent(whep_bwe_t *b, int64_t now_us, uint16_t first_seq, int n, int bytes,
                            int64_t target_bps);

/* RTCP transport-wide feedback made by a receiver: the receiver keeps the arrival times of the
 * packets which carry the extension and writes a feedback packet for them */
#define WHEP_TWCC_MAX 2048
typedef struct whep_twcc_rx {
  uint32_t ssrc_sender, ssrc_media;
  int      have_base;
  uint16_t base_seq;                  /* first sequence number of the next feedback */
  uint16_t max_seq;
  int      n;                         /* sequence numbers base_seq .. base_seq + n - 1 */
  int64_t  arr[WHEP_TWCC_MAX];        /* arrival us, -1 not (yet) received */
  uint8_t  fb_count;
} whep_twcc_rx_t;

void    whep_twcc_rx_init(whep_twcc_rx_t *r, uint32_t ssrc_sender, uint32_t ssrc_media);
void    whep_twcc_rx_packet(whep_twcc_rx_t *r, uint16_t seq, int64_t arr_us);
/* writes the feedback for the packets received since the last one into out (RTCP header
 * included), returns its length or 0 if there is nothing to report */
size_t  whep_twcc_rx_feedback(whep_twcc_rx_t *r, uint8_t *out, size_t outlen);

/* parse the one byte or two byte header extensions of an RTP packet: value of extension id,
 * returns its length (0 not found) */
int     whep_rtp_ext(const uint8_t *rtp, size_t len, int id, const uint8_t **val);

#ifdef __cplusplus
}
#endif

#endif /* WHEP_BWE_H__ */
