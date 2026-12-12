/*
 *  tvheadend, WHEP: sender side bandwidth estimation (see whep_bwe.h)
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

#include "whep_bwe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BWE_BURST_US        5000
#define BWE_GROUP_MAX_US    100000
#define BWE_K_UP            0.0087
#define BWE_K_DOWN          0.039
#define BWE_GAIN            4.0
#define BWE_BETA            0.85
#define BWE_ACK_WIN_US      500000
#define BWE_MAXPKT          WHEP_TWCC_MAX

static inline int64_t i64max(int64_t a, int64_t b) { return a > b ? a : b; }
static inline int64_t i64min(int64_t a, int64_t b) { return a < b ? a : b; }

void
whep_bwe_init(whep_bwe_t *b, int64_t start_bps, int64_t min_bps, int64_t max_bps)
{
  memset(b, 0, sizeof(*b));
  b->min_bps = min_bps;
  b->max_bps = max_bps;
  b->delay_bps = i64max(min_bps, i64min(start_bps, max_bps));
  b->loss_bps = max_bps;
  b->thr = 12.5;
  b->time_over = -1;
  b->first_arr_ms = -1;
  b->state = 1;
  b->probe_interval_us = 1000000;
  b->est_bps = b->delay_bps;
}

/* ---- parsing -------------------------------------------------------- */

static inline unsigned be16(const uint8_t *p) { return (p[0] << 8) | p[1]; }

typedef struct {
  uint16_t seq;
  int      size;
  int64_t  send_us, arr_us;     /* arr_us < 0: not received */
  int      probe;
} bwe_pkt_t;

static int
bwe_cmp_arr(const void *a, const void *b)
{
  const bwe_pkt_t *x = *(bwe_pkt_t *const *)a, *y = *(bwe_pkt_t *const *)b;

  if (x->arr_us != y->arr_us)
    return x->arr_us < y->arr_us ? -1 : 1;
  return (int)x->seq - (int)y->seq;
}

/* ---- delay based -------------------------------------------------------- */

static double
bwe_slope(const whep_bwe_t *b)
{
  double xm = 0, ym = 0, num = 0, den = 0;
  int i;

  for (i = 0; i < b->nwin; i++) {
    xm += b->win_t[i];
    ym += b->win_v[i];
  }
  xm /= b->nwin;
  ym /= b->nwin;
  for (i = 0; i < b->nwin; i++) {
    num += (b->win_t[i] - xm) * (b->win_v[i] - ym);
    den += (b->win_t[i] - xm) * (b->win_t[i] - xm);
  }
  return den > 0 ? num / den : 0;
}

static void
bwe_detect(whep_bwe_t *b, double send_delta_ms, int64_t arr_us)
{
  double mt, ts = send_delta_ms, k;
  int64_t dt;

  if (b->num_deltas < 2) {
    b->hyp = 0;
    return;
  }
  mt = b->mt = (b->num_deltas < 60 ? b->num_deltas : 60) * b->trend * BWE_GAIN;
  if (mt > b->thr) {
    if (b->time_over < 0)
      b->time_over = ts / 2;
    else
      b->time_over += ts;
    b->over_count++;
    if (b->time_over > 10 && b->over_count > 1 && b->trend >= b->prev_trend) {
      b->time_over = 0;
      b->over_count = 0;
      b->hyp = 1;
    }
  } else if (mt < -b->thr) {
    b->time_over = -1;
    b->over_count = 0;
    b->hyp = -1;
  } else {
    b->time_over = -1;
    b->over_count = 0;
    b->hyp = 0;
  }
  b->prev_trend = b->trend;
  /* adaptive threshold */
  if (b->thr_us == 0)
    b->thr_us = arr_us;
  if (fabs(mt) <= b->thr + 15) {
    k = fabs(mt) < b->thr ? BWE_K_DOWN : BWE_K_UP;
    dt = i64min(arr_us - b->thr_us, 100000);
    if (dt < 0)
      dt = 0;
    b->thr += k * (fabs(mt) - b->thr) * (dt / 1000.0);
    if (b->thr < 6)
      b->thr = 6;
    else if (b->thr > 600)
      b->thr = 600;
  }
  b->thr_us = arr_us;
}

