/*
 *  tvheadend, WHEP recording playback source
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
 * Recording (MPEG-TS file) as a stream source for a WHEP session.
 *
 *   file --reader--> parser (tvheadend's own TS parser, fake service)
 *        --> profile chain (tsfix [discontinuities], transcoder, globalheaders)
 *        --> pacer queue --reader--> whep_input()
 *
 * The reader thread reads the file, feeds the TS packets to the parser and
 * releases the packets of the pacer queue when their DTS is due (wall clock
 * since the start of the segment, scaled by the play speed, like the
 * timeshift reader). The packets are released in DTS order of all streams,
 * so the video lead of a DVB mux does not show on the wire.
 *
 * The time of a recording is "stream time": ms since the first video
 * keyframe on a continuous axis (PTS jumps at ad breaks are removed, in the
 * index the same way as tsfix does it live). The tsfix output restarts at 0
 * after every seek, so the released packets get an offset which maps the
 * first keyframe of the segment to its index time.
 *
 * The index (keyframe byte offsets with their time) is built by a scan
 * thread, which continues behind the end of recordings in progress.
 *
 * A recording in several files (tvheadend was restarted while recording) is
 * read as one byte stream, the files one after the other. The index removes
 * the PTS jump at a file boundary like the one of an ad break; the reader
 * shifts the timestamps of a file after such a jump by the same amount, so
 * that playback runs on the time axis of the index (no wait for the gap).
 */

#include "tvheadend.h"
#include "streaming.h"
#include "packet.h"
#include "service.h"
#include "esstream.h"
#include "parsers/parsers.h"
#include "input.h"
#include "input/mpegts/dvb.h"
#include "input/mpegts/dvb_psi_pmt.h"
#include "htsmsg.h"
#include "webrtc/whep_rec.h"

#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#define REC_READ_CHUNK      (188 * 348)         /* bytes fed to the parser at once */
#define REC_AHEAD_MAX       3000000             /* us of data queued ahead of the play time */
#define REC_AHEAD_SOUND_MAX 10000000            /* us of sound queued ahead while the video runs the clock */
#define REC_PREBUF_WAIT     1500000             /* us to wait for the audio of the first picture */
#define REC_STATUS_INTERVAL 500000
#define REC_TRICK_STEP      250000              /* us between the pictures of the trick play */
#define REC_EOF_POLL        200000
#define REC_DRAIN_MAX       2000000             /* us to wait for the chain to flush at the end of the file */
#define REC_PROBE_BYTES     (2 * 1024 * 1024)
#define REC_COARSE_STEP     (16LL * 1024 * 1024) /* byte distance of the coarse time probes */
#define REC_COARSE_WIN      (192 * 1024)
#define REC_PREFETCH        (4 * 1024 * 1024)   /* bytes the disk reads ahead of the reader */
#define REC_SCAN_BLOCK      (4 * 1024 * 1024)
#define REC_WAIT_SCAN_MAX   2600000             /* us a seek waits for the index scan */
#define REC_SEEK_DEADLINE   4500000             /* us a seek may take to move the reader (the session
                                                   answers "timeout" after 5 s) */
#define REC_NOAV_CHUNKS     1024                /* chunks fed without a picture or sound out (~64 MB) */
#define REC_DISC_BACK       90000               /* same limits as tsfix */
#define REC_DISC_FWD        (2 * 90000)

typedef struct rec_file {
  char                 *path;
  int64_t               base;         /* offset of its first byte in the joined byte stream */
  int64_t               size;         /* whole TS packets of the file; the last one: -1 (it may grow) */
  int64_t               adj;          /* added to its timestamps (90 kHz, 33 bit): it continues the file
                                         before on the time axis of the index (the gap of a restart removed) */
} rec_file_t;

typedef struct rec_idx {
  int64_t off;          /* byte offset to start reading at (PCR packet before the keyframe) */
  int64_t koff;         /* byte offset of the keyframe (its PES start) */
  int64_t t_ms;         /* time of the keyframe */
  int64_t pts;          /* PTS of the keyframe (33 bit, raw) */
} rec_idx_t;

struct rec_item;
TAILQ_HEAD(rec_q_head, rec_item);

typedef struct rec_item {
  TAILQ_ENTRY(rec_item) ri_link;
  streaming_message_t  *ri_sm;
  int64_t               ri_dts;       /* tsfix output (90 kHz) */
  int                   ri_video;
  int                   ri_anc;       /* subtitles, teletext, AIT: not part of the A/V clock */
} rec_item_t;

struct whep_rec {
  rec_file_t           *r_files;
  int                   r_nfiles;
  char                  r_uuid[UUID_HEX_SIZE];
  int                   r_id;
  char                 *r_title;
  service_t            *r_svc;        /* fake service for the parser */
  th_subscription_t     r_sub;
  streaming_start_t    *r_ss;
  int                   r_vpid, r_vtype, r_pcr_pid;
  int                   r_idx_pid;    /* PID the index is built from (video, else the first audio) */
  int                   r_idx_video;
  int                   r_naudio;
  int                   r_adj;        /* a file has timestamps to shift */
  uint8_t               r_es_pids[8192 / 8]; /* PES PIDs (bit set) */

  const whep_rec_ops_t *r_ops;
  void                 *r_opaque;
  streaming_target_t   *r_out;
  streaming_target_t   *r_chain;
  streaming_target_t   *r_parser;
  int                   r_sync_chain;
  streaming_target_t    r_sink;
  int                   r_sent_start;

  tvh_mutex_t           r_mutex;      /* everything below (queue, index, commands) */
  tvh_cond_t            r_cond;
  int                   r_run;
  int                   r_started;
  int                   r_drained;    /* the SMT_STOP sent at the end of the file came out of the chain */
  pthread_t             r_scan_tid, r_rd_tid;
  int                   r_scan_run, r_rd_run, r_scan_started;

  /* index */
  rec_idx_t            *r_idx;
  int                   r_nidx, r_idx_alloc;
  int64_t               r_end_ms;     /* duration known so far */
  int                   r_scan_done;
  int                   r_scan_full;  /* the scan reached the end of the file (not stopped by an error) */
  int64_t               r_scanned;
  int64_t               r_first_pts;  /* PTS of the first keyframe */
  int                   r_first_set;
  /* coarse time map: PTS probes in steps of REC_COARSE_STEP over the whole file, valid up to the
     first suspicious step (a PTS jump); gives the time of a byte position without the full scan */
  struct rec_cpt {
    int64_t off, pts, cum;            /* cum: 90 kHz since the first probe */
  }                    *r_cp;
  int                   r_ncp;        /* probes */
  int                   r_ncp_ok;     /* probes before the first suspicious step */
  int                   r_coarse_done, r_coarse_use;
  int64_t               r_cp_rate;    /* typical rate of the probes (PTS ticks per MB) */
  volatile uint64_t     r_fed;        /* bytes fed to the parser */
  uint64_t              r_fed0;       /* ... when the segment released its first frame, */
  int64_t               r_fed_t0;     /* at this position (ms) */
  int64_t               r_fsize;
  pthread_t             r_coarse_tid;
  int                   r_coarse_started;

  /* commands */
  int                   r_cmd_speed;  /* new speed, INT_MIN none */
  int                   r_cmd_seek;   /* 1 abs, 2 rel, 0 none */
  int64_t               r_cmd_seek_ms;
  int64_t               r_cmd_seek_at; /* when the seek command came */
  int                   r_seeking;    /* the reader works on a seek command (its answer not sent yet) */
  int64_t               r_seek_until; /* reader only: the seek must move it before this, 0 none */
  int64_t               r_start_ms;   /* position the reader starts at */

  /* pacer */
  struct rec_q_head     r_q;
  int                   r_speed;      /* percent, 0 paused, < 0 reverse */
  int                   r_trick;      /* keyframe stepping */
  int                   r_have_key;   /* the segment has its first keyframe */
  int                   r_played;     /* the segment released a picture (the sound if it runs the clock) */
  int                   r_ever_played; /* a segment of this run released one */
  int                   r_out_novideo; /* the profile drops the video: the sound runs the clock */
  int64_t               r_key_dts;
  int64_t               r_kd0;        /* dts of the first keyframe of the segment */
  int64_t               r_key_wall;
  int                   r_clock;      /* the play clock runs */
  int64_t               r_d0, r_w0;   /* dts / wall (us) of the clock anchor */
  int64_t               r_off;        /* offset added to the released timestamps (90 kHz) */
  int                   r_have_off;
  int64_t               r_q_vmax;     /* highest video dts queued */
  int64_t               r_q_amax;
  int64_t               r_raw_first;  /* raw PTS of the first keyframe fed after the (re)start, PTS_UNSET */
  int64_t               r_seg_t_ms;   /* index time belonging to r_seg_pts */
  int64_t               r_seg_pts;
  int64_t               r_pos_ms;     /* last delivered video frame */
  int64_t               r_cur_dts;    /* play clock position while paused */
  int                   r_noav;       /* chunks fed since a picture or sound came out of the chain */
};

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static int64_t
rec_fold(int64_t d)
{
  d &= PTS_MASK;
  if (d > (PTS_MASK >> 1))
    d -= PTS_MASK + 1;
  return d;
}

static void
rec_pes_info(const uint8_t *tsb, int *pusi, int *pid, const uint8_t **pl, int *plen, int *rai,
             int64_t *pcr)
{
  int afc = (tsb[3] >> 4) & 3, off = 4;

  *pusi = (tsb[1] >> 6) & 1;
  *pid = ((tsb[1] & 0x1f) << 8) | tsb[2];
  *rai = 0;
  *pcr = PTS_UNSET;
  *pl = NULL;
  *plen = 0;
  if (afc & 2) {
    int al = tsb[4];

    if (al > 0 && al <= 183) {
      *rai = (tsb[5] & 0x40) != 0;
      if ((tsb[5] & 0x10) && al >= 7)
        *pcr = ((int64_t)tsb[6] << 25) | ((int64_t)tsb[7] << 17) | ((int64_t)tsb[8] << 9) |
               ((int64_t)tsb[9] << 1) | (tsb[10] >> 7);
    }
    off += 1 + al;
  }
  if ((afc & 1) && off < 188) {
    *pl = tsb + off;
    *plen = 188 - off;
  }
}

/* PTS of a PES start (payload of the first TS packet), PTS_UNSET if none */
static int64_t
rec_pes_pts(const uint8_t *p, int len, const uint8_t **data, int *dlen)
{
  int hl;

  *data = NULL;
  *dlen = 0;
  if (len < 9 || p[0] || p[1] || p[2] != 1)
    return PTS_UNSET;
  hl = 9 + p[8];
  if (hl < len) {
    *data = p + hl;
    *dlen = len - hl;
  }
  if ((p[7] & 0x80) && len >= 14)
    return getpts(p + 9);
  return PTS_UNSET;
}

/* does the start of the picture show a random access point? */
static int
rec_is_key(int vtype, const uint8_t *d, int len)
{
  int i;

  for (i = 0; i + 4 < len; i++) {
    if (d[i] || d[i + 1] || d[i + 2] != 1)
      continue;
    if (vtype == SCT_H264) {
      int t = d[i + 3] & 0x1f;
      if (t == 5 || t == 7)
        return 1;
    } else if (vtype == SCT_HEVC) {
      int t = (d[i + 3] >> 1) & 0x3f;
      if (t == 32 || t == 33 || (t >= 16 && t <= 21))
        return 1;
    } else if (vtype == SCT_MPEG2VIDEO) {
      if (d[i + 3] == 0xb3)
        return 1;
    }
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* the files of the recording as one byte stream                       */
/* ------------------------------------------------------------------ */

static void
rec_close(const whep_rec_t *r, int *fd)
{
  int i;

  if (fd == NULL)
    return;
  for (i = 0; i < r->r_nfiles; i++)
    if (fd[i] >= 0)
      close(fd[i]);
  free(fd);
}

/* a descriptor for every file, NULL on failure */
static int *
rec_open(const whep_rec_t *r)
{
  const int n = r->r_nfiles;
  int *fd = calloc(n, sizeof(*fd)), i;

  if (fd == NULL)
    return NULL;
  for (i = 0; i < n; i++)
    if ((fd[i] = tvh_open(r->r_files[i].path, O_RDONLY, 0)) < 0) {
      while (--i >= 0)
        close(fd[i]);
      free(fd);
      return NULL;
    }
  return fd;
}

/* the file which holds the byte off */
static int
rec_file_at(const whep_rec_t *r, int64_t off)
{
  int i = r->r_nfiles - 1;

  while (i > 0 && off < r->r_files[i].base)
    i--;
  return i;
}

/* pread() on the joined byte stream */
static ssize_t
rec_pread(const whep_rec_t *r, const int *fd, uint8_t *buf, size_t len, int64_t off)
{
  size_t got = 0;
  int i = rec_file_at(r, off);

  while (got < len) {
    const rec_file_t *f = &r->r_files[i];
    int64_t lo = off + (int64_t)got - f->base;
    size_t want = len - got;
    ssize_t n;

    if (f->size >= 0) {
      if (lo >= f->size) {
        if (++i >= r->r_nfiles)
          break;
        continue;
      }
      if ((int64_t)want > f->size - lo)
        want = f->size - lo;
    }
    n = pread(fd[i], buf + got, want, lo);
    if (n < 0)
      return got ? (ssize_t)got : -1;
    if (n == 0)
      break;
    got += n;
  }
  return got;
}

/* the size of the joined byte stream, -1 on error */
static int64_t
rec_size(const whep_rec_t *r, const int *fd)
{
  struct stat st;

  if (fstat(fd[r->r_nfiles - 1], &st))
    return -1;
  return r->r_files[r->r_nfiles - 1].base + st.st_size;
}

/* read ahead hints: len 0 all of it is read in order, else the range will be needed */
static void
rec_fadvise(const whep_rec_t *r, const int *fd, int64_t off, int64_t len)
{
#if !defined(PLATFORM_DARWIN) && !ENABLE_ANDROID
  int i;

  if (len == 0) {
    for (i = 0; i < r->r_nfiles; i++)
      posix_fadvise(fd[i], 0, 0, POSIX_FADV_SEQUENTIAL);
  } else {
    /* the range may go on into the next file */
    for (i = rec_file_at(r, off); len > 0 && i < r->r_nfiles; i++) {
      int64_t lo = off - r->r_files[i].base, n = len;

      if (r->r_files[i].size >= 0 && n > r->r_files[i].size - lo)
        n = r->r_files[i].size - lo;
      if (n <= 0)
        continue;
      posix_fadvise(fd[i], lo, n, POSIX_FADV_WILLNEED);
      off += n;
      len -= n;
    }
  }
#endif
}

/* ------------------------------------------------------------------ */
/* probe: PAT / PMT                                                    */
/* ------------------------------------------------------------------ */

typedef struct rec_probe {
  int      pmt_pid;
  int      got_pmt;
  mpegts_table_t *mt;
  elementary_set_t *set;
} rec_probe_t;

static void
rec_pat_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  rec_probe_t *p = mt->mt_opaque;

  if (p->pmt_pid || len < 5 + 4)
    return;
  buf += 5;
  len -= 5;
  while (len >= 4) {
    int sid = (buf[0] << 8) | buf[1], pid = ((buf[2] & 0x1f) << 8) | buf[3];

    if (sid != 0 && pid) {
      p->pmt_pid = pid;
      return;
    }
    buf += 4;
    len -= 4;
  }
}

static void
rec_pmt_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  rec_probe_t *p = mt->mt_opaque;

  if (p->got_pmt || len < 9 + 4)
    return;
  dvb_psi_parse_pmt(p->mt, "recording", p->set, buf, len);
  p->got_pmt = 1;
}

