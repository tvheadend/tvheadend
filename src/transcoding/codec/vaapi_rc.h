/*
 *  tvheadend - Transcoding: VAAPI rate control selection (no libva needed, unit tested)
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */

#ifndef TVH_TRANSCODING_CODEC_VAAPI_RC_H__
#define TVH_TRANSCODING_CODEC_VAAPI_RC_H__

#include <stdint.h>

/* VAConfigAttribRateControl bits (va.h) */
#define VAAPI_RC_CBR   0x00000002u
#define VAAPI_RC_VBR   0x00000004u
#define VAAPI_RC_CQP   0x00000010u
#define VAAPI_RC_QVBR  0x00000400u

/* the rate control modes of FFmpeg's vaapi_encode (option rc_mode) */
#define VAAPI_FF_RC_CQP   1
#define VAAPI_FF_RC_CBR   2
#define VAAPI_FF_RC_VBR   3
#define VAAPI_FF_RC_QVBR  5

/* what one entrypoint (EncSlice or EncSliceLP) of the device offers */
typedef struct vaapi_rc_caps {
  int      have;          /* the entrypoint exists */
  uint32_t rc;            /* VAConfigAttribRateControl bitmask */
  int      roi_regions;   /* VAConfigAttribEncROI: number of regions */
  int      roi_qpdelta;   /* ... ROI QP delta supported with bitrate control */
} vaapi_rc_caps_t;

typedef struct vaapi_rc_choice {
  int low_power;          /* EncSliceLP */
  int rc_mode;            /* VAAPI_FF_RC_* */
  int roi;                /* a full-frame ROI QP offset works per frame (CQP only: runtime QP changes) */
} vaapi_rc_choice_t;

/*
 * Choice per device: the full (non low power) encoder when it offers VBR or CBR, else the low power
 * one when it does; then QVBR the same way, then CQP (low power first: the cheaper one). Order of the
 * modes VBR > CBR > QVBR > CQP. Returns 0 when there is no usable entrypoint.
 */
static inline int
vaapi_rc_select(const vaapi_rc_caps_t *nlp, const vaapi_rc_caps_t *lp, vaapi_rc_choice_t *out)
{
  static const struct { uint32_t bit; int mode; } order[] = {
    { VAAPI_RC_VBR, VAAPI_FF_RC_VBR }, { VAAPI_RC_CBR, VAAPI_FF_RC_CBR },
  };
  const vaapi_rc_caps_t *e[2] = { nlp, lp };
  unsigned i, k;

  out->low_power = out->rc_mode = out->roi = 0;
  for (k = 0; k < 2; k++)           /* VBR / CBR: full encoder first, then the low power one */
    for (i = 0; i < 2; i++)
      if (e[k] && e[k]->have && (e[k]->rc & order[i].bit)) {
        out->low_power = k;
        out->rc_mode = order[i].mode;
        return 1;
      }
  for (k = 0; k < 2; k++)
    if (e[k] && e[k]->have && (e[k]->rc & VAAPI_RC_QVBR)) {
      out->low_power = k;
      out->rc_mode = VAAPI_FF_RC_QVBR;
      return 1;
    }
  for (k = 2; k-- > 0; )            /* CQP: low power first */
    if (e[k] && e[k]->have && (e[k]->rc & VAAPI_RC_CQP)) {
      out->low_power = k;
      out->rc_mode = VAAPI_FF_RC_CQP;
      out->roi = e[k]->roi_regions > 0;   /* like FFmpeg: with CQP any ROI region count works */
      return 1;
    }
  return 0;
}

static inline const char *
vaapi_rc_name(int mode)
{
  switch (mode) {
  case VAAPI_FF_RC_CQP:  return "CQP";
  case VAAPI_FF_RC_CBR:  return "CBR";
  case VAAPI_FF_RC_VBR:  return "VBR";
  case VAAPI_FF_RC_QVBR: return "QVBR";
  default:               return "?";
  }
}

#endif
