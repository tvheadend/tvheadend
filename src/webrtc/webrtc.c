/*
 *  tvheadend, WebRTC support (libdatachannel)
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
#include "webrtc/webrtc.h"
#include "webrtc/whep.h"
#include "webrtc/whip.h"

#include <rtc/rtc.h>

static void
webrtc_log_cb(rtcLogLevel level, const char *message)
{
  switch (level) {
  case RTC_LOG_FATAL:
  case RTC_LOG_ERROR:
    tvherror(LS_WEBRTC, "%s", message);
    break;
  case RTC_LOG_WARNING:
    tvhwarn(LS_WEBRTC, "%s", message);
    break;
  case RTC_LOG_INFO:
    tvhinfo(LS_WEBRTC, "%s", message);
    break;
  default:
    tvhtrace(LS_WEBRTC, "%s", message);
    break;
  }
}

void
webrtc_init(void)
{
  rtcInitLogger(RTC_LOG_WARNING, webrtc_log_cb);
  rtcPreload();
  whep_init();
  whip_init();
  tvhinfo(LS_WEBRTC, "libdatachannel initialized");
}

void
webrtc_done(void)
{
  whip_done();
  whep_done();
  rtcCleanup();
}