/* the PMT of the file into set: 1 found, 0 none (also a short file), -1 not MPEG-TS, -2 not readable */
static int
rec_probe_pmt(const char *path, elementary_set_t *set)
{
  rec_probe_t pr;
  mpegts_table_t *pat, *pmt;
  mpegts_mux_t *mux;
  uint8_t *buf;
  ssize_t n;
  size_t i;
  int fd;

  fd = tvh_open(path, O_RDONLY, 0);
  if (fd < 0)
    return -2;
  buf = malloc(REC_PROBE_BYTES);
  n = buf ? read(fd, buf, REC_PROBE_BYTES) : -1;
  close(fd);
  if (n < 188 * 4) {
    free(buf);
    return n < 0 ? -2 : 0;
  }
  if (buf[0] != 0x47 || buf[188] != 0x47) {
    free(buf);
    return -1;
  }

  mux = tvh_calloc(1, sizeof(*mux));
  pat = tvh_calloc(1, sizeof(*pat));
  pmt = tvh_calloc(1, sizeof(*pmt));
  memset(&pr, 0, sizeof(pr));
  pr.set = set;
  pr.mt = pmt;
  dvb_table_parse_init((mpegts_psi_table_t *)pat, "pat", LS_WEBRTC, 0, 0x00, 0xff, &pr);
  pat->mt_mux = mux;
  for (i = 0; i + 188 <= (size_t)n && !pr.got_pmt; i += 188) {
    const uint8_t *tsb = buf + i;
    int pid = ((tsb[1] & 0x1f) << 8) | tsb[2];

    if (tsb[0] != 0x47)
      break;
    if (pid == 0 && !pr.pmt_pid)
      dvb_table_parse((mpegts_psi_table_t *)pat, "rec", tsb, 188, 1, 1, rec_pat_cb);
    else if (pr.pmt_pid && pid == pr.pmt_pid) {
      if (pmt->mt_name == NULL) {
        dvb_table_parse_init((mpegts_psi_table_t *)pmt, "pmt", LS_WEBRTC, pid, 0x02, 0xff, &pr);
        pmt->mt_mux = mux;
      }
      dvb_table_parse((mpegts_psi_table_t *)pmt, "rec", tsb, 188, 1, 1, rec_pmt_cb);
    }
  }
  free(buf);
  if (pmt->mt_name)
    dvb_table_parse_done((mpegts_psi_table_t *)pmt);
  dvb_table_parse_done((mpegts_psi_table_t *)pat);
  free(pat);
  free(pmt);
  free(mux);
  return pr.got_pmt;
}

static int64_t rec_probe_pts(whep_rec_t *r, const uint8_t *buf, size_t n, int64_t base, int64_t *off);

/* the same streams, in any PMT order: by PID (and parent PID: teletext pages) the type, language
   and subtitle pages */
static int
rec_same_streams(const elementary_set_t *a, const elementary_set_t *b)
{
  const elementary_stream_t *x, *y;
  int na = 0, nb = 0;

  if (a->set_pcr_pid != b->set_pcr_pid)
    return 0;
  TAILQ_FOREACH(y, &b->set_all, es_link)
    nb++;
  TAILQ_FOREACH(x, &a->set_all, es_link) {
    na++;
    TAILQ_FOREACH(y, &b->set_all, es_link)
      if (y->es_pid == x->es_pid && y->es_parent_pid == x->es_parent_pid)
        break;
    if (y == NULL || x->es_type != y->es_type || strcmp(x->es_lang, y->es_lang) ||
        x->es_composition_id != y->es_composition_id || x->es_ancillary_id != y->es_ancillary_id)
      return 0;
  }
  return na == nb;
}

/* the last PTS of the index PID in the tail of the complete file i and the last regular step
   before it (as the index scan sees them); 0 found */
static int
rec_tail_pts(whep_rec_t *r, int i, uint8_t *buf, int64_t *last, int64_t *step)
{
  const rec_file_t *f = &r->r_files[i];
  int64_t len = MIN(f->size, (int64_t)(REC_PROBE_BYTES / 188) * 188), prev = PTS_UNSET, st = 0;
  ssize_t n;
  size_t k;
  int fd;

  if (len < 188 || (fd = tvh_open(f->path, O_RDONLY, 0)) < 0)
    return -1;
  n = pread(fd, buf, len, f->size - len);
  close(fd);
  for (k = 0; n > 0 && k + 188 <= (size_t)n; k += 188) {
    const uint8_t *tsb = buf + k, *pl, *data;
    int pusi, pid, plen, rai, dlen;
    int64_t pcr, pts, d;

    if (tsb[0] != 0x47 || (((tsb[1] & 0x1f) << 8) | tsb[2]) != r->r_idx_pid)
      continue;
    rec_pes_info(tsb, &pusi, &pid, &pl, &plen, &rai, &pcr);
    if (!pusi || pl == NULL || (pts = rec_pes_pts(pl, plen, &data, &dlen)) == PTS_UNSET)
      continue;
    if (prev != PTS_UNSET) {
      d = rec_fold(pts - prev);
      if (d > 0 && d <= REC_DISC_FWD)
        st = d;
    }
    prev = pts;
  }
  if (prev == PTS_UNSET)
    return -1;
  *last = prev;
  *step = st > 0 ? st : 1800;
  return 0;
}

/*
 * The timestamp shift of each further file: where the index scan sees a jump at the start of a
 * file (the recorder was stopped, the broadcast went on), the file continues the one before by
 * the last regular step, as on the time axis of the index.
 */
static void
rec_file_adjust(whep_rec_t *r)
{
  uint8_t *buf;
  int i, fd;

  if (r->r_nfiles < 2 || (buf = malloc(REC_PROBE_BYTES)) == NULL)
    return;
  for (i = 1; i < r->r_nfiles; i++) {
    int64_t last = 0, step = 0, first = PTS_UNSET, po = 0, d;
    ssize_t n = -1;

    r->r_files[i].adj = r->r_files[i - 1].adj;
    if ((fd = tvh_open(r->r_files[i].path, O_RDONLY, 0)) >= 0) {
      n = read(fd, buf, REC_PROBE_BYTES);
      close(fd);
    }
    if (n > 0)
      first = rec_probe_pts(r, buf, n, 0, &po);
    if (first == PTS_UNSET || rec_tail_pts(r, i - 1, buf, &last, &step))
      continue;
    d = rec_fold(first - last);
    if (d >= -REC_DISC_BACK && d <= REC_DISC_FWD)
      continue;
    r->r_files[i].adj = (r->r_files[i - 1].adj + last + step - first) & PTS_MASK;
    r->r_adj = 1;
    tvhinfo(LS_WEBRTC, "whep: recording %s: file %d continues the one before (%"PRId64" ms gap removed)",
            r->r_uuid, i + 1, (d - step) / 90);
  }
  free(buf);
}

static void
rec_put_ts(uint8_t *p, int64_t ts)
{
  p[0] = (p[0] & 0xf0) | ((ts >> 29) & 0x0e) | 1;
  p[1] = (ts >> 22) & 0xff;
  p[2] = ((ts >> 14) & 0xfe) | 1;
  p[3] = (ts >> 7) & 0xff;
  p[4] = ((ts << 1) & 0xfe) | 1;
}

/* a PES header whose timestamps continue in the next packet of its PID (pid 0: none) */
typedef struct rec_split {
  int     pid;
  int     n;      /* header bytes in the first packet */
  size_t  pkt;    /* the first packet in the buffer */
  size_t  at;     /* its header bytes in the buffer */
  int64_t adj;
} rec_split_t;

/* shifts PTS and DTS of the PES header p (len bytes of it there) together by adj;
   -1: they are not all in len (more bytes needed) */
static int
rec_adjust_pes(uint8_t *p, int len, int64_t adj)
{
  int need;

  if (len < 9)
    return -1;
  /* a PES header with the optional part (not padding, private 2, ECM, EMM, DSM-CC, H.222.1 E) */
  if (p[0] || p[1] || p[2] != 1 || (p[6] & 0xc0) != 0x80 || p[3] == 0xbc || p[3] == 0xbe ||
      p[3] == 0xbf || p[3] == 0xf0 || p[3] == 0xf1 || p[3] == 0xf2 || p[3] == 0xf8 || p[3] == 0xff)
    return 0;
  need = (p[7] & 0xc0) == 0xc0 ? 19 : (p[7] & 0xc0) == 0x80 ? 14 : 0;
  if (need == 0 || p[8] < need - 9)
    return 0;
  if (len < need)
    return -1;
  rec_put_ts(p + 9, (getpts(p + 9) + adj) & PTS_MASK);
  if (need == 19)
    rec_put_ts(p + 14, (getpts(p + 14) + adj) & PTS_MASK);
  return 0;
}

/*
 * Shifts the PCR and the PES timestamps of the TS packet at byte k of buf by adj. A PES header
 * cut by the end of the packet is completed by the next packet of its PID (sp).
 */
static void
rec_adjust_pkt(const whep_rec_t *r, uint8_t *buf, size_t k, int64_t adj, rec_split_t *sp)
{
  uint8_t *tsb = buf + k;
  int afc = (tsb[3] >> 4) & 3, off = 4, pid = ((tsb[1] & 0x1f) << 8) | tsb[2];

  if (tsb[0] != 0x47)
    return;
  if (afc & 2) {
    int al = tsb[4];

    if (al > 183)
      return;
    if (adj && al >= 7 && (tsb[5] & 0x10) && pid == r->r_pcr_pid) {
      int64_t pcr = ((int64_t)tsb[6] << 25) | ((int64_t)tsb[7] << 17) | ((int64_t)tsb[8] << 9) |
                    ((int64_t)tsb[9] << 1) | (tsb[10] >> 7);

      pcr = (pcr + adj) & PTS_MASK;
      tsb[6] = (pcr >> 25) & 0xff;
      tsb[7] = (pcr >> 17) & 0xff;
      tsb[8] = (pcr >> 9) & 0xff;
      tsb[9] = (pcr >> 1) & 0xff;
      tsb[10] = (tsb[10] & 0x7f) | ((pcr & 1) << 7);
    }
    off += 1 + al;
  }
  if (!(afc & 1) || off >= 188)
    return;
  if (sp->pid && sp->pid == pid) {
    /* the rest of the header: both parts shifted together */
    if (!(tsb[1] & 0x40)) {
      uint8_t hdr[19];
      int m = MIN((int)sizeof(hdr) - sp->n, 188 - off);

      memcpy(hdr, buf + sp->at, sp->n);
      memcpy(hdr + sp->n, tsb + off, m);
      if (rec_adjust_pes(hdr, sp->n + m, sp->adj) == 0) {
        memcpy(buf + sp->at, hdr, sp->n);
        memcpy(tsb + off, hdr + sp->n, m);
      }
    }
    sp->pid = 0;
  }
  if (!adj || !(tsb[1] & 0x40) || !(r->r_es_pids[pid >> 3] & (1 << (pid & 7))))
    return;
  if (rec_adjust_pes(tsb + off, 188 - off, adj) < 0) {
    sp->pid = pid;
    sp->n = 188 - off;
    sp->pkt = k;
    sp->at = k + off;
    sp->adj = adj;
  }
}

