/**
 *  Global header modification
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

#ifndef GLOBALHEADERS_H__
#define GLOBALHEADERS_H__

#include "tvheadend.h"

streaming_target_t *globalheaders_create(streaming_target_t *output);

void globalheaders_set_early(streaming_target_t *gh, int early);

/* early mode: the preferred video type (default SCT_H264) */
void globalheaders_set_early_video(streaming_target_t *gh, int type);

/* early mode: the owner picks the audio stream (es_index, -1: the first) */
void globalheaders_set_early_audio_select(streaming_target_t *gh,
                                         int (*cb)(void *opaque, const streaming_start_t *ss),
                                         void *opaque);

void globalheaders_destroy(streaming_target_t *gh);


#endif // GLOBALHEADERS_H__
