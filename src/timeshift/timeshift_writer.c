/**
 *  TV headend - Timeshift Write Handler
 *  Copyright (C) 2012 Adam Sutton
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
#include "timeshift.h"
#include "timeshift/private.h"
#include "atomic.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <assert.h>

/* **************************************************************************
 * File Writing
 * *************************************************************************/

/*
 * Write data (retry on EAGAIN)
 */
static ssize_t _write_fd
  ( int fd, const void *buf, size_t count )
{
  ssize_t r;
  size_t  n = 0;
  while ( n < count ) {
    r = write(fd, buf+n, count-n);
    if (r == -1) {
      if (ERRNO_AGAIN(errno))
        continue;
      else
        return -1;
    }
    n += r;
  }
  return count == n ? n : -1;
}

static ssize_t _write
  ( timeshift_file_t *tsf, const void *buf, size_t count )
{
  uint8_t *ram;
  size_t alloc;
  ssize_t ret;
  if (tsf->ram) {
    tvh_mutex_lock(&tsf->ram_lock);
    if (tsf->ram_size < tsf->woff + count) {
      if (tsf->ram_size >= timeshift_conf.ram_segment_size)
        alloc = MAX(count, 64*1024);
      else
        alloc = MAX(count, 4*1024*1024);
      ram = realloc(tsf->ram, tsf->ram_size + alloc);
      if (ram == NULL) {
        tvhwarn(LS_TIMESHIFT, "RAM timeshift memalloc failed");
        tvh_mutex_unlock(&tsf->ram_lock);
        return -1;
      }
      memoryinfo_append(&timeshift_memoryinfo_ram, alloc);
      tsf->ram = ram;
      tsf->ram_size += alloc;
    }
    memcpy(tsf->ram + tsf->woff, buf, count);
    tsf->woff += count;
    tvh_mutex_unlock(&tsf->ram_lock);
    return count;
  }
  ret = _write_fd(tsf->wfd, buf, count);
  if (ret > 0)
    tsf->woff += ret;
  return ret;
}

/*
 * Write message
 */
static ssize_t _write_msg
  ( timeshift_file_t *tsf, streaming_message_type_t type, int64_t time,
    const void *buf, size_t len )
{
  size_t len2 = len + sizeof(type) + sizeof(time);
  ssize_t err, ret;
  ret = err = _write(tsf, &len2, sizeof(len2));
  if (err < 0) return err;
  err = _write(tsf, &type, sizeof(type));
  if (err < 0) return err;
  ret += err;
  err = _write(tsf, &time, sizeof(time));
  if (err < 0) return err;
  ret += err;
  if (len) {
    err = _write(tsf, buf, len);
    if (err < 0) return err;
    ret += err;
  }
  return ret;
}

static ssize_t _write_msg_fd
  ( int fd, streaming_message_type_t type, int64_t time,
    const void *buf, size_t len )
{
  size_t len2 = len + sizeof(type) + sizeof(time);
  ssize_t err, ret;
  ret = err = _write_fd(fd, &len2, sizeof(len2));
  if (err < 0) return err;
  err = _write_fd(fd, &type, sizeof(type));
  if (err < 0) return err;
  ret += err;
  err = _write_fd(fd, &time, sizeof(time));
  if (err < 0) return err;
  ret += err;
  if (len) {
    err = _write_fd(fd, buf, len);
    if (err < 0) return err;
    ret += err;
  }
  return ret;
}

/*
 * Write packet buffer
 */
static int _write_pktbuf ( timeshift_file_t *tsf, pktbuf_t *pktbuf )
{
  ssize_t ret, err;
  if (pktbuf) {
    ret = err = _write(tsf, &pktbuf->pb_size, sizeof(pktbuf->pb_size));
    if (err < 0) return err;
    err = _write(tsf, pktbuf_ptr(pktbuf), pktbuf_len(pktbuf));
    if (err < 0) return err;
    ret += err;
  } else {
    size_t sz = 0;
    ret = _write(tsf, &sz, sizeof(sz));
  }
  return ret;
}

/*
 * Exact on-disk size of one normal timeshift message.
 */
static size_t
_timeshift_msg_size ( size_t len )
{
  return sizeof(size_t) +
         sizeof(streaming_message_type_t) +
         sizeof(int64_t) +
         len;
}

static size_t
_timeshift_pktbuf_size ( pktbuf_t *pb )
{
  return sizeof(size_t) + (pb ? pktbuf_len(pb) : 0);
}