static void
bwe_group_done(whep_bwe_t *b)
{
  double send_d, arr_d, delay_d;
  int64_t arr_ms;

  if (b->prev.valid && b->cur.valid) {
    send_d = (b->cur.last_send - b->prev.last_send) / 1000.0;
    arr_d  = (b->cur.last_arr - b->prev.last_arr) / 1000.0;
    if (arr_d >= 0 && send_d >= 0) {
      delay_d = arr_d - send_d;
      arr_ms = b->cur.last_arr / 1000;
      if (b->num_deltas < 1000)
        b->num_deltas++;
      if (b->first_arr_ms < 0)
        b->first_arr_ms = arr_ms;
      b->acc_delay += delay_d;
      b->smoothed = 0.9 * b->smoothed + 0.1 * b->acc_delay;
      if (b->nwin == WHEP_BWE_WIN) {
        b->win_t[b->wpos] = (double)(arr_ms - b->first_arr_ms);
        b->win_v[b->wpos] = b->smoothed;
        b->wpos = (b->wpos + 1) % WHEP_BWE_WIN;
      } else {
        b->win_t[b->nwin] = (double)(arr_ms - b->first_arr_ms);
        b->win_v[b->nwin] = b->smoothed;
        b->nwin++;
      }
      if (b->nwin == WHEP_BWE_WIN)
        b->trend = bwe_slope(b);
      bwe_detect(b, send_d, b->cur.last_arr);
    }
  }
  b->prev = b->cur;
}

static void
bwe_arrival(whep_bwe_t *b, const bwe_pkt_t *p)
{
  whep_bwe_group_t *c = &b->cur;
  int newgrp;

  if (!c->valid) {
    newgrp = 1;
  } else if (p->send_us - c->first_send < BWE_BURST_US && p->send_us >= c->first_send) {
    newgrp = 0;
  } else {
    int64_t arr_d = p->arr_us - c->last_arr, send_d = p->send_us - c->last_send;
    /* a burst on the network: arrives compressed */
    if (send_d >= 0 && arr_d - send_d < 0 && arr_d <= BWE_BURST_US &&
        p->arr_us - c->first_arr < BWE_GROUP_MAX_US)
      newgrp = 0;
    else
      newgrp = 1;
  }
  if (newgrp) {
    if (c->valid)
      bwe_group_done(b);
    c->valid = 1;
    c->first_send = c->last_send = p->send_us;
    c->first_arr = c->last_arr = p->arr_us;
  } else {
    if (p->send_us > c->last_send)
      c->last_send = p->send_us;
    if (p->arr_us > c->last_arr)
      c->last_arr = p->arr_us;
  }
}

/* ---- acknowledged bitrate ------------------------------------------------- */

static void
bwe_ack_add(whep_bwe_t *b, int64_t arr_us, int64_t send_us, int size)
{
  b->ack_arr[b->ack_pos] = arr_us;
  b->ack_send[b->ack_pos] = send_us;
  b->ack_size[b->ack_pos] = size;
  b->ack_pos = (b->ack_pos + 1) & 1023;
  if (b->ack_n < 1024)
    b->ack_n++;
}

static void
bwe_ack_update(whep_bwe_t *b, int64_t last_arr)
{
  int64_t bytes = 0, first = last_arr, s0 = INT64_MAX, s1 = INT64_MIN;
  int i, n = 0;

  for (i = 0; i < b->ack_n; i++) {
    int k = (b->ack_pos - 1 - i) & 1023;

    if (last_arr - b->ack_arr[k] > BWE_ACK_WIN_US)
      break;
    bytes += b->ack_size[k];
    first = b->ack_arr[k];
    s0 = i64min(s0, b->ack_send[k]);
    s1 = i64max(s1, b->ack_send[k]);
    n++;
  }
  b->ack_last = last_arr;
  if (n < 5) {
    b->slow_us = 0;
    return;
  }
  /* a queue grows on the path: the packets arrive over a longer time than they were sent in
     (5 ms for the resolution of the feedback) */
  if (last_arr - first <= (s1 - s0) * 11 / 10 + 5000)
    b->slow_us = 0;
  else if (!b->slow_us)
    b->slow_us = last_arr;
  {
    int64_t span = last_arr - first;
    /* the window is not full yet: the span of the packets, at least 150 ms */
    if (i == b->ack_n && span < BWE_ACK_WIN_US)
      span = i64max(span, 150000);
    else
      span = BWE_ACK_WIN_US;
    b->acked_bps = bytes * 8 * 1000000 / span;
  }
}