/*
 * The timestamp shifts of the files on len bytes read at the byte off of the joined stream.
 * Returns the bytes to use: a PES header cut by the end of buf is left (from its packet on)
 * for the next read, unless it is in the first packet.
 */
static size_t
rec_adjust(const whep_rec_t *r, uint8_t *buf, size_t len, int64_t off)
{
  rec_split_t sp = { 0 };
  size_t i = 0;

  if (!r->r_adj)
    return len;
  while (i + 188 <= len) {
    int f = rec_file_at(r, off + (int64_t)i);
    int64_t end = f + 1 < r->r_nfiles ? r->r_files[f + 1].base : INT64_MAX, adj = r->r_files[f].adj;

    for (; i + 188 <= len && off + (int64_t)i < end; i += 188)
      rec_adjust_pkt(r, buf, i, adj, &sp);
  }
  return sp.pid && sp.pkt > 0 ? sp.pkt : len;
}

whep_rec_t *
whep_rec_probe(const char * const *paths, int npaths, const char *uuid, int id, const char *title,
               const char **err)
{
  whep_rec_t *r;
  int i, rc, got = 0, vpid = 0, vtype = 0, naud = 0;
  int64_t base = 0;
  elementary_stream_t *es;

  *err = NULL;
  if (npaths < 1) {
    *err = "no recording file";
    return NULL;
  }
  r = tvh_calloc(1, sizeof(*r));
  strlcpy(r->r_uuid, uuid, sizeof(r->r_uuid));
  r->r_id = id;
  r->r_title = tvh_strdup(title ?: "");
  r->r_svc = tvh_calloc(1, sizeof(service_t));
  r->r_svc->s_type = STYPE_RAW;
  r->r_svc->s_nicename = tvh_strdup("recording");
  tvh_mutex_init(&r->r_svc->s_stream_mutex, NULL);
  elementary_set_init(&r->r_svc->s_components, LS_WEBRTC, "recording", r->r_svc);
  r->r_sub.ths_service = r->r_svc;

  /* the files one after the other; all but the last are complete (whole TS packets only) */
  r->r_files = tvh_calloc(npaths, sizeof(*r->r_files));
  for (i = 0; i < npaths; i++) {
    rec_file_t *f = &r->r_files[i];
    elementary_set_t set;
    struct stat st;

    f->path = tvh_strdup(paths[i]);
    f->base = base;
    f->size = -1;
    r->r_nfiles = i + 1;
    if (stat(f->path, &st)) {
      *err = "cannot open the recording file";
      goto fail;
    }
    if (i + 1 < npaths) {
      f->size = (st.st_size / 188) * 188;
      base += f->size;
    }
    /* the streams of the first file with a PMT; the others must have the same */
    elementary_set_init(&set, LS_WEBRTC, "recording", r->r_svc);
    rc = rec_probe_pmt(f->path, got ? &set : &r->r_svc->s_components);
    if (rc > 0 && got && !rec_same_streams(&set, &r->r_svc->s_components))
      rc = -3;
    elementary_set_clean(&set, NULL, 0);
    if (rc < 0) {
      *err = rc == -2 ? "cannot open the recording file" :
             rc == -3 ? "the streams of its files differ" :
                        "unsupported container (MPEG-TS recordings only)";
      goto fail;
    }
    got |= rc;
  }
  if (!got) {
    *err = "no PMT found in the recording";
    goto fail;
  }
  /* all streams, in PMT order (no stream filters: the recorder has filtered already) */
  TAILQ_INIT(&r->r_svc->s_components.set_filter);
  TAILQ_FOREACH(es, &r->r_svc->s_components.set_all, es_link) {
    TAILQ_INSERT_TAIL(&r->r_svc->s_components.set_filter, es, es_filter_link);
    if (es->es_pid > 0 && es->es_pid < 8192)
      r->r_es_pids[es->es_pid >> 3] |= 1 << (es->es_pid & 7);
    if (SCT_ISVIDEO(es->es_type) && !vpid) {
      vpid = es->es_pid;
      vtype = es->es_type;
    } else if (SCT_ISAUDIO(es->es_type)) {
      naud++;
    }
  }
  r->r_vpid = vpid;
  r->r_vtype = vtype;
  r->r_naudio = naud;
  r->r_pcr_pid = r->r_svc->s_components.set_pcr_pid;
  r->r_idx_pid = vpid;
  r->r_idx_video = vpid != 0;
  if (!vpid) {
    TAILQ_FOREACH(es, &r->r_svc->s_components.set_all, es_link)
      if (SCT_ISAUDIO(es->es_type)) {
        r->r_idx_pid = es->es_pid;
        break;
      }
  }
  if (!r->r_idx_pid) {
    *err = "no audio or video stream in the recording";
    goto fail;
  }
  rec_file_adjust(r);
  r->r_ss = elementary_stream_build_start(&r->r_svc->s_components);
  tvh_mutex_init(&r->r_mutex, NULL);
  tvh_cond_init(&r->r_cond, 1);
  TAILQ_INIT(&r->r_q);
  r->r_cmd_speed = INT_MIN;
  r->r_speed = 100;
  r->r_first_pts = PTS_UNSET;
  r->r_raw_first = PTS_UNSET;
  r->r_pos_ms = 0;
  return r;

fail:
  whep_rec_destroy(r);
  return NULL;
}

const streaming_start_t *
whep_rec_ss(whep_rec_t *r)
{
  return r->r_ss;
}

static int64_t rec_coarse_end(whep_rec_t *r);

static int64_t rec_cp_ms(whep_rec_t *r, int k);

/*
 * The duration known so far (r_mutex held). The scan removes every PTS jump, the coarse map only
 * those which change the rate by far: once the scan has read the whole file, its end is the one on
 * the time axis of the index (seeks, positions). While the map is trusted up to a PTS jump only,
 * the rest is estimated by the typical rate.
 */
static int64_t
rec_end(whep_rec_t *r)
{
  int64_t e;

  if (r->r_scan_full)
    return r->r_end_ms;
  e = rec_coarse_end(r);
  if (e == 0 && r->r_coarse_use && r->r_first_set && r->r_ncp_ok >= 1 && r->r_ncp >= 2) {
    int k = r->r_ncp_ok - 1;

    e = rec_cp_ms(r, k) +
        (r->r_cp[r->r_ncp - 1].off - r->r_cp[k].off) * r->r_cp_rate / (1000000LL * 90);
  }
  return MAX(r->r_end_ms, e);
}

int64_t
whep_rec_duration(whep_rec_t *r)
{
  int64_t d;

  tvh_mutex_lock(&r->r_mutex);
  d = rec_end(r);
  tvh_mutex_unlock(&r->r_mutex);
  return d;
}

int64_t
whep_rec_bitrate(whep_rec_t *r)
{
  int64_t rate, d, fed = 0;

  tvh_mutex_lock(&r->r_mutex);
  rate = r->r_ncp_ok ? r->r_cp_rate : 0;    /* PTS ticks per MB */
  d = r->r_played ? r->r_pos_ms - r->r_fed_t0 : 0;
  if (d > 0)
    fed = atomic_get_u64(&r->r_fed) - r->r_fed0;
  tvh_mutex_unlock(&r->r_mutex);
  if (rate > 0)
    return 8 * 90000 * 1000000LL / rate;
  /* else what the reader read per media time played (the read ahead makes it a bit more) */
  return d >= 4000 ? fed * 8 * 1000 / d : 0;
}

int64_t
whep_rec_start_pos(whep_rec_t *r)
{
  int64_t pos;

  tvh_mutex_lock(&r->r_mutex);
  pos = r->r_start_ms;
  tvh_mutex_unlock(&r->r_mutex);
  return pos;
}

int64_t
whep_rec_pos(whep_rec_t *r)
{
  int64_t d;

  tvh_mutex_lock(&r->r_mutex);
  d = r->r_pos_ms;
  tvh_mutex_unlock(&r->r_mutex);
  return d;
}

htsmsg_t *
whep_rec_info(whep_rec_t *r)
{
  htsmsg_t *m = htsmsg_create_map();

  htsmsg_add_str(m, "uuid", r->r_uuid);
  htsmsg_add_u32(m, "id", r->r_id);
  htsmsg_add_str(m, "title", r->r_title);
  htsmsg_add_s64(m, "duration_ms", whep_rec_duration(r));
  return m;
}

/* ------------------------------------------------------------------ */
/* index scan                                                          */
/* ------------------------------------------------------------------ */

typedef struct rec_scan {
  int64_t t90;            /* continuous time of the last picture (90 kHz, from the first keyframe) */
  int64_t origin;         /* t90 at the first keyframe */
  int64_t prev_pts;
  int64_t last_step;
  int64_t pcr_off;        /* offset of the last PCR packet */
  int     have_origin;
  int     ndisc;
} rec_scan_t;

static void
rec_idx_add(whep_rec_t *r, int64_t off, int64_t koff, int64_t t_ms, int64_t pts)
{
  rec_idx_t *ni;

  tvh_mutex_lock(&r->r_mutex);
  if (r->r_nidx == r->r_idx_alloc) {
    int na = r->r_idx_alloc ? r->r_idx_alloc * 2 : 4096;

    ni = realloc(r->r_idx, (size_t)na * sizeof(*r->r_idx));
    if (ni == NULL) {                 /* out of memory: the index stops here */
      tvh_mutex_unlock(&r->r_mutex);
      return;
    }
    r->r_idx = ni;
    r->r_idx_alloc = na;
  }
  if (r->r_nidx && t_ms < r->r_idx[r->r_nidx - 1].t_ms)
    t_ms = r->r_idx[r->r_nidx - 1].t_ms;
  r->r_idx[r->r_nidx].off = off;
  r->r_idx[r->r_nidx].koff = koff;
  r->r_idx[r->r_nidx].t_ms = t_ms;
  r->r_idx[r->r_nidx].pts = pts;
  r->r_nidx++;
  tvh_mutex_unlock(&r->r_mutex);
}

static void
rec_scan_packets(whep_rec_t *r, rec_scan_t *s, const uint8_t *buf, size_t n, int64_t base)
{
  size_t i;

  for (i = 0; i + 188 <= n; i += 188) {
    const uint8_t *tsb = buf + i, *pl, *data;
    int pusi, pid, plen, rai, dlen;
    int64_t pcr, pts, step, off = base + i;

    if (tsb[0] != 0x47)
      continue;
    pid = ((tsb[1] & 0x1f) << 8) | tsb[2];
    if (pid != r->r_idx_pid && pid != r->r_pcr_pid)
      continue;
    rec_pes_info(tsb, &pusi, &pid, &pl, &plen, &rai, &pcr);
    if (pcr != PTS_UNSET && pid == r->r_pcr_pid)
      s->pcr_off = off;
    if (pid != r->r_idx_pid || !pusi || pl == NULL)
      continue;
    pts = rec_pes_pts(pl, plen, &data, &dlen);
    if (pts == PTS_UNSET)
      continue;
    if (s->prev_pts == PTS_UNSET) {
      s->t90 = 0;
    } else {
      step = rec_fold(pts - s->prev_pts);
      if (step >= -REC_DISC_BACK && step <= REC_DISC_FWD) {
        s->t90 += step;
        if (step > 0)
          s->last_step = step;
      } else {
        s->t90 += s->last_step > 0 ? s->last_step : 1800;
        s->ndisc++;
        tvhinfo(LS_WEBRTC, "whep: recording %s: timestamp discontinuity at byte %"PRId64
                " (step %"PRId64" ms removed)", r->r_uuid, off, step / 90);
      }
    }
    s->prev_pts = pts;
    {
      int key = r->r_idx_video ? (rai || (data && rec_is_key(r->r_vtype, data, dlen))) : 1;
      int64_t t_ms;

      if (key && !s->have_origin) {
        s->have_origin = 1;
        s->origin = s->t90;
        tvh_mutex_lock(&r->r_mutex);
        r->r_first_pts = pts;
        r->r_first_set = 1;
        tvh_mutex_unlock(&r->r_mutex);
      }
      if (s->have_origin) {
        t_ms = (s->t90 - s->origin) / 90;
        if (key) {
          int64_t o = s->pcr_off >= 0 && s->pcr_off <= off && off - s->pcr_off < 4 * 1024 * 1024 ?
                      s->pcr_off : off;
          /* audio only: one entry per second is enough */
          if (r->r_idx_video || r->r_nidx == 0 || t_ms - r->r_idx[r->r_nidx - 1].t_ms >= 1000)
            rec_idx_add(r, o, off, t_ms, pts);
        }
        tvh_mutex_lock(&r->r_mutex);
        if (t_ms + 40 > r->r_end_ms)
          r->r_end_ms = t_ms + 40;
        tvh_mutex_unlock(&r->r_mutex);
      }
    }
  }
}

static void
rec_background(int nice)
{
#ifdef SYS_gettid
  setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), nice);
#endif
#ifdef SYS_ioprio_set
  /* idle class: the scheduler (mq-deadline, bfq) serves it only when the reader of the playback
     has nothing pending; best effort level 7 got the same share as the reader there, its 4 MB reads
     held the reader's back by hundreds of ms on a busy disk (below real time, the release stalled) */
  syscall(SYS_ioprio_set, 1, 0, 3 << 13);
#endif
}

