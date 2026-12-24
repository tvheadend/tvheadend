/* unit test of the VAAPI rate control selection: gcc -o /tmp/t support/tests/vaapi_rc_test.c -Isrc/transcoding/codec && /tmp/t */
#include <stdio.h>
#include "vaapi_rc.h"

static int fails;

static void
chk(const char *name, vaapi_rc_caps_t n, vaapi_rc_caps_t l, int ok, int lp, int mode, int roi)
{
  vaapi_rc_choice_t c;
  int r = vaapi_rc_select(&n, &l, &c);

  if (r != ok || (ok && (c.low_power != lp || c.rc_mode != mode || c.roi != roi))) {
    printf("FAIL %s: ok %d lp %d mode %s roi %d\n", name, r, c.low_power, vaapi_rc_name(c.rc_mode), c.roi);
    fails++;
  } else
    printf("ok   %s -> %s\n", name, r ? (c.low_power ? "LP" : "full") : "none");
  if (r)
    printf("       %s %s roi=%d\n", c.low_power ? "low power" : "full", vaapi_rc_name(c.rc_mode), c.roi);
}

int
main(void)
{
  vaapi_rc_caps_t none = { 0 };
  vaapi_rc_caps_t cbr = { 1, VAAPI_RC_CBR | VAAPI_RC_CQP, 0, 0 };            /* production: EncSlice CBR (+CQP) */
  vaapi_rc_caps_t cbr_only = { 1, VAAPI_RC_CBR, 0, 0 };
  vaapi_rc_caps_t vbr = { 1, VAAPI_RC_CBR | VAAPI_RC_VBR | VAAPI_RC_CQP, 0, 0 };
  vaapi_rc_caps_t cqplp = { 1, VAAPI_RC_CQP, 16, 1 };                         /* local: EncSliceLP CQP + ROI */
  vaapi_rc_caps_t cqp_noroi = { 1, VAAPI_RC_CQP, 0, 0 };
  vaapi_rc_caps_t qvbr = { 1, VAAPI_RC_QVBR | VAAPI_RC_CQP, 0, 0 };
  vaapi_rc_caps_t vbrlp = { 1, VAAPI_RC_VBR | VAAPI_RC_CQP, 0, 0 };

  chk("production CBR + LP CQP", cbr, cqplp, 1, 0, VAAPI_FF_RC_CBR, 0);
  chk("CBR only", cbr_only, none, 1, 0, VAAPI_FF_RC_CBR, 0);
  chk("full VBR+CBR", vbr, cqplp, 1, 0, VAAPI_FF_RC_VBR, 0);
  chk("local LP CQP only", none, cqplp, 1, 1, VAAPI_FF_RC_CQP, 1);
  chk("CQP without ROI", none, cqp_noroi, 1, 1, VAAPI_FF_RC_CQP, 0);
  chk("full CQP only, LP CQP", cqp_noroi, cqplp, 1, 1, VAAPI_FF_RC_CQP, 1);
  chk("full CQP only", cqp_noroi, none, 1, 0, VAAPI_FF_RC_CQP, 0);
  chk("full CBR beats LP VBR", cbr, vbrlp, 1, 0, VAAPI_FF_RC_CBR, 0);
  chk("LP VBR when full has CQP only", cqp_noroi, vbrlp, 1, 1, VAAPI_FF_RC_VBR, 0);
  chk("QVBR after VBR/CBR", qvbr, cqplp, 1, 0, VAAPI_FF_RC_QVBR, 0);
  chk("no entrypoint", none, none, 0, 0, 0, 0);
  printf("%s\n", fails ? "FAILED" : "all passed");
  return fails != 0;
}