/* what the path carries: the acknowledged bitrate and what is sent without feedback (0 unknown);
   the latter is only counted as sent, it gets through like the packets with feedback (their loss) */
static int64_t
bwe_acked(const whep_bwe_t *b)
{
  return b->acked_bps > 0 ? b->acked_bps + (int64_t)(b->other_bps * (1.0 - b->loss_frac)) : 0;
}

/* ---- AIMD rate control ---------------------------------------------------- */

static void
bwe_rate_update(whep_bwe_t *b, int64_t now_us)
{
  double dt = b->rc_us ? (now_us - b->rc_us) / 1e6 : 0.1;
  int64_t old = b->delay_bps, acked = bwe_acked(b), lim;

  b->rc_us = now_us;
  if (dt > 1)
    dt = 1;
  if (b->hyp > 0) {
    if (now_us - b->dec_us > 200000 && now_us >= b->quiet_us) {
      int64_t nb = acked > 0 ? (int64_t)(BWE_BETA * acked) : (int64_t)(BWE_BETA * b->delay_bps);
      /* an overuse while the path carried what was sent (no queue over the acked window for
         300 ms, a single burst is not one; no loss), e.g. from jitter, says nothing about its
         capacity: only the estimate goes down */
      int cong = acked > 0 && now_us >= b->nocong_us &&
                 ((b->slow_us && b->ack_last - b->slow_us >= 300000) || b->loss_frac > 0.02);

      if (nb < b->delay_bps)
        b->delay_bps = nb;
      if (cong) {
        b->link_bps = acked;
        b->cong_us = now_us;
        if (!b->over_us || now_us - b->over_us >= WHEP_BWE_OVER_WIN || acked < b->over_bps * 9 / 10) {
          b->over_bps = acked;
          b->over_us = now_us;
        }
      }
      b->dec_us = now_us;
      b->overuses++;
      b->last_dec.mt = b->mt;
      b->last_dec.thr = b->thr;
      b->last_dec.loss = b->loss_frac;
      b->last_dec.acked = b->acked_bps;
      b->last_dec.other = b->other_bps;
      b->last_dec.sent = b->sent_bps;
      b->last_dec.bps = b->delay_bps;
    }
    b->state = 0;
  } else if (b->hyp < 0) {
    b->state = 0;
  } else {
    if (b->state == 0 && now_us - b->dec_us > 200000)
      b->state = 1;
    if (b->state == 1) {
      if (b->link_bps > 0 && acked > b->link_bps * 3 / 2)
        b->link_bps = 0;               /* more than the capacity we knew: forget it */
      if (b->link_bps > 0 && b->delay_bps < b->link_bps * 12 / 10) {
        double add = fmax(50000.0, 0.03 * b->delay_bps) * dt;

        b->delay_bps += (int64_t)add;
      } else {
        b->delay_bps = (int64_t)(b->delay_bps * pow(1.08, dt));
      }
      /* the sender can only be this far ahead of what it sends */
      if (acked > 0) {
        lim = acked * 3 / 2 + 10000;
        if (b->delay_bps > lim)
          b->delay_bps = i64max(old, lim);
      }
    }
  }
  if (b->delay_bps > b->max_bps)
    b->delay_bps = b->max_bps;
  if (b->delay_bps < b->min_bps)
    b->delay_bps = b->min_bps;
}

/* ---- loss based ------------------------------------------------------------ */