static void *
rec_scan_thread(void *aux)
{
  whep_rec_t *r = aux;
  rec_scan_t s;
  uint8_t *buf = malloc(REC_SCAN_BLOCK + 188);
  int *fd = rec_open(r), run = 1, busy = 1, full = 0;
  int64_t pos = 0, last_busy = 0;
  size_t have = 0;
  ssize_t n;
  int64_t t0 = getmonoclock();

  /* background work: low CPU and idle I/O priority, so it does not
     disturb recordings and live streams */
  rec_background(15);
  if (fd)
    rec_fadvise(r, fd, 0, 0);
  memset(&s, 0, sizeof(s));
  s.prev_pts = PTS_UNSET;
  s.pcr_off = -1;
  while (fd && buf && run) {
    n = rec_pread(r, fd, buf + have, REC_SCAN_BLOCK, pos + (int64_t)have);
    if (n < 0)
      break;
    if (n == 0) {
      int64_t now = getmonoclock();

      /* end of the file: done, or wait for more when the recording is in progress */
      if (now - last_busy > 1000000) {
        last_busy = now;
        if (r->r_ops && r->r_ops->busy) {
          int tries = 0;

          for (;;) {
            if (tvh_mutex_trylock(&global_lock) == 0) {
              busy = r->r_ops->busy(r->r_opaque);
              tvh_mutex_unlock(&global_lock);
              break;
            }
            if (++tries > 2000 || !r->r_scan_run)
              break;
            tvh_usleep(2000);
          }
        } else
          busy = 0;
      }
      if (!busy) {
        /* one more read, the file may have grown right before the state change */
        n = rec_pread(r, fd, buf + have, REC_SCAN_BLOCK, pos + (int64_t)have);
        if (n <= 0) {
          full = n == 0;
          break;
        }
      } else {
        tvh_mutex_lock(&r->r_mutex);
        tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + 250000);
        run = r->r_scan_run;
        tvh_mutex_unlock(&r->r_mutex);
        continue;
      }
    }
    n += have;
    /* the coarse map first (it lets a seek go anywhere at once): the scan waits for it, after
       the start of the file is indexed */
    if (!r->r_coarse_done && r->r_nidx > 0 && pos > 8 * 1024 * 1024) {
      int64_t w0 = getmonoclock();

      tvh_mutex_lock(&r->r_mutex);
      while (!r->r_coarse_done && r->r_scan_run && getmonoclock() - w0 < 10000000)
        tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + 100000);
      tvh_mutex_unlock(&r->r_mutex);
    }
    {
      size_t whole = (n / 188) * 188;

      rec_scan_packets(r, &s, buf, whole, pos);
      pos += whole;
      have = n - whole;
      memmove(buf, buf + whole, have);
    }
    tvh_mutex_lock(&r->r_mutex);
    r->r_scanned = pos;
    run = r->r_scan_run;
    tvh_cond_signal(&r->r_cond, 1);
    tvh_mutex_unlock(&r->r_mutex);
  }
  tvh_mutex_lock(&r->r_mutex);
  r->r_scan_done = 1;
  r->r_scan_full = full;
  r->r_scanned = pos;
  tvh_cond_signal(&r->r_cond, 1);
  tvh_mutex_unlock(&r->r_mutex);
  tvhinfo(LS_WEBRTC, "whep: recording %s: index %s: %d keyframes, %"PRId64" ms, %d discontinuities, "
          "scan %"PRId64" ms", r->r_uuid, full ? "complete" : "scan stopped", r->r_nidx, r->r_end_ms, s.ndisc,
          (getmonoclock() - t0) / 1000);
  rec_close(r, fd);
  free(buf);
  return NULL;
}

/* index entry at or before t_ms (r_mutex held), -1 if the index is empty */
static int
rec_idx_floor(whep_rec_t *r, int64_t t_ms)
{
  int lo = 0, hi = r->r_nidx - 1, mid, res = 0;

  if (r->r_nidx == 0)
    return -1;
  while (lo <= hi) {
    mid = (lo + hi) / 2;
    if (r->r_idx[mid].t_ms <= t_ms) {
      res = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return res;
}

/* the first index entry whose keyframe is at or behind the byte off (r_mutex held), -1 none (yet) */
static int
rec_idx_after(whep_rec_t *r, int64_t off)
{
  int lo = 0, hi = r->r_nidx - 1, mid, res = -1;

  while (lo <= hi) {
    mid = (lo + hi) / 2;
    if (r->r_idx[mid].koff >= off) {
      res = mid;
      hi = mid - 1;
    } else {
      lo = mid + 1;
    }
  }
  return res;
}

/* ------------------------------------------------------------------ */
/* coarse time map and direct locate (seeks beyond the scanned index)  */
/* ------------------------------------------------------------------ */

/* the first video PES (with PTS) in buf[0..n): its byte offset in *off */
static int64_t
rec_probe_pts(whep_rec_t *r, const uint8_t *buf, size_t n, int64_t base, int64_t *off)
{
  size_t i, a = 0;

  for (a = 0; a < 188 && a + 188 * 3 <= n; a++)
    if (buf[a] == 0x47 && buf[a + 188] == 0x47 && buf[a + 376] == 0x47)
      break;
  if (a >= 188)
    return PTS_UNSET;
  for (i = a; i + 188 <= n; i += 188) {
    const uint8_t *tsb = buf + i, *pl, *data;
    int pusi, pid, plen, rai, dlen;
    int64_t pcr, pts;

    if (tsb[0] != 0x47 || (((tsb[1] & 0x1f) << 8) | tsb[2]) != r->r_idx_pid)
      continue;
    rec_pes_info(tsb, &pusi, &pid, &pl, &plen, &rai, &pcr);
    if (!pusi || pl == NULL)
      continue;
    pts = rec_pes_pts(pl, plen, &data, &dlen);
    if (pts != PTS_UNSET) {
      *off = base + i;
      return pts;
    }
  }
  return PTS_UNSET;
}

/* time (ms, index axis) of coarse probe k; r_mutex held, r_first_set */
static int64_t
rec_cp_ms(whep_rec_t *r, int k)
{
  return (r->r_cp[k].cum + rec_fold(r->r_cp[0].pts - r->r_first_pts)) / 90;
}

static int
rec_cmp_i64(const void *a, const void *b)
{
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;

  return x < y ? -1 : x > y;
}

/* continuous PTS advance (90 kHz, jumps removed like the scan does) between two probes */
static int
rec_seg_dp(whep_rec_t *r, const int *fd, int64_t from, int64_t to, int64_t pts_from, int64_t *dp)
{
  uint8_t *buf = malloc(REC_SCAN_BLOCK + 188);
  int64_t pos = (from / 188) * 188, have = 0, prev = pts_from, sum = 0, last_step = 0;
  int done = 0;
  ssize_t n;

  if (buf == NULL)
    return -1;
  while (!done && pos <= to && r->r_scan_run) {
    size_t i, whole;

    n = rec_pread(r, fd, buf + have, REC_SCAN_BLOCK, pos + have);
    if (n <= 0)
      break;
    n += have;
    whole = (n / 188) * 188;
    for (i = 0; i + 188 <= whole; i += 188) {
      const uint8_t *tsb = buf + i, *pl, *data;
      int pusi, pid, plen, rai;
      int64_t pcr, pts, step;

      if (tsb[0] != 0x47 || (((tsb[1] & 0x1f) << 8) | tsb[2]) != r->r_idx_pid)
        continue;
      rec_pes_info(tsb, &pusi, &pid, &pl, &plen, &rai, &pcr);
      if (!pusi || pl == NULL || (pts = rec_pes_pts(pl, plen, &data, &(int){0})) == PTS_UNSET)
        continue;
      step = rec_fold(pts - prev);
      if (step >= -REC_DISC_BACK && step <= REC_DISC_FWD) {
        sum += step;
        if (step > 0)
          last_step = step;
      } else {
        sum += last_step > 0 ? last_step : 1800;
      }
      prev = pts;
      if (pos + (int64_t)i >= to) {
        done = 1;
        break;
      }
    }
    have = n - whole;
    if (have)
      memmove(buf, buf + whole, have);
    pos += whole;
  }
  free(buf);
  if (!done)
    return -1;
  *dp = sum;
  return 0;
}

static void *
rec_coarse_thread(void *aux)
{
  whep_rec_t *r = aux;
  int *fd = rec_open(r), n = 0, alloc = 0, i, ok;
  struct rec_cpt *cp = NULL;
  uint8_t *buf = malloc(REC_COARSE_WIN);
  int64_t size = 0, off, t0 = getmonoclock(), *rate = NULL, med = 0;
  int64_t step;
  int nseg = 0;

  rec_background(10);
  if (fd == NULL || buf == NULL || (size = rec_size(r, fd)) < 0)
    goto done;
  /* a recording in progress: the map covers the bytes there now, the scan follows the file */
  step = MAX(REC_COARSE_STEP, ((size / 150) / 188) * 188);
  for (off = 0; off < size; off += step)
    rec_fadvise(r, fd, off, REC_COARSE_WIN);   /* the disk works on all probes at once */
  for (off = 0; off < size && r->r_scan_run; off += step) {
    int64_t po = off, pts;
    ssize_t rn = rec_pread(r, fd, buf, REC_COARSE_WIN, off);

    if (rn <= 0)
      break;
    pts = rec_probe_pts(r, buf, rn, off, &po);
    if (pts == PTS_UNSET)
      continue;
    if (n == alloc) {
      struct rec_cpt *ncp = realloc(cp, (alloc ? alloc * 2 : 256) * sizeof(*cp));

      if (ncp == NULL)
        goto done;
      cp = ncp;
      alloc = alloc ? alloc * 2 : 256;
    }
    cp[n].off = po;
    cp[n].pts = pts;
    cp[n].cum = 0;
    n++;
  }
  /* a probe at the very end (the duration) */
  if (size > REC_COARSE_WIN && r->r_scan_run) {
    int64_t po, pts, o2 = ((size - REC_COARSE_WIN) / 188) * 188;
    ssize_t rn = rec_pread(r, fd, buf, REC_COARSE_WIN, o2);

    pts = rn > 0 ? rec_probe_pts(r, buf, rn, o2, &po) : PTS_UNSET;
    if (pts != PTS_UNSET && n && po > cp[n - 1].off) {
      if (n == alloc) {
        struct rec_cpt *ncp = realloc(cp, (alloc ? alloc * 2 : 256) * sizeof(*cp));

        if (ncp == NULL)
          goto done;
        cp = ncp;
        alloc = alloc ? alloc * 2 : 256;
      }
      cp[n].off = po;
      cp[n].pts = pts;
      cp[n].cum = 0;
      n++;
    }
  }
  if (n < 2)
    goto done;
  /* the typical rate (PTS ticks per byte); steps off it by far are suspected PTS jumps */
  rate = malloc(n * sizeof(*rate));
  if (rate == NULL)
    goto done;
  for (i = 1, ok = 0; i < n; i++) {
    int64_t dp = rec_fold(cp[i].pts - cp[i - 1].pts), db = cp[i].off - cp[i - 1].off;

    if (dp > 0 && db > 0)
      rate[ok++] = dp * 1000000 / db;
  }
  if (ok < 1)
    goto done;
  qsort(rate, ok, sizeof(*rate), rec_cmp_i64);
  med = rate[ok / 2];
  cp[0].cum = 0;
  /* published at once: the probes become usable one after the other */
  tvh_mutex_lock(&r->r_mutex);
  r->r_cp = cp;
  r->r_ncp = n;
  r->r_ncp_ok = 1;
  r->r_cp_rate = med;
  r->r_fsize = size;
  r->r_coarse_use = 1;
  tvh_mutex_unlock(&r->r_mutex);
  for (i = 1; i < n; i++) {
    int64_t dp = rec_fold(cp[i].pts - cp[i - 1].pts), db = cp[i].off - cp[i - 1].off;
    int64_t rt = db > 0 ? dp * 1000000 / db : 0;

    if (dp <= 0 || rt * 5 < med * 2 || rt * 2 > med * 5 ||
        rec_file_at(r, cp[i - 1].off) != rec_file_at(r, cp[i].off)) {
      /* a PTS jump in between (ad break, the start of the next file): the continuous advance from
         the segment itself */
      if (getmonoclock() - t0 > 120000000 || rec_seg_dp(r, fd, cp[i - 1].off, cp[i].off, cp[i - 1].pts, &dp))
        break;
      nseg++;
    }
    cp[i].cum = cp[i - 1].cum + dp;
    tvh_mutex_lock(&r->r_mutex);
    r->r_ncp_ok = i + 1;
    tvh_cond_signal(&r->r_cond, 1);
    tvh_mutex_unlock(&r->r_mutex);
  }
  cp = NULL;
  tvhinfo(LS_WEBRTC, "whep: recording %s: coarse time map: %d probes, %d usable%s, %d jump segments scanned, %"PRId64" ms",
          r->r_uuid, n, i, i < n ? " (more PTS jumps behind, the scan decides there)" : "", nseg,
          (getmonoclock() - t0) / 1000);
done:
  free(rate);
  free(cp);
  free(buf);
  rec_close(r, fd);
  tvh_mutex_lock(&r->r_mutex);
  r->r_coarse_done = 1;
  tvh_cond_signal(&r->r_cond, 1);
  tvh_mutex_unlock(&r->r_mutex);
  return NULL;
}

/* the duration the coarse map allows to tell (r_mutex held) */
static int64_t
rec_coarse_end(whep_rec_t *r)
{
  if (!r->r_coarse_use || !r->r_first_set || r->r_ncp_ok < r->r_ncp || r->r_ncp < 2)
    return 0;
  return rec_cp_ms(r, r->r_ncp - 1);
}

/* how far rec_resolve() locates without the scan: the index, then the trusted map (r_mutex held, r_nidx > 0) */
static int64_t
rec_known_max(whep_rec_t *r)
{
  int64_t tmax = r->r_idx[r->r_nidx - 1].t_ms;

  if (r->r_coarse_use && r->r_first_set && r->r_ncp_ok > 1 && rec_cp_ms(r, r->r_ncp_ok - 2) > tmax)
    tmax = rec_cp_ms(r, r->r_ncp_ok - 2);
  return tmax;
}

/* reader: the seek it works on is too late to move it (its answer would come after the timeout) */
static int
rec_seek_late(const whep_rec_t *r)
{
  return r->r_seek_until && getmonoclock() >= r->r_seek_until;
}

/*
 * Keyframe at or before t_ms (after: the first one at or after it) found directly in the
 * file between the bytes from and to, from a point of known time t_k and PTS pts_k. The
 * offset of a keyframe is that of the last PCR packet before it, like in the index. 0 when found.
 */
static int
rec_locate_from(whep_rec_t *r, const int *fd, int64_t from, int64_t to, int64_t t_k, int64_t pts_k,
                int64_t t_ms, int after, rec_idx_t *e)
{
  uint8_t *buf = malloc(REC_SCAN_BLOCK + 188);
  int64_t pos, pcr_off = -1, have = 0, prev, t90 = 0, last_step = 0;
  int found = 0, stop = 0;
  ssize_t n;

  if (buf == NULL)
    return -1;
  from = (from / 188) * 188;
  pos = from;
  prev = pts_k;
  while (!stop && pos < to && r->r_run && !rec_seek_late(r)) {
    size_t i, whole;

    n = rec_pread(r, fd, buf + have, REC_SCAN_BLOCK, pos + have);
    if (n <= 0)
      break;
    n += have;
    whole = (n / 188) * 188;
    for (i = 0; i + 188 <= whole; i += 188) {
      const uint8_t *tsb = buf + i, *pl, *data;
      int pusi, pid, plen, rai, dlen;
      int64_t pcr, pts, t, off = pos + i;

      if (tsb[0] != 0x47)
        continue;
      pid = ((tsb[1] & 0x1f) << 8) | tsb[2];
      if (pid != r->r_idx_pid && pid != r->r_pcr_pid)
        continue;
      rec_pes_info(tsb, &pusi, &pid, &pl, &plen, &rai, &pcr);
      if (pcr != PTS_UNSET && pid == r->r_pcr_pid)
        pcr_off = off;
      if (pid != r->r_idx_pid || !pusi || pl == NULL)
        continue;
      pts = rec_pes_pts(pl, plen, &data, &dlen);
      if (pts == PTS_UNSET)
        continue;
      {
        int64_t step = rec_fold(pts - prev);

        if (step >= -REC_DISC_BACK && step <= REC_DISC_FWD) {
          t90 += step;
          if (step > 0)
            last_step = step;
        } else {
          t90 += last_step > 0 ? last_step : 1800;     /* as the scan and tsfix do */
        }
        prev = pts;
      }
      t = t_k + t90 / 90;
      if (t > t_ms && !after) {
        stop = 1;
        break;
      }
      if ((!after || t >= t_ms) && pcr_off >= 0 && off - pcr_off < 4 * 1024 * 1024 &&
          (r->r_idx_video ? (rai || (data && rec_is_key(r->r_vtype, data, dlen))) : 1)) {
        e->off = pcr_off;
        e->koff = off;
        e->t_ms = t;
        e->pts = pts;
        found = 1;
        if (after) {
          stop = 1;
          break;
        }
      }
    }
    have = n - whole;
    if (have)
      memmove(buf, buf + whole, have);
    pos += whole;
  }
  free(buf);
  return found ? 0 : -1;
}

/* keyframe at or before t_ms from the coarse probe k (time known) forward to the next one */
static int
rec_locate_in(whep_rec_t *r, const int *fd, int k, int64_t t_ms, rec_idx_t *e)
{
  int64_t t_k, pts_k, from, to;

  tvh_mutex_lock(&r->r_mutex);
  t_k = rec_cp_ms(r, k);
  pts_k = r->r_cp[k].pts;
  from = r->r_cp[k].off;
  to = k + 1 < r->r_ncp ? r->r_cp[k + 1].off : r->r_fsize;
  tvh_mutex_unlock(&r->r_mutex);
  return rec_locate_from(r, fd, from, to, t_k, pts_k, t_ms, 0, e);
}

/*
 * The start point for t_ms: from the index when it reaches that far, else directly from the
 * file by the coarse map; else wait (limited) for the scan. 0 on success.
 */
static int
rec_resolve(whep_rec_t *r, const int *fd, int64_t t_ms, rec_idx_t *e)
{
  int64_t t0 = getmonoclock();
  int k, i, capped = 0;

  tvh_mutex_lock(&r->r_mutex);
  for (;;) {
    if (r->r_nidx == 0 && !r->r_scan_done && r->r_run) {
      tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + 100000);
      continue;
    }
    if (r->r_nidx == 0) {
      tvh_mutex_unlock(&r->r_mutex);
      return -1;
    }
    /* an index stopped by a read error covers its part only: beyond it the map is tried first */
    if (r->r_scan_full || t_ms <= r->r_idx[r->r_nidx - 1].t_ms) {
      *e = r->r_idx[rec_idx_floor(r, t_ms)];
      tvh_mutex_unlock(&r->r_mutex);
      return 0;
    }
    /* beyond the scanned part: the map */
    if (r->r_coarse_use && r->r_first_set) {
      for (k = r->r_ncp_ok - 1; k >= 0 && rec_cp_ms(r, k) > t_ms; k--)
        ;
      /* the segment of probe k must be on the trusted axis (probe k+1 trusted or the file end) */
      if (k >= 0 && (k + 1 < r->r_ncp_ok || (r->r_ncp_ok == r->r_ncp && k == r->r_ncp - 1))) {
        tvh_mutex_unlock(&r->r_mutex);
        for (i = k; i >= 0 && i >= k - 2; i--)
          if (rec_locate_in(r, fd, i, t_ms, e) == 0) {
            int64_t dur = (getmonoclock() - t0) / 1000;

            tvhinfo(LS_WEBRTC, "whep: recording %s: located %"PRId64" ms directly at byte %"PRId64
                    " (key at %"PRId64" ms, scan not there yet) in %"PRId64" ms",
                    r->r_uuid, t_ms, e->off, e->t_ms, dur);
            return 0;
          }
        tvh_mutex_lock(&r->r_mutex);
      }
    }
    /* no way around the scan: wait for it (the client waits for the reply: not for long) */
    if (getmonoclock() - t0 > REC_WAIT_SCAN_MAX || !r->r_run || r->r_scan_done) {
      int64_t tmax = rec_known_max(r);

      if (capped || t_ms <= tmax || !r->r_run) {
        *e = r->r_idx[rec_idx_floor(r, t_ms)];
        tvh_mutex_unlock(&r->r_mutex);
        tvhwarn(LS_WEBRTC, "whep: recording %s: seek to %"PRId64" ms: the time map is only known up to "
                "%"PRId64" ms (PTS jumps, index scan running), landing before", r->r_uuid, t_ms, tmax);
        return 0;
      }
      tvhwarn(LS_WEBRTC, "whep: recording %s: seek to %"PRId64" ms: the time map is only known up to "
              "%"PRId64" ms (PTS jumps, index scan running), landing there", r->r_uuid, t_ms, tmax);
      t_ms = tmax;
      capped = 1;
      continue;
    }
    tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + 100000);
  }
}

