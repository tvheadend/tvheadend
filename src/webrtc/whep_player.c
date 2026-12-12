/*
 *  tvheadend, WHEP browser test player (GET /whep/player)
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
#include "http.h"
#include "htsbuf.h"
#include "htsmsg_json.h"
#include "channels.h"
#include "webrtc/whep.h"

static const char whep_player_html[] =
  "<!DOCTYPE html>\n"
  "<html><head><meta charset=\"utf-8\"><title>tvheadend WHEP player</title>\n"
  "<style>\n"
  "body{font-family:sans-serif;background:#111;color:#ddd;margin:1em}\n"
  "#wrap{position:relative;display:inline-block;max-width:100%}\n"
  "video{max-width:100%;max-height:70vh;background:#000;display:block}\n"
  "#stats{position:absolute;left:6px;top:6px;background:rgba(0,0,0,.65);color:#0f0;\n"
  " font:12px monospace;padding:4px 6px;white-space:pre;pointer-events:none}\n"
  "#err{color:#f66;white-space:pre-wrap}\n"
  "select,button{font-size:1em;margin-right:.5em}\n"
  "</style></head><body>\n"
  "<h3>tvheadend WHEP player</h3>\n"
  "<p><select id=\"ch\"></select>\n"
  "<button id=\"play\">Play</button><button id=\"stop\">Stop</button>\n"
  "<button id=\"unmute\">Unmute</button></p>\n"
  "<div id=\"err\"></div>\n"
  "<div id=\"wrap\"><video id=\"v\" autoplay playsinline muted controls></video>\n"
  "<div id=\"stats\"></div></div>\n"
  "<script>\n"
  "'use strict';\n"
  "var $ = function (i) { return document.getElementById(i); };\n"
  "var pc = null, dc = null, loc = null, ready = null, timer = null, gen = 0;\n"
  "var rid = 0, pending = {}, prev = null, pj = null;\n"
  "var zapT0 = null, zapStart = null, zapMs = null, startInfo = '', lastSignal = '';\n"
  "var srvCaps = [], zapPrepared = false;\n"
  "\n"
  "function err(m) { $('err').textContent = m || ''; }\n"
  "\n"
  "/* a persistent auth code of the page (?auth=) goes on every API request */\n"
  "var authCode = new URLSearchParams(location.search).get('auth');\n"
  "function api(u) {\n"
  "  var x = new URL(u, location.href);\n"
  "  if (authCode) x.searchParams.set('auth', authCode);\n"
  "  return x.href;\n"
  "}\n"
  "\n"
  "function loadChannels() {\n"
  "  fetch(api('channels'), {credentials: 'same-origin'})\n"
  "    .then(function (r) {\n"
  "      if (!r.ok) throw new Error('channel list: HTTP ' + r.status + ' ' + r.statusText);\n"
  "      return r.json();\n"
  "    }).then(function (j) {\n"
  "      var s = $('ch');\n"
  "      (j.entries || []).forEach(function (e) {\n"
  "        var o = document.createElement('option');\n"
  "        o.value = e.uuid;\n"
  "        o.textContent = (e.number ? e.number + ' ' : '') + e.name;\n"
  "        s.appendChild(o);\n"
  "      });\n"
  "      s.selectedIndex = -1;\n"
  "    }).catch(function (e) { err(String(e)); });\n"
  "}\n"
  "\n"
  "function teardown() {\n"
  "  gen++;\n"
  "  if (timer) { clearInterval(timer); timer = null; }\n"
  "  if (loc) {\n"
  "    fetch(api(loc), {method: 'DELETE', credentials: 'same-origin', keepalive: true})\n"
  "      .catch(function () {});\n"
  "    loc = null;\n"
  "  }\n"
  "  Object.keys(pending).forEach(function (k) {\n"
  "    pending[k].rej(new Error('session closed')); delete pending[k];\n"
  "  });\n"
  "  if (pc) { pc.close(); pc = null; }\n"
  "  dc = null; ready = null;\n"
  "  $('v').srcObject = null;\n"
  "  $('stats').textContent = '';\n"
  "  prev = null; pj = null;\n"
  "  zapT0 = zapStart = zapMs = null; startInfo = lastSignal = '';\n"
  "}\n"
  "\n"
  "function gathered(p) {\n"
  "  return new Promise(function (res) {\n"
  "    if (p.iceGatheringState === 'complete') return res();\n"
  "    var done = function () { p.removeEventListener('icegatheringstatechange', ch); res(); };\n"
  "    var ch = function () { if (p.iceGatheringState === 'complete') done(); };\n"
  "    p.addEventListener('icegatheringstatechange', ch);\n"
  "    setTimeout(done, 2000);\n"
  "  });\n"
  "}\n"
  "\n"
  "/* control channel: request/reply with ids, events without */\n"
  "function send(type, o) {\n"
  "  return new Promise(function (res, rej) {\n"
  "    if (!dc || dc.readyState !== 'open') return rej(new Error('control channel not open'));\n"
  "    var id = ++rid, m = {id: id, type: type};\n"
  "    Object.keys(o || {}).forEach(function (k) { m[k] = o[k]; });\n"
  "    pending[id] = {res: res, rej: rej};\n"
  "    dc.send(JSON.stringify(m));\n"
  "    setTimeout(function () {\n"
  "      if (pending[id]) { delete pending[id]; rej(new Error(type + ': timeout')); }\n"
  "    }, 10000);\n"
  "  });\n"
  "}\n"
  "\n"
  "function onControl(ev) {\n"
  "  var m;\n"
  "  try { m = JSON.parse(ev.data); } catch (e) { return; }\n"
  "  if (m.type === 'reply') {\n"
  "    var p = pending[m.id];\n"
  "    if (!p) return;\n"
  "    delete pending[m.id];\n"
  "    if (m.ok) p.res(m); else p.rej(new Error(m.error || 'request failed'));\n"
  "  } else if (m.type === 'start') {\n"
  "    zapStart = performance.now() - (zapT0 === null ? performance.now() : zapT0);\n"
  "    var v = m.video ? m.video.codec + (m.video.passthrough ? ' (passthrough)' : ' (transcoded)') : 'none';\n"
  "    var a = m.audio ? m.audio.codec + (m.audio.transcoded ?\n"
  "      ' (transcoded from ' + m.audio.source + ')' : ' (passthrough)') : 'none';\n"
  "    startInfo = 'epoch ' + m.epoch + '  video: ' + v + '  audio: ' + a;\n"
  "    if (zapT0 !== null) zapPending = true;\n"
  "  } else if (m.type === 'stop') {\n"
  "    startInfo = 'stopped: ' + m.reason;\n"
  "  } else if (m.type === 'signal') {\n"
  "    lastSignal = 'signal: snr ' + m.snr + ' sig ' + m.signal + ' ber ' + m.ber + ' unc ' + m.unc;\n"
  "  }\n"
  "}\n"
  "var zapPending = false;\n"
  "\n"
  "/* ICE servers of the server (OPTIONS Link header), for browsers which need a relay;\n"
  " * fetched for each new peer connection, as the TURN credentials made from the\n"
  " * shared secret expire (a zap reuses the peer and needs none) */\n"
  "function iceServers() {\n"
  "  return fetch(api('session'), {method: 'OPTIONS', credentials: 'same-origin'}).then(function (r) {\n"
  "    var l = r.headers.get('Link') || '', out = [], m;\n"
  "    var re = /<([^>]+)>((?:[^<\"]|\"(?:[^\"\\\\]|\\\\.)*\")*)/g;\n"
  "    var par = function (s, n) {\n"
  "      var q = new RegExp(';\\\\s*' + n + '=\"((?:[^\"\\\\\\\\]|\\\\\\\\.)*)\"').exec(s);\n"
  "      return q ? q[1].replace(/\\\\(.)/g, '$1') : null;\n"
  "    };\n"
  "    while ((m = re.exec(l)) !== null) {\n"
  "      if (!/;\\s*rel=\"?ice-server\"?/.test(m[2])) continue;\n"
  "      var s = {urls: m[1]}, u = par(m[2], 'username'), c = par(m[2], 'credential');\n"
  "      if (u !== null) s.username = u;\n"
  "      if (c !== null) s.credential = c;\n"
  "      out.push(s);\n"
  "    }\n"
  "    return out;\n"
  "  }).catch(function () { return []; });\n"
  "}\n"
  "\n"
  "function connect() {\n"
  "  var my = ++gen, p = new RTCPeerConnection({iceServers: []});\n"
  "  pc = p;\n"
  "  dc = p.createDataChannel('tvh-control', {ordered: true});\n"
  "  dc.onmessage = onControl;\n"
  "  var opened = new Promise(function (res, rej) {\n"
  "    dc.onopen = res;\n"
  "    setTimeout(function () { rej(new Error('control channel did not open')); }, 15000);\n"
  "  });\n"
  "  p.addTransceiver('video', {direction: 'recvonly'});\n"
  "  p.addTransceiver('audio', {direction: 'recvonly'});\n"
  "  var ms = new MediaStream();\n"
  "  p.ontrack = function (e) {\n"
  "    ms.addTrack(e.track);\n"
  "    $('v').srcObject = ms;\n"
  "    $('v').play().catch(function () {});\n"
  "  };\n"
  "  ready = iceServers().then(function (s) {\n"
  "    if (my !== gen) throw 'aborted';\n"
  "    if (s.length) { try { p.setConfiguration({iceServers: s}); } catch (e) {} }\n"
  "    return p.createOffer();\n"
  "  }).then(function (o) { return p.setLocalDescription(o); })\n"
  "    .then(function () { return gathered(p); })\n"
  "    .then(function () {\n"
  "      if (my !== gen) throw 'aborted';\n"
  "      return fetch(api('session'), {\n"
  "        method: 'POST', credentials: 'same-origin',\n"
  "        headers: {'Content-Type': 'application/sdp'},\n"
  "        body: p.localDescription.sdp});\n"
  "    }).then(function (r) {\n"
  "      if (my !== gen) {\n"
  "        var al = r.ok && r.headers.get('Location');\n"
  "        if (al) fetch(api(al), {method: 'DELETE', credentials: 'same-origin'});\n"
  "        throw 'aborted';\n"
  "      }\n"
  "      if (!r.ok) {\n"
  "        return r.text().then(function (t) {\n"
  "          throw new Error('WHEP POST failed: HTTP ' + r.status + ' ' + r.statusText +\n"
  "                          (t ? '\\n' + t.replace(/<[^>]*>/g, ' ').trim() : ''));\n"
  "        });\n"
  "      }\n"
  "      var l = r.headers.get('Location');\n"
  "      if (l) loc = new URL(l, location.href).href;\n"
  "      return r.text();\n"
  "    }).then(function (sdp) {\n"
  "      if (my !== gen) throw 'aborted';\n"
  "      return p.setRemoteDescription({type: 'answer', sdp: sdp});\n"
  "    }).then(function () {\n"
  "      if (my !== gen) throw 'aborted';\n"
  "      timer = setInterval(function () { stats(p); }, 500);\n"
  "      return opened;\n"
  "    }).then(function () {\n"
  "      return send('hello', {version: 1});\n"
  "    }).then(function (r) {\n"
  "      srvCaps = r.caps || [];\n"
  "      if (my !== gen) throw 'aborted';\n"
  "    });\n"
  "  ready.catch(function (e) {\n"
  "    if (e !== 'aborted' && my === gen) { err(String(e)); teardown(); }\n"
  "  });\n"
  "  return ready;\n"
  "}\n"
  "\n"
  "function play() {\n"
  "  var uuid = $('ch').value;\n"
  "  if (!uuid) return;\n"
  "  err('');\n"
  "  zapT0 = performance.now(); zapStart = zapMs = null; zapPending = false; zapPrepared = false;\n"
  "  var my = gen;\n"
  "  (pc ? ready : connect())\n"
  "    .then(function () { return send('tune', {channel: uuid}); })\n"
  "    .then(function (r) {\n"
  "      if (r.epoch) startInfo = startInfo || ('epoch ' + r.epoch);\n"
  "      zapPrepared = !!r.prepared;\n"
  "      prepareNeighbours();\n"
  "    })\n"
  "    .catch(function (e) { if (e !== 'aborted') err('tune failed: ' + (e.message || e)); });\n"
  "}\n"
  "\n"
  "/* keep the next and the previous channel of the list subscribed (low priority) so that\n"
  "   zapping to them is instant */\n"
  "function prepareNeighbours() {\n"
  "  var s = $('ch'), n = s.options.length, i = s.selectedIndex;\n"
  "  if (srvCaps.indexOf('prepare') < 0 || n < 2 || i < 0 ||\n"
  "      new URLSearchParams(location.search).get('prepare') === '0') return;\n"
  "  var list = [s.options[(i + 1) % n].value];\n"
  "  if (n > 2) list.push(s.options[(i + n - 1) % n].value);\n"
  "  send('prepare', {channels: list}).catch(function () {});\n"
  "}\n"
  "\n"
  "function stats(p) {\n"
  "  p.getStats().then(function (rep) {\n"
  "    var codecs = {}, v = null, a = null, now = performance.now();\n"
  "    rep.forEach(function (r) {\n"
  "      if (r.type === 'codec') codecs[r.id] = r;\n"
  "      else if (r.type === 'inbound-rtp') { if (r.kind === 'video') v = r; else if (r.kind === 'audio') a = r; }\n"
  "    });\n"
  "    var cn = function (r) {\n"
  "      var c = r && codecs[r.codecId];\n"
  "      return c ? c.mimeType.replace(/^\\w+\\//, '') +\n"
  "        (c.sdpFmtpLine ? ' (' + c.sdpFmtpLine + ')' : '') : '-';\n"
  "    };\n"
  "    var l = ['state: ' + p.connectionState + ' / ice ' + p.iceConnectionState];\n"
  "    if (startInfo) l.push(startInfo);\n"
  "    l.push('video codec: ' + cn(v).split(' ')[0] + '   audio codec: ' + cn(a).split(' ')[0]);\n"
  "    if (v) {\n"
  "      var fps = v.framesPerSecond;\n"
  "      if (fps === undefined && prev && v.framesDecoded !== undefined)\n"
  "        fps = (v.framesDecoded - prev.f) * 1000 / (now - prev.t);\n"
  "      prev = {f: v.framesDecoded, t: now};\n"
  "      l.push('resolution: ' + (v.frameWidth || '?') + 'x' + (v.frameHeight || '?') +\n"
  "             '  fps: ' + (fps !== undefined ? fps.toFixed(1) : '?'));\n"
  "      l.push('framesDecoded: ' + v.framesDecoded + '  packetsLost: ' + v.packetsLost +\n"
  "             '  nack: ' + v.nackCount);\n"
  "      if (v.jitterBufferEmittedCount) {\n"
  "        var jb = v.jitterBufferDelay * 1000 / v.jitterBufferEmittedCount;\n"
  "        var cur = jb;\n"
  "        if (pj && v.jitterBufferEmittedCount > pj.n)\n"
  "          cur = (v.jitterBufferDelay - pj.d) * 1000 / (v.jitterBufferEmittedCount - pj.n);\n"
  "        pj = {d: v.jitterBufferDelay, n: v.jitterBufferEmittedCount};\n"
  "        l.push('jitter buffer: ' + cur.toFixed(0) + ' ms (avg ' + jb.toFixed(0) + ' ms)');\n"
  "      }\n"
  "    }\n"
  "    if (a) l.push('audio packetsLost: ' + a.packetsLost);\n"
  "    if (lastSignal) l.push(lastSignal);\n"
  "    l.push('zap time: ' + (zapMs === null ? '...' : zapMs.toFixed(0) + ' ms') +\n"
  "           (zapStart === null ? '' : '  (start event after ' + zapStart.toFixed(0) + ' ms)') +\n"
  "           (zapPrepared ? '  [prepared]' : ''));\n"
  "    $('stats').textContent = l.join('\\n');\n"
  "  }).catch(function () {});\n"
  "}\n"
  "\n"
  "/* zap time: channel selected -> first video frame after the start event */\n"
  "var vid = $('v');\n"
  "function zapCheck() {\n"
  "  if (zapT0 !== null && zapPending) {\n"
  "    zapMs = performance.now() - zapT0;\n"
  "    zapT0 = null; zapPending = false;\n"
  "  }\n"
  "}\n"
  "function vframe() {\n"
  "  zapCheck();\n"
  "  vid.requestVideoFrameCallback(vframe);\n"
  "}\n"
  "if (vid.requestVideoFrameCallback) vid.requestVideoFrameCallback(vframe);\n"
  "else vid.addEventListener('timeupdate', zapCheck);\n"
  "$('play').onclick = play;\n"
  "$('stop').onclick = function () { teardown(); };\n"
  "$('ch').onchange = play;\n"
  "$('unmute').onclick = function () { vid.muted = false; vid.play().catch(function () {}); };\n"
  "window.addEventListener('pagehide', teardown);\n"
  "loadChannels();\n"
  "</script></body></html>\n"
  ;