static void
bwe_loss_update(whep_bwe_t *b, int64_t now_us)
{
  int64_t acked = bwe_acked(b);

  if (b->loss_sent < 20 || now_us - b->loss_us < 250000)
    return;
  b->loss_frac = (double)b->loss_lost / b->loss_sent;
  if (b->loss_frac < 0.02) {
    int64_t up = (int64_t)(b->loss_bps * 1.05) + 1000;

    /* what gets through is no reason for a lower estimate: follow it quickly */
    if (acked * 12 / 10 > up)
      up = acked * 12 / 10;
    b->loss_bps = i64min(up, b->max_bps);
  } else if (b->loss_frac > 0.10 && now_us - b->loss_dec_us > 300000) {
    int64_t base = i64min(b->loss_bps, i64min(b->delay_bps, b->est_bps));

    int64_t nb = (int64_t)(base * (1.0 - 0.5 * b->loss_frac));

    /* the receiver gets that much: do not go below */
    if (nb < acked * 8 / 10)
      nb = acked * 8 / 10;
    b->loss_bps = i64max(nb, b->min_bps);
    b->loss_dec_us = now_us;
  }
  b->loss_sent = b->loss_lost = 0;
  b->loss_us = now_us;
}

/* ---- probes -------------------------------------------------------------------- */

void
whep_bwe_probe_sent(whep_bwe_t *b, int64_t now_us, uint16_t first_seq, int n, int bytes,
                    int64_t target_bps)
{
  whep_bwe_probe_t *p = NULL;
  int i;

  for (i = 0; i < 4; i++)
    if (!b->probe[i].active) {
      p = &b->probe[i];
      break;
    }
  if (p == NULL)
    p = &b->probe[0];
  memset(p, 0, sizeof(*p));
  p->active = 1;
  p->first_seq = first_seq;
  p->n = n;
  p->bytes = bytes;
  p->sent_us = now_us;
  p->target = target_bps;
  p->first_arr = INT64_MAX;
  p->first_send = INT64_MAX;
  b->probes++;
  b->next_probe_us = now_us + b->probe_interval_us;
}

int64_t
whep_bwe_probe_due(whep_bwe_t *b, int64_t now_us)
{
  int i;

  if (!b->have_twcc || b->start_us == 0 || now_us < b->next_probe_us)
    return 0;
  for (i = 0; i < 4; i++)
    if (b->probe[i].active)
      return 0;
  if (b->hyp > 0 || now_us - b->dec_us < 2000000 || now_us < b->quiet_us || b->delay_bps >= b->max_bps)
    return 0;
  return i64min(b->max_bps, i64max(2 * b->delay_bps, 1000000));
}

static int
bwe_probe_find(whep_bwe_t *b, uint16_t seq)
{
  int i;

  for (i = 0; i < 4; i++)
    if (b->probe[i].active && (uint16_t)(seq - b->probe[i].first_seq) < (unsigned)b->probe[i].n)
      return i;
  return -1;
}

/* returns 1 if a probe raised the estimate */
static int
bwe_probe_eval(whep_bwe_t *b, int64_t now_us)
{
  int i, applied = 0;

  for (i = 0; i < 4; i++) {
    whep_bwe_probe_t *p = &b->probe[i];
    int64_t span, rate, raw;

    if (!p->active)
      continue;
    if (p->got + p->lost < p->n && now_us - p->sent_us < 1500000)
      continue;
    p->active = 0;
    span = raw = p->last_arr - p->first_arr;
    if (span < 1000)
      span = 1000;           /* the feedback has 250 us resolution */
    b->lp_got = p->got;
    b->lp_lost = p->lost;
    b->lp_n = p->n;
    b->lp_span = span;
    if (p->got >= 4 && p->lost * 5 <= p->n) {
      /* the bytes between the first and the last arrival */
      int64_t bytes = (int64_t)p->bytes * (p->got - 1) / p->n;
      int64_t sspan = i64max(p->last_send - p->first_send, 1000), srate;

      rate = bytes * 8 * 1000000 / span;
      /* the cluster leaves the pacer at the target rate: one which arrived in much less time
       * than it took to leave arrived compressed (e.g. radio aggregation, power save), which says
       * nothing about the capacity */
      b->last_probe_bps = rate;
      if (raw * 4 < p->last_send - p->first_send) {
        b->probe_interval_us = i64min(b->probe_interval_us * 2, 5000000);
        continue;
      }
      /* the rate the cluster left at (the send times are those of the packets leaving the
       * pacer): only a cluster which arrived slower than it was sent shows the capacity of the
       * path; one which arrived as fast says the path carries at least that rate, but nothing
       * above it (e.g. when the pacer was the bottleneck) */
      srate = bytes * 8 * 1000000 / sspan;
      if (rate < srate * 8 / 10 && rate * 95 / 100 < b->delay_bps * 7 / 10 && b->hyp <= 0 &&
          p->lost == 0 && p->got >= p->n * 8 / 10) {
        b->delay_bps = i64max(rate * 95 / 100, b->min_bps);
        b->link_bps = rate;
        b->probe_interval_us = 2000000;
        applied = 1;
        continue;
      }
      /* at most the target: a cluster shows no more than the rate it was made for */
      rate = i64min(i64min(rate, srate), p->target);
      if (rate * 95 / 100 > b->delay_bps && b->hyp <= 0) {
        b->delay_bps = i64min(rate * 95 / 100, b->max_bps);
        if (b->link_bps > 0 && b->delay_bps > b->link_bps * 12 / 10)
          b->link_bps = 0;
        b->probes_ok++;
        b->probe_interval_us = 1000000;
        applied = 1;
        continue;
      }
    }
    b->probe_interval_us = i64min(b->probe_interval_us * 2, 5000000);
  }
  return applied;
}

