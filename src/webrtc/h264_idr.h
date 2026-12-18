/*
 *  tvheadend, H.264 non-IDR I picture to IDR rewriter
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
 * Many broadcast H.264 streams (e.g. German DVB-S2) contain no IDR pictures:
 * their random access points are non-IDR I pictures (open GOP). Browsers
 * only start decoding at an IDR. This module rewrites such an I picture into
 * an IDR picture by editing the slice headers (no transcoding) and fixes up
 * frame_num / pic_order_cnt_lsb of the following pictures. Leading pictures
 * (pictures preceding the I picture in output order) are dropped.
 *
 * Input and output are Annex B access units (one picture each).
 * Pure C, no dependencies besides libc.
 */

#ifndef H264_IDR_H_
#define H264_IDR_H_

#include <stddef.h>
#include <stdint.h>

typedef struct h264_idr h264_idr_t;

enum {
  H264_IDR_NONE = 0,   /* unchanged, not a random access point */
  H264_IDR_KEY_PASS,   /* unchanged, contains a real IDR (converting stops) */
  H264_IDR_CONVERTED,  /* *out is the AU rewritten into an IDR */
  H264_IDR_MODIFIED,   /* *out is the AU with rewritten frame_num/POC */
  H264_IDR_DROP,       /* leading picture, drop the AU */
  H264_IDR_ERROR       /* parse failure/unsupported: AU unchanged */
};

h264_idr_t *h264_idr_create(void);
void h264_idr_destroy(h264_idr_t *st);

/* forget the conversion state (new stream); keeps SPS/PPS and counters */
void h264_idr_reset(h264_idr_t *st);

/* feed SPS/PPS (Annex B), e.g. the global header of the stream */
void h264_idr_headers(h264_idr_t *st, const uint8_t *data, size_t len);

/*
 * Process one access unit. If want_key is set, the next I picture (all
 * slices I/SI, nal_ref_idc != 0) is converted into an IDR. After a
 * conversion, following AUs get rewritten until a real IDR is seen.
 * For CONVERTED/MODIFIED, *out (malloc'ed, free() it) holds the new AU.
 */
int h264_idr_process(h264_idr_t *st, const uint8_t *in, size_t len,
                     int want_key, uint8_t **out, size_t *outlen);

/*
 * Slice type of the first slice of an Annex B access unit (needs no SPS/PPS):
 * 0 P, 1 B, 2 I, 3 SP, 4 SI, -1 unknown/parse failure.
 */
int h264_au_slice_type(const uint8_t *in, size_t len);

/* counters */
unsigned h264_idr_converted(const h264_idr_t *st);
unsigned h264_idr_dropped(const h264_idr_t *st);
unsigned h264_idr_failed(const h264_idr_t *st);
/* non-zero while following pictures are being rewritten */
int h264_idr_active(const h264_idr_t *st);

#endif /* H264_IDR_H_ */