/*
 * A multi-part packet write must be atomic from the buffer's point of
 * view. Roll the file/RAM write position back if one of its pieces fails.
 */
static void
_timeshift_record_rollback ( timeshift_file_t *tsf, off_t start )
{
  if (tsf->ram) {
    tvh_mutex_lock(&tsf->ram_lock);
    tsf->woff = start;
    tvh_mutex_unlock(&tsf->ram_lock);
  } else if (tsf->wfd >= 0) {
    if (ftruncate(tsf->wfd, start))
      tvhwarn(LS_TIMESHIFT,
              "unable to truncate failed timeshift write: %s",
              strerror(errno));
    if (lseek(tsf->wfd, start, SEEK_SET) < 0)
      tvhwarn(LS_TIMESHIFT,
              "unable to restore timeshift write offset: %s",
              strerror(errno));
    tsf->woff = start;
  }
}

static int
_timeshift_record_begin ( timeshift_file_t *tsf, uint64_t size )
{
  timeshift_t *ts = tsf->owner;
  timeshift_file_t *oldest;

  while (!timeshift_size_reserve(size)) {
    /*
     * Preserve the rolling-buffer behaviour even when the combined
     * Classic + shared limit becomes full between file rotations.
     * Never remove the file currently being written or one held by a
     * reader.
     */
    oldest = ts ? TAILQ_FIRST(&ts->files) : NULL;

    if (oldest == NULL ||
        oldest == tsf ||
        oldest->refcount) {
      /*
       * The shared size budget is exhausted, not the filesystem: the cache
       * of another service can release space again, so let the caller
       * tell this apart from a write that really failed.
       */
      errno = EAGAIN;
      return 0;
    }

    timeshift_filemgr_remove(ts, oldest, 0);
  }
  return 1;
}

static ssize_t
_timeshift_record_end
  ( timeshift_file_t *tsf, off_t start, uint64_t size, ssize_t written )
{
  if (written == (ssize_t)size)
    return written;

  _timeshift_record_rollback(tsf, start);
  timeshift_size_release(size);

  if (written >= 0)
    errno = EIO;

  return -1;
}

/*
 * Write signal status
 */
ssize_t timeshift_write_sigstat
  ( timeshift_file_t *tsf, int64_t time, signal_status_t *sigstat )
{
  const uint64_t size = _timeshift_msg_size(sizeof(signal_status_t));
  const off_t start = tsf->woff;
  ssize_t r;

  if (!_timeshift_record_begin(tsf, size))
    return -1;

  r = _write_msg(tsf, SMT_SIGNAL_STATUS, time, sigstat,
                 sizeof(signal_status_t));

  return _timeshift_record_end(tsf, start, size, r);
}

/*
 * Write packet
 */
ssize_t timeshift_write_packet ( timeshift_file_t *tsf, int64_t time, th_pkt_t *pkt )
{
  const uint64_t size =
    _timeshift_msg_size(sizeof(th_pkt_t)) +
    _timeshift_pktbuf_size(pkt->pkt_meta) +
    _timeshift_pktbuf_size(pkt->pkt_payload);
  const off_t start = tsf->woff;
  ssize_t ret = 0, err;

  if (!_timeshift_record_begin(tsf, size))
    return -1;

  ret = err = _write_msg(tsf, SMT_PACKET, time, pkt, sizeof(th_pkt_t));
  if (err <= 0)
    goto fail;

  err = _write_pktbuf(tsf, pkt->pkt_meta);
  if (err <= 0)
    goto fail;
  ret += err;

  err = _write_pktbuf(tsf, pkt->pkt_payload);
  if (err <= 0)
    goto fail;
  ret += err;

  return _timeshift_record_end(tsf, start, size, ret);

fail:
  return _timeshift_record_end(tsf, start, size, -1);
}

/*
 * Write MPEGTS data
 */
ssize_t timeshift_write_mpegts ( timeshift_file_t *tsf, int64_t time, void *data )
{
  const uint64_t size = _timeshift_msg_size(188);
  const off_t start = tsf->woff;
  ssize_t r;

  if (!_timeshift_record_begin(tsf, size))
    return -1;

  r = _write_msg(tsf, SMT_MPEGTS, time, data, 188);
  return _timeshift_record_end(tsf, start, size, r);
}

/*
 * Write skip message
 */
ssize_t timeshift_write_skip ( int fd, streaming_skip_t *skip )
{
  return _write_msg_fd(fd, SMT_SKIP, 0, skip, sizeof(streaming_skip_t));
}