/* ---- transport-wide feedback --------------------------------------------------- */

int
whep_bwe_twcc(whep_bwe_t *b, int64_t now_us, const uint8_t *rtcp, size_t len,
              whep_bwe_sent_cb sent, void *opaque)
{
  static __thread bwe_pkt_t pk[BWE_MAXPKT];
  static __thread bwe_pkt_t *ord[BWE_MAXPKT];
  uint8_t status[BWE_MAXPKT];
  uint16_t base;
  int count, i, n = 0, nrecv = 0, pos, filled = 0, applied = 0, newest = -1;
  int64_t t, last_arr = 0;
  size_t off;

  if (len < 20 || (rtcp[0] >> 6) != 2 || (rtcp[0] & 0x1f) != 15 || rtcp[1] != 205)
    return -1;
  base = be16(rtcp + 12);
  count = be16(rtcp + 14);
  if (count == 0 || count > BWE_MAXPKT)
    return -1;
  t = (int64_t)(((uint32_t)rtcp[16] << 16) | (rtcp[17] << 8) | rtcp[18]) * 64000;
  off = 20;
  while (filled < count) {
    unsigned c;
    int k;

    if (off + 2 > len)
      return -1;
    c = be16(rtcp + off);
    off += 2;
    if (c & 0x8000) {
      if (c & 0x4000) {
        for (k = 0; k < 7 && filled < count; k++)
          status[filled++] = (c >> (12 - 2 * k)) & 3;
      } else {
        for (k = 0; k < 14 && filled < count; k++)
          status[filled++] = (c >> (13 - k)) & 1;
      }
    } else {
      unsigned s = (c >> 13) & 3, run = c & 0x1fff;

      while (run-- && filled < count)
        status[filled++] = s;
    }
  }
  pos = 0;
  for (i = 0; i < count; i++) {
    bwe_pkt_t *p = &pk[n];
    int ok;

    p->seq = (uint16_t)(base + i);
    p->arr_us = -1;
    p->probe = 0;
    if (status[i] == 1 || status[i] == 2) {
      int d;

      if (status[i] == 1) {
        if (off + 1 > len)
          return -1;
        d = rtcp[off++];
      } else {
        if (off + 2 > len)
          return -1;
        d = (int16_t)be16(rtcp + off);
        off += 2;
      }
      t += (int64_t)d * 250;
      p->arr_us = t;
    } else if (status[i] == 3) {
      return -1;
    }
    ok = sent(opaque, p->seq, &p->send_us, &p->size) == 0;
    if (ok)
      n++;
  }
  (void)pos;
  if (n == 0)
    return 0;

  if (!b->have_twcc) {
    b->have_twcc = 1;
    b->start_us = now_us;
    b->next_probe_us = now_us + 500000;
    b->loss_us = now_us;
  }
  b->last_fb_us = now_us;

  for (i = 0; i < n; i++) {
    int pi = bwe_probe_find(b, pk[i].seq);

    if (pi >= 0) {
      whep_bwe_probe_t *pr = &b->probe[pi];

      pk[i].probe = 1;
      if (pk[i].arr_us < 0) {
        pr->lost++;
      } else {
        pr->got++;
        if (pk[i].arr_us < pr->first_arr)
          pr->first_arr = pk[i].arr_us;
        if (pk[i].arr_us > pr->last_arr)
          pr->last_arr = pk[i].arr_us;
        if (pk[i].send_us < pr->first_send)
          pr->first_send = pk[i].send_us;
        if (pk[i].send_us > pr->last_send)
          pr->last_send = pk[i].send_us;
      }
    }
    if (pk[i].arr_us >= 0) {
      ord[nrecv++] = &pk[i];
      newest = i;
    }
  }
  /* loss of packets which are not probes */
  for (i = 0; i < n; i++) {
    if (pk[i].probe)
      continue;
    b->loss_sent++;
    if (pk[i].arr_us < 0)
      b->loss_lost++;
  }
  qsort(ord, nrecv, sizeof(ord[0]), bwe_cmp_arr);
  for (i = 0; i < nrecv; i++) {
    if (ord[i]->probe)
      continue;
    bwe_arrival(b, ord[i]);
    bwe_ack_add(b, ord[i]->arr_us, ord[i]->send_us, ord[i]->size);
  }
  if (nrecv) {
    last_arr = ord[nrecv - 1]->arr_us;
    bwe_ack_update(b, last_arr);
  }
  (void)newest;
  applied = bwe_probe_eval(b, now_us);
  if (!applied)
    bwe_rate_update(b, now_us);
  bwe_loss_update(b, now_us);
  b->est_bps = i64max(b->min_bps, i64min(b->delay_bps, b->loss_bps));
  return n;
}

