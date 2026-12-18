/*
 *  tvheadend - Transcoding
 *
 *  Copyright (C) 2016 Tvheadend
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


#ifndef TVH_TRANSCODING_TRANSCODE_H__
#define TVH_TRANSCODING_TRANSCODE_H__


#include "tvheadend.h"
#include "streaming.h"


/* TVHTranscoder ============================================================ */

streaming_target_t *
transcoder_create(streaming_target_t *output,
                  const char **profiles,
                  const char **src_codecs);

void
transcoder_destroy(streaming_target_t *st);

/* ask the video encoders of the transcoder (as returned by
 * transcoder_create) for an IDR frame; callable from any thread */
void
transcoder_request_keyframe(streaming_target_t *st);


/* rate control request of the encoders, applied when an encoder is opened; callable from any thread.
 *  video_kbps: video bitrate (kbit/s, 0: the codec profile's own)
 *  audio_kbps: audio bitrate (0: the profile's own)
 *  video_qp:   constant QP for the devices without bitrate control (VAAPI CQP, 0: the encoder's start value)
 *  video_h:    height of the video (0: the profile's own); the width follows the aspect ratio
 * Calling it also makes VAAPI encoders choose their rate control mode for the device (VBR > CBR >
 * QVBR > CQP, full or low power encoder, see vaapi_rc.h) instead of the codec profile's; libx264 and
 * libx265 take video_kbps (with a VBV limit) when their profile has a bitrate. */
void
transcoder_set_rc(streaming_target_t *st, int video_kbps, int audio_kbps, int video_qp, int video_h);

/* audio: every source stream is re-encoded (on) or the profile's source codec list decides which are
 * copied (off, the default); applied when the transcoder starts, callable from any thread. An audio
 * bitrate of transcoder_set_rc() only takes effect for re-encoded streams. */
void
transcoder_set_audio_reencode(streaming_target_t *st, int on);

/* a new constant QP while the encoder runs (CQP with ROI support: a full frame QP offset per frame, no
 * IDR frame); returns 1 when the running encoder follows it, else 0 (needs a new encoder) */
int
transcoder_set_qp(streaming_target_t *st, int video_qp);

/* the audio stream the transcoder converts: cb returns the es_index of the stream to take
 * (called in the transcoder thread with the start message), -1 for the profile's own choice */
void
transcoder_set_audio_select(streaming_target_t *st,
                            int (*cb)(void *opaque, const streaming_start_t *ss), void *opaque);

/* module level ============================================================= */

void
transcode_init(void);

void
transcode_done(void);


#endif // TVH_TRANSCODING_TRANSCODE_H__