/* ------------------------------------------------------------------ */
/* pacer queue (the sink of the profile chain)                         */
/* ------------------------------------------------------------------ */

static void
rec_q_clear(whep_rec_t *r)
{
  rec_item_t *ri;

  while ((ri = TAILQ_FIRST(&r->r_q)) != NULL) {
    TAILQ_REMOVE(&r->r_q, ri, ri_link);
    streaming_msg_free(ri->ri_sm);
    free(ri);
  }
  r->r_q_vmax = r->r_q_amax = PTS_UNSET;
}

static void
rec_segment_reset(whep_rec_t *r)
{
  rec_q_clear(r);
  r->r_have_key = 0;
  r->r_played = 0;
  r->r_clock = 0;
  r->r_have_off = 0;
  r->r_raw_first = PTS_UNSET;
  r->r_noav = 0;
}

/* r_mutex held: the play clock follows the video (else the sound) */
static int
rec_vclock(const whep_rec_t *r)
{
  return r->r_idx_video && !r->r_out_novideo;
}

/* the output of the profile chain has a video stream (globalheaders did not disable it) */
static int
rec_start_has_video(const streaming_start_t *ss)
{
  int i;

  for (i = 0; i < ss->ss_num_components; i++)
    if (SCT_ISVIDEO(ss->ss_components[i].es_type) && !ss->ss_components[i].ssc_disabled)
      return 1;
  return 0;
}

static void
rec_sink_input(void *opaque, streaming_message_t *sm)
{
  whep_rec_t *r = opaque;
  th_pkt_t *pkt;
  rec_item_t *ri, *it;
  int video, anc;

  switch (sm->sm_type) {
  case SMT_START: {
    int first, novideo = !rec_start_has_video(sm->sm_data);

    tvh_mutex_lock(&r->r_mutex);
    first = !r->r_sent_start;
    r->r_sent_start = 1;
    if (novideo && r->r_idx_video && !r->r_out_novideo)
      tvhinfo(LS_WEBRTC, "whep: recording %s: the profile has no video, the sound runs the clock", r->r_uuid);
    r->r_out_novideo = novideo;
    tvh_mutex_unlock(&r->r_mutex);
    if (first && r->r_out)
      streaming_target_deliver(r->r_out, sm);       /* the start of the stream */
    else
      streaming_msg_free(sm);                       /* restart after a seek */
    return;
  }
  case SMT_PACKET:
    break;
  case SMT_STOP:
    /* the chain is flushed (end of the file): everything it had is in the queue */
    tvh_mutex_lock(&r->r_mutex);
    r->r_drained = 1;
    tvh_cond_signal(&r->r_cond, 1);
    tvh_mutex_unlock(&r->r_mutex);
    streaming_msg_free(sm);
    return;
  default:
    streaming_msg_free(sm);
    return;
  }
  pkt = sm->sm_data;
  anc = pkt->pkt_type == SCT_DVBSUB || pkt->pkt_type == SCT_TELETEXT || pkt->pkt_type == SCT_HBBTV;
  if (pkt->pkt_payload == NULL || pkt->pkt_err ||
      !(SCT_ISVIDEO(pkt->pkt_type) || SCT_ISAUDIO(pkt->pkt_type) || anc) ||
      (pkt->pkt_dts == PTS_UNSET && (!anc || pkt->pkt_pts == PTS_UNSET))) {
    streaming_msg_free(sm);
    return;
  }
  video = SCT_ISVIDEO(pkt->pkt_type);
  tvh_mutex_lock(&r->r_mutex);
  if (!r->r_run) {
    /* stopped: the queue was cleared, an asynchronous chain (transcoder) may still deliver */
    tvh_mutex_unlock(&r->r_mutex);
    streaming_msg_free(sm);
    return;
  }
  if (anc) {
    /* only at normal speed, after the clock was started by the picture and sound */
    if (!r->r_have_key || r->r_trick || r->r_speed != 100) {
      tvh_mutex_unlock(&r->r_mutex);
      streaming_msg_free(sm);
      return;
    }
  }
  if (r->r_trick && video && pkt->v.pkt_frametype != PKT_I_FRAME) {
    tvh_mutex_unlock(&r->r_mutex);          /* trick play: only the keyframe (the others complete the chain) */
    streaming_msg_free(sm);
    return;
  }
  if (!r->r_have_key) {
    if (video && pkt->v.pkt_frametype == PKT_I_FRAME) {
      r->r_have_key = 1;
      r->r_key_dts = pkt->pkt_pts != PTS_UNSET ? pkt->pkt_pts : pkt->pkt_dts;
      r->r_key_wall = getmonoclock();
      /* the keyframe is at the time of the index entry the reader started at */
      r->r_off = r->r_seg_t_ms * 90 - r->r_key_dts;
      r->r_have_off = 1;
      r->r_d0 = r->r_kd0 = pkt->pkt_dts;
    } else if (video && r->r_idx_video) {
      tvh_mutex_unlock(&r->r_mutex);
      streaming_msg_free(sm);                       /* before the first keyframe */
      return;
    } else if (!video && !rec_vclock(r)) {
      r->r_have_key = 1;
      r->r_key_dts = pkt->pkt_dts;
      r->r_key_wall = getmonoclock();
      r->r_off = r->r_seg_t_ms * 90 - pkt->pkt_dts;
      r->r_have_off = 1;
      r->r_d0 = r->r_kd0 = pkt->pkt_dts;
    }
  }
  ri = tvh_malloc(sizeof(*ri));
  ri->ri_sm = sm;
  ri->ri_dts = pkt->pkt_dts != PTS_UNSET ? pkt->pkt_dts : pkt->pkt_pts;
  ri->ri_video = video;
  ri->ri_anc = anc;
  /* sorted by DTS, nearly sorted on arrival */
  for (it = TAILQ_LAST(&r->r_q, rec_q_head); it && it->ri_dts > ri->ri_dts;
       it = TAILQ_PREV(it, rec_q_head, ri_link))
    ;
  if (it)
    TAILQ_INSERT_AFTER(&r->r_q, it, ri, ri_link);
  else
    TAILQ_INSERT_HEAD(&r->r_q, ri, ri_link);
  if (!anc)
    r->r_noav = 0;
  if (anc) {
    /* does not move the clock reference */
  } else if (video) {
    if (r->r_q_vmax == PTS_UNSET || pkt->pkt_dts > r->r_q_vmax)
      r->r_q_vmax = pkt->pkt_dts;
  } else if (r->r_q_amax == PTS_UNSET || pkt->pkt_dts > r->r_q_amax) {
    r->r_q_amax = pkt->pkt_dts;
  }
  tvh_cond_signal(&r->r_cond, 1);
  tvh_mutex_unlock(&r->r_mutex);
}

