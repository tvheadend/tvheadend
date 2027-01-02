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


#include "transcoding/transcode.h"
#include "internals.h"

#if ENABLE_HWACCELS
#include "hwaccels/hwaccels.h"
#endif


/* TVHTranscoder ============================================================ */

streaming_target_t *
transcoder_create(streaming_target_t *output,
                  const char **profiles,
                  const char **src_profiles)
{
    return (streaming_target_t *)tvh_transcoder_create(output, profiles, src_profiles);
}


void
transcoder_destroy(streaming_target_t *st)
{
    tvh_transcoder_destroy((TVHTranscoder *)st);
}


void
transcoder_request_keyframe(streaming_target_t *st)
{
    if (st)
        __atomic_store_n(&((TVHTranscoder *)st)->force_keyframe, 1, __ATOMIC_RELAXED);
}


void
transcoder_set_rc(streaming_target_t *st, int video_kbps, int audio_kbps, int video_qp, int video_h)
{
    TVHTranscoder *tc = (TVHTranscoder *)st;

    if (tc == NULL)
        return;
    __atomic_store_n(&tc->video_kbps, video_kbps > 0 ? video_kbps : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tc->audio_kbps, audio_kbps > 0 ? audio_kbps : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tc->video_qp, video_qp > 0 ? video_qp : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tc->video_h, video_h > 0 ? video_h : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tc->rc_auto, 1, __ATOMIC_RELAXED);
}


void
transcoder_set_audio_reencode(streaming_target_t *st, int on)
{
    TVHTranscoder *tc = (TVHTranscoder *)st;

    if (tc)
        __atomic_store_n(&tc->audio_reencode, on ? 1 : 0, __ATOMIC_RELAXED);
}


int
transcoder_set_qp(streaming_target_t *st, int video_qp)
{
    TVHTranscoder *tc = (TVHTranscoder *)st;

    if (tc == NULL)
        return 0;
    __atomic_store_n(&tc->video_qp, video_qp > 0 ? video_qp : 0, __ATOMIC_RELAXED);
    return __atomic_load_n(&tc->roi_base_qp, __ATOMIC_RELAXED) > 0;
}


void
transcoder_set_audio_select(streaming_target_t *st,
                            int (*cb)(void *opaque, const streaming_start_t *ss), void *opaque)
{
    TVHTranscoder *tc = (TVHTranscoder *)st;

    if (tc) {
        tc->audio_select_opaque = opaque;
        tc->audio_select = cb;
    }
}


/* module level ============================================================= */

void
transcode_init()
{
    tvh_context_types_register();
    tvh_context_helpers_register();
#if ENABLE_HWACCELS
    hwaccels_init();
#endif
}

void
transcode_done()
{
#if ENABLE_HWACCELS
    hwaccels_done();
#endif
    tvh_context_helpers_forget();
    tvh_context_types_forget();
}