void
whep_bwe_remb(whep_bwe_t *b, int64_t now_us, int64_t bps)
{
  b->have_remb = 1;
  b->remb_bps = bps;
  b->remb_us = now_us;
}

int64_t
whep_bwe_estimate(const whep_bwe_t *b, int64_t now_us)
{
  int64_t e;

  if (!b->have_twcc && b->have_remb && now_us - b->remb_us < 6000000)
    e = b->remb_bps;
  else
    e = i64min(b->delay_bps, b->loss_bps);
  return i64max(b->min_bps, i64min(e, b->max_bps));
}

/* ---- the receiver: feedback generation ------------------------------------------ */

void
whep_twcc_rx_init(whep_twcc_rx_t *r, uint32_t ssrc_sender, uint32_t ssrc_media)
{
  memset(r, 0, sizeof(*r));
  r->ssrc_sender = ssrc_sender;
  r->ssrc_media = ssrc_media;
}

void
whep_twcc_rx_packet(whep_twcc_rx_t *r, uint16_t seq, int64_t arr_us)
{
  int idx, i;

  if (!r->have_base) {
    r->have_base = 1;
    r->base_seq = seq;
    r->n = 0;
  }
  idx = (int16_t)(uint16_t)(seq - r->base_seq);
  if (idx < 0 || idx >= WHEP_TWCC_MAX)
    return;                      /* reported already (or far away) */
  for (i = r->n; i < idx; i++)
    r->arr[i] = -1;
  r->arr[idx] = arr_us;
  if (idx >= r->n)
    r->n = idx + 1;
}