static int
whep_player_get(http_connection_t *hc, const char *remain, void *opaque)
{
  const char *q;

  if (hc->hc_cmd != HTTP_CMD_GET && hc->hc_cmd != HTTP_CMD_HEAD) {
    http_error(hc, HTTP_STATUS_BAD_REQUEST);
    return 0;
  }
  /* the page loads its data relative to its URL: one URL only (the query of "/?..." is left in hc_url) */
  if ((remain && remain[0] == '\0') ||
      (remain == NULL && (q = strchr(hc->hc_url, '?')) != NULL && q > hc->hc_url && q[-1] == '/')) {
    http_redirect(hc, "/whep/player", &hc->hc_req_args, 0);
    return 0;
  }
  if (remain)
    return HTTP_STATUS_NOT_FOUND;
  htsbuf_append_str(&hc->hc_reply, whep_player_html);
  http_output_content(hc, "text/html; charset=utf-8");
  return 0;
}

/* GET /whep/channels: the channels the user may stream (the /api needs web interface rights) */
static int
whep_player_channels(http_connection_t *hc, const char *remain, void *opaque)
{
  channel_t **chlist, *ch;
  htsmsg_t *l, *e, *m;
  char ubuf[UUID_HEX_SIZE], chnum[32];
  const char *num;
  char *json;
  int i, count = 0;

  if (hc->hc_cmd != HTTP_CMD_GET && hc->hc_cmd != HTTP_CMD_HEAD)
    return HTTP_STATUS_BAD_REQUEST;
  l = htsmsg_create_list();
  tvh_mutex_lock(&global_lock);
  chlist = channel_get_sorted_list("numname", 0, &count);
  for (i = 0; i < count; i++) {
    ch = chlist[i];
    if (http_access_verify_channel(hc, ACCESS_STREAMING, ch))
      continue;
    e = htsmsg_create_map();
    htsmsg_add_str(e, "uuid", channel_get_uuid(ch, ubuf));
    htsmsg_add_str(e, "name", channel_get_name(ch, channel_blank_name));
    num = channel_get_number_as_str(ch, chnum, sizeof(chnum));
    if (num)
      htsmsg_add_str(e, "number", num);
    htsmsg_add_msg(l, NULL, e);
  }
  tvh_mutex_unlock(&global_lock);
  free(chlist);
  m = htsmsg_create_map();
  htsmsg_add_msg(m, "entries", l);
  json = htsmsg_json_serialize_to_str(m, 0);
  htsmsg_destroy(m);
  htsbuf_append_str(&hc->hc_reply, json);
  free(json);
  http_output_content(hc, "application/json; charset=utf-8");
  return 0;
}

void
whep_player_init(void)
{
  http_path_add("/whep/player", NULL, whep_player_get, ACCESS_STREAMING);
  http_path_add("/whep/channels", NULL, whep_player_channels, ACCESS_STREAMING);
}