static htsmsg_t *
rec_sink_info(void *opaque, htsmsg_t *list)
{
  htsmsg_add_str(list, NULL, "whep recording pacer");
  return list;
}

static streaming_ops_t rec_sink_ops = {
  .st_cb   = rec_sink_input,
  .st_info = rec_sink_info,
};

streaming_target_t *
whep_rec_sink(whep_rec_t *r)
{
  streaming_target_init(&r->r_sink, &rec_sink_ops, r, 0);
  return &r->r_sink;
}

/* ------------------------------------------------------------------ */
/* reader                                                              */
/* ------------------------------------------------------------------ */

static streaming_start_t *
rec_build_start(whep_rec_t *r, int video_only)
{
  streaming_start_t *ss = elementary_stream_build_start(&r->r_svc->s_components);
  int i, n = 0;

  if (video_only) {
    for (i = 0; i < ss->ss_num_components; i++)
      if (ss->ss_components[i].es_pid == r->r_vpid)
        ss->ss_components[n++] = ss->ss_components[i];
    ss->ss_num_components = n;
  }
  return ss;
}

static void
rec_send_start(whep_rec_t *r, int video_only)
{
  streaming_target_deliver(r->r_parser,
                           streaming_msg_create_data(SMT_START, rec_build_start(r, video_only)));
}

/* TS packets into the parser; handles the parser restart request (new stream parameters) */
static void
rec_feed(whep_rec_t *r, const uint8_t *data, size_t len)
{
  if (len == 0)
    return;
  atomic_add_u64(&r->r_fed, len);
  streaming_target_deliver(r->r_parser,
                           streaming_msg_create_data(SMT_MPEGTS, pktbuf_alloc(data, len)));
  if (atomic_get(&r->r_svc->s_pending_restart) == 1) {
    atomic_set(&r->r_svc->s_pending_restart, 0);
    rec_send_start(r, r->r_trick);
  }
}

static void
rec_deliver_msg(whep_rec_t *r, streaming_message_t *sm)
{
  if (r->r_out)
    streaming_target_deliver(r->r_out, sm);
  else
    streaming_msg_free(sm);
}

static void
rec_status(whep_rec_t *r)
{
  timeshift_status_t *st = tvh_calloc(1, sizeof(*st));

  st->pts_start = 0;
  st->pts_end = whep_rec_duration(r) * 90;
  rec_deliver_msg(r, streaming_msg_create_data(SMT_TIMESHIFT_STATUS, st));
}

/*
 * Releases the packets which are due. r_mutex is held, it is dropped while
 * a packet is delivered. Returns the wall clock time of the next packet (0 none).
 */
static int64_t
rec_release(whep_rec_t *r, int64_t now)
{
  rec_item_t *ri;
  th_pkt_t *p, *n;
  streaming_message_t *sm;
  int64_t due, off;
  int vclk;

  if (!r->r_have_key || (r->r_speed == 0 && !r->r_trick))
    return 0;
  if (!r->r_clock) {
    int ready = r->r_trick || r->r_naudio == 0 ||
                (r->r_q_amax != PTS_UNSET && r->r_q_amax >= r->r_kd0) ||
                now - r->r_key_wall > REC_PREBUF_WAIT;
    if (!ready)
      return 0;
    r->r_clock = 1;
    r->r_w0 = now + 10000;
  }
  while ((ri = TAILQ_FIRST(&r->r_q)) != NULL) {
    /* audio from before the first picture (DVB mux: the audio is ahead of the video by the video lead) */
    while (ri && !r->r_trick && !ri->ri_video && ri->ri_dts < r->r_kd0 && rec_vclock(r)) {
      rec_item_t *next = TAILQ_NEXT(ri, ri_link);

      TAILQ_REMOVE(&r->r_q, ri, ri_link);
      streaming_msg_free(ri->ri_sm);
      free(ri);
      ri = next;
    }
    if (ri == NULL)
      break;
    due = r->r_trick ? 0 : r->r_w0 + (ri->ri_dts - r->r_d0) * 1000000LL / 90000 * 100 / MAX(r->r_speed, 1);
    if (due > now)
      return due;
    TAILQ_REMOVE(&r->r_q, ri, ri_link);
    off = r->r_off;
    vclk = rec_vclock(r);
    tvh_mutex_unlock(&r->r_mutex);
    p = ri->ri_sm->sm_data;
    n = pkt_copy_shallow(p);
    if (n->pkt_pts != PTS_UNSET)
      n->pkt_pts += off;
    if (n->pkt_dts != PTS_UNSET)
      n->pkt_dts += off;
    sm = streaming_msg_create_pkt(n);
    pkt_ref_dec(n);
    if (ri->ri_video || (!vclk && !ri->ri_anc)) {
      int64_t t = (n->pkt_pts != PTS_UNSET ? n->pkt_pts : n->pkt_dts) / 90;
      tvh_mutex_lock(&r->r_mutex);
      r->r_pos_ms = t;
      if (!r->r_played) {
        r->r_fed0 = atomic_get_u64(&r->r_fed);
        r->r_fed_t0 = t;
      }
      r->r_played = r->r_ever_played = 1;
      tvh_mutex_unlock(&r->r_mutex);
    }
    rec_deliver_msg(r, sm);
    streaming_msg_free(ri->ri_sm);
    free(ri);
    tvh_mutex_lock(&r->r_mutex);
    if (!r->r_run)
      return 0;
  }
  return 0;
}

/* the play clock position (dts domain) at wall time now */
static int64_t
rec_clock_dts(whep_rec_t *r, int64_t now)
{
  if (!r->r_clock)
    return r->r_d0;
  return r->r_d0 + (now - r->r_w0) * 90 / 1000 * MAX(r->r_speed, 0) / 100;
}

/* us of data queued ahead of the play clock, up to the dts qmax; r_mutex must be held */
static int64_t
rec_ahead(whep_rec_t *r, int64_t qmax, int64_t now)
{
  if (!r->r_have_key || qmax == PTS_UNSET)
    return 0;
  if (!r->r_clock)
    return (qmax - r->r_d0) * 100 / 9;
  return (qmax - rec_clock_dts(r, now)) * 100 / 9 * 100 / MAX(r->r_speed, 100);
}

/*
 * Moves the reader to the index entry i: new chain state, new segment.
 * r_mutex is not held.
 */
static int
rec_goto_e(whep_rec_t *r, const rec_idx_t *ep, int i, const int *fd, int64_t *fpos, int trick, int send_skip)
{
  rec_idx_t e = *ep;
  int64_t end;
  int late = 0, k = -1;

  tvh_mutex_lock(&r->r_mutex);
  end = rec_end(r);
  tvh_mutex_unlock(&r->r_mutex);

  if (send_skip && rec_seek_late(r)) {
    /* the session has answered "timeout" (or is about to): the reader stays where it is */
    streaming_skip_t *sk = tvh_calloc(1, sizeof(*sk));

    tvhwarn(LS_WEBRTC, "whep: recording %s: the seek took too long, it is not done", r->r_uuid);
    sk->type = SMT_SKIP_ERROR;
    rec_deliver_msg(r, streaming_msg_create_data(SMT_SKIP, sk));
    return -1;
  }
  if (!r->r_sync_chain && r->r_ops && r->r_ops->rebuild && r->r_sent_start) {
    /* asynchronous chain (transcoder): a new one, so that no old picture is left in it */
    int tries = 0;

    for (;;) {
      if (tvh_mutex_trylock(&global_lock) == 0) {
        streaming_target_t *c = r->r_ops->rebuild(r->r_opaque);

        if (c) {
          parser_destroy(r->r_parser);
          r->r_chain = c;
          r->r_parser = parser_create(c, &r->r_sub);
        } else {
          tvherror(LS_WEBRTC, "whep: recording %s: unable to recreate the profile chain", r->r_uuid);
          tvh_mutex_lock(&r->r_mutex);
          r->r_run = 0;
          tvh_mutex_unlock(&r->r_mutex);
        }
        tvh_mutex_unlock(&global_lock);
        if (c == NULL) {
          /* the old chain is closed: neither a start nor a confirmed seek, and the reader ends */
          if (send_skip) {
            streaming_skip_t *sk = tvh_calloc(1, sizeof(*sk));

            sk->type = SMT_SKIP_ERROR;
            rec_deliver_msg(r, streaming_msg_create_data(SMT_SKIP, sk));
          }
          /* a terminal error: the session releases the subscription */
          rec_deliver_msg(r, streaming_msg_create_code(SMT_NOSTART, SM_CODE_NO_INPUT));
          return -1;
        }
        break;
      }
      if (++tries > 5000 || !r->r_run || (send_skip && rec_seek_late(r))) {
        /* not rebuilt: the old chain and position stay; a teardown needs no answer */
        if (r->r_run) {
          tvhwarn(LS_WEBRTC, "whep: recording %s: the profile chain is busy, the seek is not done", r->r_uuid);
          if (send_skip) {
            streaming_skip_t *sk = tvh_calloc(1, sizeof(*sk));

            sk->type = SMT_SKIP_ERROR;
            rec_deliver_msg(r, streaming_msg_create_data(SMT_SKIP, sk));
          }
        }
        return -1;
      }
      tvh_usleep(2000);
    }
    /* rebuilt after the deadline: the new chain starts where playback is, the seek is not done */
    late = send_skip && rec_seek_late(r);
  }
  tvh_mutex_lock(&r->r_mutex);
  if (late) {
    /* the keyframe at or after the playback position, where the index reaches it; else by the map */
    k = rec_idx_floor(r, r->r_pos_ms);
    if (k >= 0 && r->r_idx[k].t_ms < r->r_pos_ms)
      k = k + 1 < r->r_nidx ? k + 1 : -1;
    if (k >= 0) {
      e = r->r_idx[k];
      i = k;
    } else {
      rec_idx_t c;
      int64_t pos_ms = r->r_pos_ms, fsize = r->r_fsize;

      tvh_mutex_unlock(&r->r_mutex);
      r->r_seek_until = 0;          /* already answered: the locate may take its time */
      if (rec_resolve(r, fd, pos_ms, &c) == 0) {
        rec_idx_t f;

        /* rec_resolve() lands at or before: on from there to the keyframe at or after; without
           one that keyframe (replays at most what lies between it and the playback position) */
        if (c.t_ms < pos_ms &&
            rec_locate_from(r, fd, c.off, MIN(fsize, c.off + 2 * REC_COARSE_STEP),
                            c.t_ms, c.pts, pos_ms, 1, &f) == 0)
          c = f;
        e = c;
        tvh_mutex_lock(&r->r_mutex);
      } else {
        /* not located: the indexed keyframe at or before the playback position */
        tvh_mutex_lock(&r->r_mutex);
        k = rec_idx_floor(r, pos_ms);
        if (k >= 0) {
          e = r->r_idx[k];
        } else {
          /* nothing indexed yet: on from the read position, the chain starts at the next keyframe */
          e.off = e.koff = *fpos;
          e.t_ms = pos_ms;
          e.pts = PTS_UNSET;
        }
      }
      i = rec_idx_floor(r, e.t_ms);
    }
  }
  rec_segment_reset(r);
  r->r_seg_t_ms = e.t_ms;
  r->r_seg_pts = e.pts;
  r->r_pos_ms = e.t_ms;
  r->r_trick = trick;
  tvh_mutex_unlock(&r->r_mutex);
  tvhinfo(LS_WEBRTC, "whep: recording %s: goto entry %d: offset %"PRId64" time %"PRId64" ms pts %"PRId64" (index %d entries, %"PRId64" ms)",
          r->r_uuid, i, e.off, e.t_ms, e.pts, r->r_nidx, end);
  *fpos = e.off;
  rec_send_start(r, trick);
  if (late) {
    streaming_skip_t *sk = tvh_calloc(1, sizeof(*sk));

    tvhwarn(LS_WEBRTC, "whep: recording %s: the seek took too long, it is not done", r->r_uuid);
    sk->type = SMT_SKIP_ERROR;
    rec_deliver_msg(r, streaming_msg_create_data(SMT_SKIP, sk));
  } else if (send_skip) {
    streaming_skip_t *sk = tvh_calloc(1, sizeof(*sk));

    sk->type = SMT_SKIP_ABS_TIME;
    sk->time = e.t_ms * 90;
    sk->timeshift.pts_start = 0;
    sk->timeshift.pts_end = end * 90;
    rec_deliver_msg(r, streaming_msg_create_data(SMT_SKIP, sk));
  }
  return 0;
}