/*
 * Write speed message
 */
ssize_t timeshift_write_speed ( int fd, int speed )
{
  return _write_msg_fd(fd, SMT_SPEED, 0, &speed, sizeof(speed));
}

/*
 * Stop
 */
ssize_t timeshift_write_stop ( int fd, int code )
{
  return _write_msg_fd(fd, SMT_STOP, 0, &code, sizeof(code));
}

/*
 * Exit
 */
ssize_t timeshift_write_exit ( int fd )
{
  int code = 0;
  return _write_msg_fd(fd, SMT_EXIT, 0, &code, sizeof(code));
}

/*
 * Write end of file (special internal message)
 */
ssize_t timeshift_write_eof ( timeshift_file_t *tsf )
{
  size_t sz = 0;
  return _write(tsf, &sz, sizeof(sz));
}

/*
 * Update smt_start
 */
static void _update_smt_start ( timeshift_t *ts, streaming_start_t *ss )
{
  int i;

  if (ts->smt_start)
    streaming_start_unref(ts->smt_start);
  streaming_start_ref(ss);
  ts->smt_start = ss;

  ts->audio_packet_counter = 255;

  /* Update video index */
  for (i = 0; i < ss->ss_num_components; i++)
    if (SCT_ISVIDEO(ss->ss_components[i].es_type)) {
      ts->vididx = ss->ss_components[i].es_index;
      break;
    }

  /* Update audio index */
  for (i = 0; i < ss->ss_num_components; i++)
    if (SCT_ISAUDIO(ss->ss_components[i].es_type)) {
      ts->audidx = ss->ss_components[i].es_index;
      break;
    }
}

/*
 * Stream start handling
 */
static void _handle_sstart ( timeshift_t *ts, timeshift_file_t *tsf, streaming_message_t *sm )
{
  timeshift_index_data_t *ti = tvh_calloc(1, sizeof(timeshift_index_data_t));

  memoryinfo_alloc(&timeshift_memoryinfo, sizeof(*ti));
  ti->pos  = tsf->size;
  ti->data = sm;
  TAILQ_INSERT_TAIL(&tsf->sstart, ti, link);
}

/*
 * Index i-frames and every 100th audio frame
 */
static void add_frame_to_index ( timeshift_t *ts, timeshift_file_t *tsf, streaming_message_t *sm )
{
  th_pkt_t *pkt = sm->sm_data;

  /* Index video iframes or audio frames for audio-only streams*/
  if ((pkt->pkt_componentindex == ts->vididx && pkt->v.pkt_frametype == PKT_I_FRAME) ||
      (ts->vididx == -1 && pkt->pkt_componentindex == ts->audidx)) {

    if(ts->vididx != -1 || ts->audio_packet_counter > 100) {    
      timeshift_index_iframe_t *ti = tvh_calloc(1, sizeof(timeshift_index_iframe_t));
      memoryinfo_alloc(&timeshift_memoryinfo, sizeof(*ti));
      ti->pos  = tsf->size;
      ti->time = sm->sm_time;
      TAILQ_INSERT_TAIL(&tsf->iframes, ti, link);
      if(ts->vididx == -1)
        ts->audio_packet_counter = 0;
    }
    if(ts->vididx == -1)
      ts->audio_packet_counter++;
  }
}

/* **************************************************************************
 * Thread
 * *************************************************************************/

static inline ssize_t _process_msg0
  ( timeshift_t *ts, timeshift_file_t *tsf, streaming_message_t *sm )
{
  ssize_t err;

  if (sm->sm_type == SMT_START) {
    err = 0;
    _handle_sstart(ts, tsf, streaming_msg_clone(sm));
  } else if (sm->sm_type == SMT_SIGNAL_STATUS) {
    err = timeshift_write_sigstat(tsf, sm->sm_time, sm->sm_data);
  } else if (sm->sm_type == SMT_PACKET) {
    err = timeshift_write_packet(tsf, sm->sm_time, sm->sm_data);
    if (err > 0) {
      add_frame_to_index(ts, tsf, sm);
    }
  } else if (sm->sm_type == SMT_MPEGTS) {
    err = timeshift_write_mpegts(tsf, sm->sm_time, sm->sm_data);
  }
  else {
    err = 0;
  }

  /* OK */
  if (err > 0) {
    tsf->last  = sm->sm_time;
    tsf->size += err;
    if (tsf->ram)
      atomic_add_u64(&timeshift_total_ram_size, err);
  }
  return err;
}

