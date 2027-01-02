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

#ifndef WHEP_REC_H_
#define WHEP_REC_H_

#include "tvheadend.h"
#include "streaming.h"

typedef struct whep_rec whep_rec_t;

typedef struct whep_rec_ops {
  /*
   * the end of the recording was reached and everything was delivered; nomedia: a seek
   * before it gave nothing playable (it was answered already), another seek can follow
   */
  void (*eof)(void *opaque, int64_t pos_ms, int nomedia);
  /*
   * Recreate the profile chain (global_lock is held by the caller); returns
   * the new chain input or NULL. Used after a seek when the chain is asynchronous.
   */
  streaming_target_t *(*rebuild)(void *opaque);
  /*
   * the recording is still being written (global_lock is held by the caller);
   * opaque is NULL after a failed whep_rec_run()
   */
  int (*busy)(void *opaque);
  /*
   * 2: the control channel is open, or the peer is connected and has none
   * (nothing is sent before), 1: connected, the control channel is not open
   * yet, 0: not connected (called without locks)
   */
  int (*ready)(void *opaque);
} whep_rec_ops_t;

/*
 * Reads the PAT/PMT of the files (a recording in several files is played as
 * one, in the given order). Returns NULL (and an error text) when the
 * container is not MPEG-TS, has no usable PMT or the streams of the files
 * differ.
 */
whep_rec_t *whep_rec_probe(const char * const *paths, int npaths, const char *uuid, int id,
                           const char *title, const char **err);

/* the stream description found in the file (no reference taken) */
const streaming_start_t *whep_rec_ss(whep_rec_t *r);

/* "recording" object of the start event: uuid, id, title, duration_ms (htsmsg map) */
htsmsg_t *whep_rec_info(whep_rec_t *r);

/* the sink the profile chain delivers its packets to */
streaming_target_t *whep_rec_sink(whep_rec_t *r);

/*
 * Starts the index scan and the reader. "out" gets the paced stream
 * messages (start, packets, skip, speed, timeshift status), "chain" is the
 * input of the profile chain, *trick_ok: video-only keyframe stepping is
 * possible (the chain is synchronous). start_ms: first position.
 * Returns 0, or -1 if a thread could not be started (r stays with the caller).
 */
int whep_rec_run(whep_rec_t *r, streaming_target_t *out, streaming_target_t *chain,
                 int sync_chain, int64_t start_ms,
                 const whep_rec_ops_t *ops, void *opaque);

/* the SMT_SPEED code of a change the reader makes on its own (the end of a trick play), which
 * answers no command: WHEP_REC_SPEED_AUTO + speed (speeds are far below WHEP_REC_SPEED_AUTO / 2) */
#define WHEP_REC_SPEED_AUTO 0x10000000

/* commands (any thread); the answers are stream messages (SMT_SPEED, SMT_SKIP); a speed of
 * WHEP_REC_SPEED_AUTO + speed is answered as a change of the reader's own */
void whep_rec_set_speed(whep_rec_t *r, int speed);
void whep_rec_seek(whep_rec_t *r, int rel, int64_t ms);
/* a speed (seek 0) or seek (seek 1) command is waiting for the reader (a seek also while the reader
 * works on it); there is one slot of each, so the caller must not give another one (each command is
 * answered by one message); also busy for a speed other than pause and play (speed) before the
 * start, which the reader takes only then */
int whep_rec_cmd_busy(whep_rec_t *r, int seek, int speed);

/* position (ms) of the last frame delivered, duration (ms) known so far */
int64_t whep_rec_pos(whep_rec_t *r);
int64_t whep_rec_duration(whep_rec_t *r);
/* typical bitrate of the files (bits per second, all streams): from the index, else what the
   reader read per media time played (after 4 s); 0 not known yet */
int64_t whep_rec_bitrate(whep_rec_t *r);
/* position (ms) the reader started at */
int64_t whep_rec_start_pos(whep_rec_t *r);

/* stops the threads; no stream message after this. The chain is not touched. */
void whep_rec_stop(whep_rec_t *r);
void whep_rec_destroy(whep_rec_t *r);

#endif