/* to the time t_ms (index, else directly from the file); returns the index entry at or before it,
 * -1 if the reader did not move */
static int
rec_goto_t(whep_rec_t *r, const int *fd, int64_t t_ms, int64_t *fpos, int trick, int send_skip)
{
  rec_idx_t e;
  int i;

  if (rec_resolve(r, fd, t_ms, &e))
    return 0;
  tvh_mutex_lock(&r->r_mutex);
  i = rec_idx_floor(r, e.t_ms);
  tvh_mutex_unlock(&r->r_mutex);
  if (rec_goto_e(r, &e, i, fd, fpos, trick, send_skip))
    return -1;
  return i < 0 ? 0 : i;
}

/* the keyframe at index entry i (only the video of its picture) into the parser */
static void
rec_trick_frame(whep_rec_t *r, const int *fd, const rec_idx_t *e)
{
  uint8_t buf[188 * 256], *out = NULL;
  size_t on = 0, osz = 0;
  rec_split_t sp = { 0 };
  int npusi = 0, i, done = 0;
  int64_t pos = e->off;

  while (!done && r->r_run) {
    ssize_t n = rec_pread(r, fd, buf, sizeof(buf), pos);

    if (n < 188)
      break;
    for (i = 0; i + 188 <= n && !done; i += 188) {
      const uint8_t *tsb = buf + i;
      int pid = ((tsb[1] & 0x1f) << 8) | tsb[2];

      if (tsb[0] != 0x47)
        continue;
      if (pid != r->r_vpid && pid != r->r_pcr_pid)
        continue;
      /* counted from the keyframe (the PCR before it is pre-roll): the keyframe and the two
         pictures after it, the globalheaders need a time span to start */
      if (pid == r->r_vpid && (tsb[1] & 0x40) && pos + i >= e->koff && ++npusi > 3)
        done = 1;
      if (!done) {
        if (on + 188 > osz) {
          uint8_t *nout;

          osz = osz ? osz * 2 : 188 * 1024;
          nout = realloc(out, osz);
          if (nout == NULL) {
            free(out);
            return;
          }
          out = nout;
        }
        memcpy(out + on, tsb, 188);
        if (r->r_adj)
          rec_adjust_pkt(r, out, on, r->r_files[rec_file_at(r, pos + i)].adj, &sp);
        on += 188;
      }
    }
    pos += n;
    if (!done && pos - e->off > 8 * 1024 * 1024)
      break;
  }
  if (out)
    rec_feed(r, out, on);
  free(out);
}

/* 1: a chunk was fed, 0: the end of the file (nothing whole to read), -1: a read error */
static int
rec_read_chunk(whep_rec_t *r, const int *fd, int64_t *fpos, uint8_t *buf)
{
  ssize_t n;
  size_t whole;

  do
    n = rec_pread(r, fd, buf, REC_READ_CHUNK, *fpos);
  while (n < 0 && errno == EINTR);
  if (n < 0) {
    tvherror(LS_WEBRTC, "whep: recording %s: read error at byte %"PRId64": %s",
             r->r_uuid, *fpos, strerror(errno));
    return -1;
  }
  whole = (n / 188) * 188;
  if (whole == 0)
    return 0;
  whole = rec_adjust(r, buf, whole, *fpos);
  *fpos += whole;
  rec_feed(r, buf, whole);
  return 1;
}

/*
 * Waits until the session is ready (see whep_rec_ops_t.ready); no lock held. Without a limit
 * while the peer is not connected (a session which never connects ends, that stops the reader),
 * up to 15 s for the control channel after the connection.
 */
static void
rec_wait_ready(whep_rec_t *r)
{
  int64_t t0 = 0;
  int rd;

  if (r->r_ops == NULL || r->r_ops->ready == NULL)
    return;
  while (r->r_run && (rd = r->r_ops->ready(r->r_opaque)) < 2) {
    if (rd == 1) {
      if (t0 == 0)
        t0 = getmonoclock();
      else if (getmonoclock() - t0 >= 15000000)
        break;
    }
    tvh_usleep(10000);
  }
}

static void *
rec_reader_thread(void *aux)
{
  whep_rec_t *r = aux;
  uint8_t *buf = malloc(REC_READ_CHUNK);
  int *fd = rec_open(r);
  int64_t fpos = 0, last_status = 0, last_busy = 0, next_trick = 0, now, due, ra_end = 0;
  int64_t tpos = 0, trick_last = -1;
  int at_eof = 0, eof_sent = 0, busy = 1, read_err = 0, seeked = 0, i;
  int64_t drain_until = 0;
  int64_t cur_t = -1;
  int64_t start_ms = r->r_start_ms;

  if (fd == NULL || buf == NULL) {
    /* the file is gone (removed after the probe) or no memory: a terminal error, like no keyframe */
    if (r->r_run) {
      tvhwarn(LS_WEBRTC, "whep: recording %s: %s", r->r_uuid,
              fd == NULL ? "unable to open the file" : "out of memory");
      rec_wait_ready(r);
      if (r->r_run)
        rec_deliver_msg(r, streaming_msg_create_code(SMT_NOSTART, SM_CODE_NO_INPUT));
    }
    goto out;
  }

  /* wait for the first keyframe of the index */
  tvh_mutex_lock(&r->r_mutex);
  while (r->r_run && r->r_nidx == 0 && !r->r_scan_done)
    tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + 100000);
  if (!r->r_run || r->r_nidx == 0) {
    int failed = r->r_run;              /* not cancelled by the teardown */

    tvh_mutex_unlock(&r->r_mutex);
    if (failed) {
      tvhwarn(LS_WEBRTC, "whep: recording %s: no keyframe found", r->r_uuid);
      /* nothing to play: a terminal error for the client (on the control channel) */
      rec_wait_ready(r);
      if (r->r_run)
        rec_deliver_msg(r, streaming_msg_create_code(SMT_NOSTART, SM_CODE_NO_INPUT));
    }
    goto out;
  }
  /* the start event carries the duration: the time map first (it is quick, not for long) */
  {
    int64_t w0 = getmonoclock();

    /* with PTS jumps the map is trusted after their segments only: the typical rate estimates */
    while (r->r_run && !r->r_coarse_done && rec_coarse_end(r) == 0 &&
           !(r->r_coarse_use && getmonoclock() - w0 >= 300000) &&
           getmonoclock() - w0 < REC_WAIT_SCAN_MAX)
      tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + 100000);
  }
  tvh_mutex_unlock(&r->r_mutex);
  /* the start event goes out on the control channel: wait until it is open (if offered) */
  rec_wait_ready(r);
  i = rec_goto_t(r, fd, start_ms, &fpos, 0, 0);
  (void)i;
  rec_status(r);

  tvh_mutex_lock(&r->r_mutex);
  while (r->r_run) {
    now = getmonoclock();

    /* speed command; other than pause and play only once the output of the profile is known
     * (without video the sound runs the clock, at normal speed only) */
    if (r->r_cmd_speed != INT_MIN &&
        (r->r_sent_start || r->r_cmd_speed % WHEP_REC_SPEED_AUTO == 0 ||
         r->r_cmd_speed % WHEP_REC_SPEED_AUTO == 100)) {
      /* WHEP_REC_SPEED_AUTO + speed: a command of the session's own, its answer is marked as well */
      int own = r->r_cmd_speed >= WHEP_REC_SPEED_AUTO / 2 ? WHEP_REC_SPEED_AUTO : 0;
      int ns = r->r_cmd_speed - own, os = r->r_speed, trick;
      int64_t cur;

      r->r_cmd_speed = INT_MIN;
      trick = ns < 0 || ns > 400;
      if (trick && (!r->r_sync_chain || !rec_vclock(r))) {
        /* the transcoder chain cannot be reset for every picture: no reverse and no keyframe play */
        if (ns < 0)
          ns = os;
        else
          ns = 400;
        trick = 0;
      }
      if (!rec_vclock(r) && ns != 0 && ns != 100)
        ns = os;              /* the sound is only played at normal speed: pause and resume only */
      if (ns != os) {
        int was_trick = r->r_trick;
        cur = rec_clock_dts(r, now);
        r->r_speed = ns;
        if (!trick && !was_trick) {
          if (ns == 0) {
            r->r_cur_dts = cur;
          } else {
            r->r_d0 = os == 0 ? r->r_cur_dts : cur;
            r->r_w0 = now;
          }
        }
        tvh_mutex_unlock(&r->r_mutex);
        rec_deliver_msg(r, streaming_msg_create_code(SMT_SPEED, ns + own));
        if (trick && !was_trick) {
          tvh_mutex_lock(&r->r_mutex);
          tvh_mutex_unlock(&r->r_mutex);
          rec_goto_t(r, fd, r->r_pos_ms, &fpos, 1, 0);
          cur_t = -1;
          next_trick = now;
          trick_last = -1;
        } else if (!trick && was_trick) {
          tvh_mutex_lock(&r->r_mutex);
          tvh_mutex_unlock(&r->r_mutex);
          rec_goto_t(r, fd, r->r_pos_ms, &fpos, 0, 0);
          at_eof = eof_sent = seeked = 0;
        }
        tvh_mutex_lock(&r->r_mutex);
      } else {
        tvh_mutex_unlock(&r->r_mutex);
        rec_deliver_msg(r, streaming_msg_create_code(SMT_SPEED, ns + own));
        tvh_mutex_lock(&r->r_mutex);
      }
      continue;
    }

    /* seek command */
    if (r->r_cmd_seek) {
      int64_t t = r->r_cmd_seek_ms;

      if (r->r_cmd_seek == 2)
        t += r->r_pos_ms;
      r->r_cmd_seek = 0;
      r->r_seeking = 1;
      r->r_seek_until = r->r_cmd_seek_at + REC_SEEK_DEADLINE;
      if (t < 0)
        t = 0;
      {
        /* the final end is only known when the file is complete (the scan read all of it or the map is
         * trusted all through); after a partial scan rec_resolve() locates by the map and lands before */
        int64_t endm = rec_end(r);

        if ((r->r_scan_full || rec_coarse_end(r)) && t > endm)
          t = endm;
      }
      tvh_mutex_unlock(&r->r_mutex);
      if (rec_goto_t(r, fd, t, &fpos, r->r_trick, 1) >= 0) {
        cur_t = -1;
        at_eof = eof_sent = 0;
        seeked = 1;
      }
      tvh_mutex_lock(&r->r_mutex);
      r->r_seeking = 0;
      r->r_seek_until = 0;
      continue;
    }

    if (now - last_status >= REC_STATUS_INTERVAL) {
      last_status = now;
      tvh_mutex_unlock(&r->r_mutex);
      rec_status(r);
      tvh_mutex_lock(&r->r_mutex);
    }

    due = rec_release(r, now);
    if (!r->r_run)
      break;

    if (r->r_trick) {
      /* keyframe stepping (reverse, fast forward): one picture per step */
      if (now >= next_trick && r->r_speed != 0) {
        int64_t step = (int64_t)abs(r->r_speed) * REC_TRICK_STEP / 100000;
        int dir = r->r_speed > 0 ? 1 : -1, ni = -1, back_to_normal = 0, in_idx;
        rec_idx_t e;

        /* a virtual position advances with the speed; the pictures are the keyframes at or before it */
        if (r->r_pos_ms != trick_last)
          tpos = r->r_pos_ms;               /* entered or seeked */
        tpos += dir * step;
        if (tpos < 0)
          tpos = 0;
        /* an index stopped by a read error covers its part only (as in rec_resolve()) */
        in_idx = r->r_nidx > 0 &&
                 (r->r_scan_full || tpos < r->r_idx[r->r_nidx - 1].t_ms);
        if (in_idx) {
          ni = rec_idx_floor(r, tpos);
          /* each direction ends at its own end (one entry only: both ends are the same) */
          if (ni <= 0) {
            ni = 0;
            if (dir < 0)
              back_to_normal = 1;
          }
          if (r->r_scan_full && ni >= r->r_nidx - 1) {
            ni = r->r_nidx - 1;
            if (dir > 0)
              back_to_normal = 1;
          }
          e = r->r_idx[ni];
        } else {
          /* beyond the scanned index (just opened, or the scan stopped by a read error): locate
             directly in the file by the coarse map, like a seek; the end is known by the map or the
             complete scan only. Where neither the index nor the map reaches after a partial scan,
             play on at normal speed from the last place they know (reading goes on from there). */
          int64_t endm = rec_end(r);
          int known_end = r->r_scan_full || rec_coarse_end(r) > 0;
          int64_t tq = tpos, tmax;

          if (dir > 0 && known_end && tq >= endm) {
            tq = endm;
            back_to_normal = 1;
          } else if (dir > 0 && !known_end && r->r_scan_done && r->r_nidx > 0) {
            tmax = rec_known_max(r);
            if (tq > tmax) {
              tq = tmax;
              back_to_normal = 1;
            }
          }
          tvh_mutex_unlock(&r->r_mutex);
          if (rec_resolve(r, fd, tq, &e)) {
            tvh_mutex_lock(&r->r_mutex);
            next_trick = now + REC_TRICK_STEP;
            goto trick_wait;
          }
          tvh_mutex_lock(&r->r_mutex);
          if (!r->r_run)
            break;
        }
        /* never a picture against the direction (a landing before the wanted time) */
        if (!back_to_normal && cur_t >= 0 &&
            (e.t_ms == cur_t || (dir > 0 && e.t_ms < cur_t) || (dir < 0 && e.t_ms > cur_t))) {
          trick_last = r->r_pos_ms;
          next_trick = now + REC_TRICK_STEP;   /* still inside the same GOP: no new picture */
          goto trick_wait;
        }
        trick_last = e.t_ms;
        next_trick = now + REC_TRICK_STEP;
        tvh_mutex_unlock(&r->r_mutex);
        rec_goto_e(r, &e, ni, fd, &fpos, 1, 0);
        cur_t = e.t_ms;
        rec_trick_frame(r, fd, &e);
        if (back_to_normal) {
          tvh_mutex_lock(&r->r_mutex);
          r->r_speed = 100;
          tvh_mutex_unlock(&r->r_mutex);
          /* let the last picture out, then play on */
          tvh_usleep(150000);
          tvh_mutex_lock(&r->r_mutex);
          rec_release(r, getmonoclock());
          tvh_mutex_unlock(&r->r_mutex);
          rec_deliver_msg(r, streaming_msg_create_code(SMT_SPEED, WHEP_REC_SPEED_AUTO + 100));
          rec_goto_e(r, &e, ni, fd, &fpos, 0, 0);
          at_eof = eof_sent = seeked = 0;
        }
        tvh_mutex_lock(&r->r_mutex);
        continue;
      }
trick_wait:
      {
        int64_t until = r->r_speed != 0 && next_trick > now ? next_trick : now + 100000;

        if (due && due < until)
          until = due;
        tvh_cond_timedwait(&r->r_cond, &r->r_mutex, until);
      }
      continue;
    }

    /* normal play: read ahead of the play clock */
    if (r->r_speed != 0 && !at_eof) {
      int vclk = rec_vclock(r);
      int64_t ahead = rec_ahead(r, vclk ? r->r_q_vmax : r->r_q_amax, now);
      int more;

      /* the sound is bounded too: with the video gone (a new video PID the reader does not follow,
       * no PMT change support) it would otherwise be read all ahead into memory */
      if (ahead < REC_AHEAD_MAX && (!vclk || rec_ahead(r, r->r_q_amax, now) < REC_AHEAD_SOUND_MAX)) {
        if (r->r_noav >= REC_NOAV_CHUNKS) {
          /* nothing decodable comes out (a scrambled part): the chain would keep all of it, on
           * to the next keyframe of the index behind it (the index has no time for this part) */
          int ni = rec_idx_after(r, fpos);

          if (ni >= 0) {
            rec_idx_t e = r->r_idx[ni];

            tvh_mutex_unlock(&r->r_mutex);
            tvhwarn(LS_WEBRTC, "whep: recording %s: no picture or sound before byte %"PRId64
                    " (scrambled?), on to %"PRId64" ms", r->r_uuid, fpos, e.t_ms);
            rec_goto_e(r, &e, ni, fd, &fpos, 0, 0);
            tvh_mutex_lock(&r->r_mutex);
          } else if (r->r_scan_full) {
            at_eof = 1;                     /* nothing decodable up to the end */
            drain_until = 0;
          } else if (r->r_scan_done) {
            /* the index stopped at a read error: where the rest is, is not known */
            tvherror(LS_WEBRTC, "whep: recording %s: no picture or sound behind byte %"PRId64
                     " and the index is incomplete", r->r_uuid, fpos);
            read_err = 1;
            break;
          } else {
            tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + REC_EOF_POLL);
          }
          continue;
        }
        tvh_mutex_unlock(&r->r_mutex);
        /* the disk reads ahead asynchronously: this thread also releases the packets, a read
           waiting for the disk would hold them back (bursts, below real time on a busy disk) */
        if (ra_end < fpos || ra_end - fpos > REC_PREFETCH)
          ra_end = fpos;                      /* moved (seek) */
        if (ra_end - fpos < REC_PREFETCH / 2) {
          rec_fadvise(r, fd, ra_end, fpos + REC_PREFETCH - ra_end);
          ra_end = fpos + REC_PREFETCH;
        }
        more = rec_read_chunk(r, fd, &fpos, buf);
        tvh_mutex_lock(&r->r_mutex);
        if (more > 0) {
          r->r_noav++;
          continue;
        }
        if (more < 0) {
          read_err = 1;
          break;
        }
        /* end of the file: in progress? */
        if (now - last_busy > 1000000 || !busy) {
          last_busy = now;
          if (r->r_ops && r->r_ops->busy) {
            int tries = 0;

            tvh_mutex_unlock(&r->r_mutex);
            for (;;) {
              if (tvh_mutex_trylock(&global_lock) == 0) {
                busy = r->r_ops->busy(r->r_opaque);
                tvh_mutex_unlock(&global_lock);
                break;
              }
              if (++tries > 1000 || !r->r_run)
                break;
              tvh_usleep(2000);
            }
            tvh_mutex_lock(&r->r_mutex);
          } else
            busy = 0;
        }
        if (!busy) {
          /* read once more (the file may have grown before the state changed), then it is the end */
          tvh_mutex_unlock(&r->r_mutex);
          more = rec_read_chunk(r, fd, &fpos, buf);
          tvh_mutex_lock(&r->r_mutex);
          if (more < 0) {
            read_err = 1;
            break;
          }
          if (!more) {
            at_eof = 1;
            drain_until = 0;
            if (!r->r_sync_chain) {
              /* the transcoder keeps the last frames until SMT_STOP: flush the chain, eof when it is through */
              r->r_drained = 0;
              drain_until = getmonoclock() + REC_DRAIN_MAX;
              tvh_mutex_unlock(&r->r_mutex);
              streaming_target_deliver(r->r_parser, streaming_msg_create_code(SMT_STOP, SM_CODE_OK));
              tvh_mutex_lock(&r->r_mutex);
            }
          }
        } else {
          tvh_cond_timedwait(&r->r_cond, &r->r_mutex, getmonoclock() + REC_EOF_POLL);
        }
        continue;
      }
    }
    /* without a keyframe (the file ends in the parser with the one sought to) nothing in the queue plays */
    if (at_eof && !eof_sent && (TAILQ_EMPTY(&r->r_q) || !r->r_have_key) && r->r_scan_done &&
        (drain_until == 0 || r->r_drained || now >= drain_until)) {
      int64_t pos = r->r_pos_ms;
      int nomedia;

      if (!r->r_sent_start || !r->r_ever_played) {
        /* the profile chain kept all of it (a stream it waits for never came): nothing was played;
           after a seek or fast forward to the end, the end (another seek can still go back) */
        tvhwarn(LS_WEBRTC, "whep: recording %s: nothing playable came out of the profile", r->r_uuid);
        read_err = 1;
        break;
      }
      eof_sent = 1;
      /* a seek inside the recording gave nothing (the seek itself was answered): the end, marked
         as such; the reader waits for another seek */
      nomedia = seeked && !r->r_played && r->r_nidx > 0 && r->r_seg_t_ms < r->r_idx[r->r_nidx - 1].t_ms;
      if (nomedia)
        tvhwarn(LS_WEBRTC, "whep: recording %s: nothing playable after the seek to %"PRId64" ms",
                r->r_uuid, r->r_seg_t_ms);
      tvh_mutex_unlock(&r->r_mutex);
      rec_status(r);
      if (r->r_ops && r->r_ops->eof)
        r->r_ops->eof(r->r_opaque, pos, nomedia);
      tvh_mutex_lock(&r->r_mutex);
      continue;
    }
    {
      int64_t until = now + 50000;

      if (due && due < until)
        until = due;
      if (r->r_speed == 0 || at_eof || due)
        tvh_cond_timedwait(&r->r_cond, &r->r_mutex, until);
      else
        tvh_cond_timedwait(&r->r_cond, &r->r_mutex, now + 5000);
    }
  }
  tvh_mutex_unlock(&r->r_mutex);
  /* the rest of the recording cannot be read: a terminal error, not the end */
  if (read_err && r->r_run)
    rec_deliver_msg(r, streaming_msg_create_code(SMT_NOSTART, SM_CODE_NO_INPUT));