static void _process_msg
  ( timeshift_t *ts, streaming_message_t *sm, int *run )
{
  int err, teletext = 0;
  timeshift_file_t *tsf;
  th_pkt_t *pkt;

  /* Process */
  switch (sm->sm_type) {

    /* Terminate */
    case SMT_EXIT:
      if (run) *run = 0;
      break;
    case SMT_STOP:
      if (sm->sm_code != SM_CODE_SOURCE_RECONFIGURED && run)
        *run = 0;
      goto live;

    /* Timeshifting */
    case SMT_SKIP:
    case SMT_SPEED:
      break;

    /* Status */
    case SMT_GRACE:
    case SMT_NOSTART:
    case SMT_NOSTART_WARN:
    case SMT_SERVICE_STATUS:
    case SMT_TIMESHIFT_STATUS:
    case SMT_DESCRAMBLE_INFO:
      goto live;

    /* Store */
    case SMT_PACKET:
      /* teletext stays out of the buffer unless "Include teletext" is set */
      if (!timeshift_conf.teletext && sm->sm_type == SMT_PACKET) {
        pkt = sm->sm_data;
        teletext = pkt->pkt_type == SCT_TELETEXT;
      }
      /* fall thru */
    case SMT_SIGNAL_STATUS:
    case SMT_START:
    case SMT_MPEGTS:
      tvh_mutex_lock(&ts->state_mutex);
      if (!teletext) /* do not use time from teletext packets */
        ts->buf_time = sm->sm_time;
      if (sm->sm_type == SMT_START)
        _update_smt_start(ts, (streaming_start_t *)sm->sm_data);
      if (ts->state == TS_LIVE) {
        if (sm->sm_type == SMT_START)
          timeshift_play_start_set(ts, (streaming_start_t *)sm->sm_data);
        streaming_target_deliver2(ts->output, streaming_msg_clone(sm));
        if (sm->sm_type == SMT_PACKET)
          timeshift_packet_log("liv", ts, sm);
      }
      /*
       * Give buffering another go a second after a shared-budget stop.  The
       * write path rolled back and released its reservation, so the files
       * are consistent and the next one simply rotates.
       */
      if (ts->full && ts->full_mono &&
          mclk() - ts->full_mono >= sec2mono(1)) {
        ts->full = 0;
        ts->full_mono = 0;
      }

      /* do buffering, but without teletext packets */
      if (ts->dobuf && !teletext) {
        if ((tsf = timeshift_filemgr_get(ts, sm->sm_time)) != NULL) {
          if (tsf->wfd >= 0 || tsf->ram) {
            if ((err = _process_msg0(ts, tsf, sm)) < 0) {
              /*
               * EAGAIN is the shared size budget, which the cache of another
               * service can release; anything else is a write that failed.
               * Remember which, because the only other reset of ts->full is
               * a SMT_SKIP_LIVE from a client that is not live, so a viewer
               * who never time-shifts would lose buffering for good.
               */
              const int transient = (errno == EAGAIN);
              timeshift_filemgr_close(tsf);
              tsf->bad = 1;
              ts->full = 1; ///< Stop any more writing
              ts->full_mono = transient ? mclk() : 0;
            } else {
              timeshift_packet_log("sav", ts, sm);
            }
          }
          timeshift_file_put(tsf);
        }
      }
      tvh_mutex_unlock(&ts->state_mutex);
      break;
  }

  /* Next */
  streaming_msg_free(sm);
  return;

live:
  tvh_mutex_lock(&ts->state_mutex);
  if (ts->state == TS_LIVE)
    streaming_target_deliver2(ts->output, sm);
  else
    streaming_msg_free(sm);
  tvh_mutex_unlock(&ts->state_mutex);
}

void *timeshift_writer ( void *aux )
{
  int run = 1;
  timeshift_t *ts = aux;
  streaming_queue_t *sq = &ts->wr_queue;
  streaming_message_t *sm;

  tvh_mutex_lock(&sq->sq_mutex);

  while (run) {

    /* Get message */
    sm = TAILQ_FIRST(&sq->sq_queue);
    if (sm == NULL) {
      tvh_cond_wait(&sq->sq_cond, &sq->sq_mutex);
      continue;
    }
    streaming_queue_remove(sq, sm);
    tvh_mutex_unlock(&sq->sq_mutex);

    _process_msg(ts, sm, &run);

    tvh_mutex_lock(&sq->sq_mutex);
  }

  tvh_mutex_unlock(&sq->sq_mutex);
  return NULL;
}