size_t
whep_twcc_rx_feedback(whep_twcc_rx_t *r, uint8_t *out, size_t outlen)
{
  int first = -1, i, nsym, nchunk, k;
  int64_t ref, prev;
  uint8_t sym[WHEP_TWCC_MAX];
  int16_t dl[WHEP_TWCC_MAX];
  size_t off, ndelta = 0, total;

  if (!r->have_base || r->n == 0)
    return 0;
  for (i = 0; i < r->n; i++)
    if (r->arr[i] >= 0) {
      first = i;
      break;
    }
  if (first < 0) {
    r->base_seq += r->n;
    r->n = 0;
    return 0;
  }
  nsym = r->n - first;
  ref = r->arr[first] / 64000;
  prev = ref * 64000;
  for (i = 0; i < nsym; i++) {
    int64_t a = r->arr[first + i];

    if (a < 0) {
      sym[i] = 0;
    } else {
      int64_t d = (a - prev + (a >= prev ? 125 : -125)) / 250;

      if (d >= 0 && d <= 255) {
        sym[i] = 1;
      } else {
        sym[i] = 2;
        if (d > 32767)
          d = 32767;
        else if (d < -32768)
          d = -32768;
      }
      dl[ndelta++] = (int16_t)d;
      prev += d * 250;
    }
  }
  nchunk = (nsym + 6) / 7;
  total = 20 + 2 * nchunk;
  for (i = 0; i < (int)ndelta; i++)
    total += (dl[i] >= 0 && dl[i] <= 255) ? 1 : 2;
  total = (total + 3) & ~(size_t)3;
  if (total > outlen) {
    r->base_seq += r->n;
    r->n = 0;
    return 0;
  }
  memset(out, 0, total);
  out[0] = 0x80 | 15;
  out[1] = 205;
  out[2] = ((total / 4 - 1) >> 8) & 0xff;
  out[3] = (total / 4 - 1) & 0xff;
  out[4] = r->ssrc_sender >> 24; out[5] = r->ssrc_sender >> 16; out[6] = r->ssrc_sender >> 8; out[7] = r->ssrc_sender;
  out[8] = r->ssrc_media >> 24; out[9] = r->ssrc_media >> 16; out[10] = r->ssrc_media >> 8; out[11] = r->ssrc_media;
  out[12] = (uint16_t)(r->base_seq + first) >> 8;
  out[13] = (uint16_t)(r->base_seq + first) & 0xff;
  out[14] = nsym >> 8;
  out[15] = nsym & 0xff;
  out[16] = (ref >> 16) & 0xff;
  out[17] = (ref >> 8) & 0xff;
  out[18] = ref & 0xff;
  out[19] = r->fb_count++;
  off = 20;
  for (i = 0, k = 0; i < nsym; i += 7, k++) {
    unsigned c = 0xc000;           /* status vector, two bit symbols */
    int j;

    for (j = 0; j < 7; j++)
      c |= (unsigned)(i + j < nsym ? sym[i + j] : 0) << (12 - 2 * j);
    out[off++] = c >> 8;
    out[off++] = c & 0xff;
  }
  for (i = 0; i < (int)ndelta; i++) {
    if (dl[i] >= 0 && dl[i] <= 255) {
      out[off++] = (uint8_t)dl[i];
    } else {
      out[off++] = ((uint16_t)dl[i]) >> 8;
      out[off++] = ((uint16_t)dl[i]) & 0xff;
    }
  }
  r->base_seq += r->n;
  r->n = 0;
  return total;
}

int
whep_rtp_ext(const uint8_t *rtp, size_t len, int id, const uint8_t **val)
{
  size_t off, end;
  unsigned prof;

  if (len < 12 || (rtp[0] >> 6) != 2 || !(rtp[0] & 0x10))
    return 0;
  off = 12 + 4 * (rtp[0] & 0x0f);
  if (off + 4 > len)
    return 0;
  prof = be16(rtp + off);
  end = off + 4 + 4 * be16(rtp + off + 2);
  off += 4;
  if (end > len)
    end = len;
  if (prof == 0xbede) {
    while (off < end) {
      int eid = rtp[off] >> 4, l = (rtp[off] & 0x0f) + 1;

      if (rtp[off] == 0) {
        off++;
        continue;
      }
      if (eid == 15 || off + 1 + l > end)
        break;
      if (eid == id) {
        *val = rtp + off + 1;
        return l;
      }
      off += 1 + l;
    }
  } else if ((prof & 0xfff0) == 0x1000) {
    while (off + 2 <= end) {
      int eid = rtp[off], l = rtp[off + 1];

      if (eid == 0) {
        off++;
        continue;
      }
      if (off + 2 + l > end)
        break;
      if (eid == id) {
        *val = rtp + off + 2;
        return l;
      }
      off += 2 + l;
    }
  }
  return 0;
}