out:
  rec_close(r, fd);
  free(buf);
  return NULL;
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

int
whep_rec_run(whep_rec_t *r, streaming_target_t *out, streaming_target_t *chain,
             int sync_chain, int64_t start_ms, const whep_rec_ops_t *ops, void *opaque)
{
  r->r_out = out;
  r->r_chain = chain;
  r->r_sync_chain = sync_chain;
  r->r_ops = ops;
  r->r_opaque = opaque;
  r->r_parser = parser_create(chain, &r->r_sub);
  r->r_start_ms = start_ms;
  r->r_cmd_seek = 0;
  r->r_seeking = 0;
  r->r_speed = 100;             /* r_cmd_speed: a command queued before (whep_rec_stop() clears it) */
  r->r_trick = 0;
  r->r_sent_start = r->r_ever_played = 0;
  r->r_run = r->r_rd_run = 1;
  /* only the threads which exist are recorded; the caller still owns r on failure */
  if (!r->r_scan_started) {
    r->r_scan_run = 1;
    if (tvh_thread_create(&r->r_scan_tid, NULL, rec_scan_thread, r, "whep-rscan")) {
      r->r_scan_run = 0;
      goto fail;
    }
    r->r_scan_started = 1;
  }
  if (!r->r_coarse_started) {
    if (tvh_thread_create(&r->r_coarse_tid, NULL, rec_coarse_thread, r, "whep-rcoarse"))
      goto fail;
    r->r_coarse_started = 1;
  }
  if (tvh_thread_create(&r->r_rd_tid, NULL, rec_reader_thread, r, "whep-rread"))
    goto fail;
  r->r_started = 1;
  return 0;

fail:
  tvherror(LS_WEBRTC, "whep: recording %s: unable to start the threads", r->r_uuid);
  r->r_run = r->r_rd_run = 0;
  r->r_out = NULL;
  /* the index workers may run on until r is destroyed: their ops->busy calls (under
     global_lock, which the caller holds) get no callback context any more */
  r->r_opaque = NULL;
  parser_destroy(r->r_parser);
  r->r_parser = NULL;
  return -1;
}

int
whep_rec_cmd_busy(whep_rec_t *r, int seek, int speed)
{
  int busy;

  tvh_mutex_lock(&r->r_mutex);
  /* a seek is answered when the reader is through with it, which can take longer than the reply
     timeout of the session: until then a new one could get the answer of the old one; a speed
     which waits for the start must not hold the slot (paused, no start comes and no resume in) */
  busy = seek ? r->r_cmd_seek != 0 || r->r_seeking :
         r->r_cmd_speed != INT_MIN || (!r->r_sent_start && speed != 0 && speed != 100);
  tvh_mutex_unlock(&r->r_mutex);
  return busy;
}

void
whep_rec_set_speed(whep_rec_t *r, int speed)
{
  tvh_mutex_lock(&r->r_mutex);
  r->r_cmd_speed = speed;
  tvh_cond_signal(&r->r_cond, 1);
  tvh_mutex_unlock(&r->r_mutex);
}

void
whep_rec_seek(whep_rec_t *r, int rel, int64_t ms)
{
  tvh_mutex_lock(&r->r_mutex);
  r->r_cmd_seek = rel ? 2 : 1;
  r->r_cmd_seek_ms = ms;
  r->r_cmd_seek_at = getmonoclock();
  tvh_cond_signal(&r->r_cond, 1);
  tvh_mutex_unlock(&r->r_mutex);
}

void
whep_rec_stop(whep_rec_t *r)
{
  if (!r->r_started)
    return;
  tvh_mutex_lock(&r->r_mutex);
  r->r_run = 0;
  tvh_cond_signal(&r->r_cond, 1);
  tvh_mutex_unlock(&r->r_mutex);
  pthread_join(r->r_rd_tid, NULL);
  r->r_started = 0;
  r->r_out = NULL;
  if (r->r_parser) {
    parser_destroy(r->r_parser);
    r->r_parser = NULL;
  }
  tvh_mutex_lock(&r->r_mutex);
  rec_q_clear(r);
  r->r_cmd_speed = INT_MIN;
  tvh_mutex_unlock(&r->r_mutex);
}

void
whep_rec_destroy(whep_rec_t *r)
{
  int i;

  if (r == NULL)
    return;
  whep_rec_stop(r);
  if (r->r_scan_started) {
    tvh_mutex_lock(&r->r_mutex);
    r->r_scan_run = 0;
    tvh_cond_signal(&r->r_cond, 1);
    tvh_mutex_unlock(&r->r_mutex);
    pthread_join(r->r_scan_tid, NULL);
    r->r_scan_started = 0;
  }
  if (r->r_coarse_started) {
    pthread_join(r->r_coarse_tid, NULL);
    r->r_coarse_started = 0;
  }
  free(r->r_cp);
  r->r_cp = NULL;
  if (r->r_ss)
    streaming_start_unref(r->r_ss);
  if (r->r_svc) {
    elementary_set_clean(&r->r_svc->s_components, NULL, 0);
    free(r->r_svc->s_nicename);
    free(r->r_svc);
  }
  free(r->r_idx);
  for (i = 0; i < r->r_nfiles; i++)
    free(r->r_files[i].path);
  free(r->r_files);
  free(r->r_title);
  free(r);
}
