##WHIP ingest: WebRTC publishers as IPTV inputs

Encoders, cameras and browsers which speak WHIP (RFC 9725) can push WebRTC
into tvheadend. Every stream appears as an IPTV mux, so it gets services,
channels, recording, timeshift and all output formats (HTSP, HTTP, WHEP).

### Publishing

* Endpoint: `POST /whip/<name>` with `Content-Type: application/sdp` (the
  offer). The answer comes back as `201 Created` with a `Location` of
  `/whip/<name>/<id>` and an `ETag`; `PATCH` on it takes trickled ICE
  candidates (an `If-Match` has to match the `ETag`), `DELETE` ends the
  session. `<name>` consists of letters, digits, `.`, `_`
  and `-`.
* Authorization: an access entry with the right *WHIP publish* (HTTP basic
  or digest), or a persistent authentication code (bearer token,
  `Authorization: Bearer <code>`) of a user whose access entry has it.
* A second publisher for a name which is live gets `409 Conflict`. A
  session whose media stopped for 5 seconds may be replaced by a new POST.
* Codecs: H.264 and H.265 video; Opus, PCMU and PCMA audio. The offer is
  answered with exactly one video and one audio codec, offers without a
  supported codec get `406`. VP8, VP9 and AV1 are not accepted (they cannot
  be carried in an MPEG transport stream).
* STUN/TURN servers of the WHEP settings are announced in `Link` headers.

### Mapping a stream to a channel

Create an IPTV network (or use an existing one) and add a mux with the URL
`whip://<name>`. Scan it while the publisher is live; the service then can be
mapped to a channel like any other. The publisher may disconnect and come
back: the transport stream continues, the mux stays tuned. A `whip://` URL
is always served by the WHIP input, also when the network or the mux has
*Use A/V library* enabled.

Inside, the video is muxed unchanged into an MPEG transport stream and the
audio is converted to AAC (Opus and G.711 are decoded and encoded again).

### Test publisher

`support/whip-pub` contains a small publisher based on libdatachannel for
tests (build line in its header). ffmpeg feeds it through FIFOs (H.264 Annex B
with AUD, Ogg Opus or raw mu-law).

### Limitations

* Audio and video are synchronized by the arrival time of the first frames
  (RTCP sender reports are not evaluated), so the lip sync is as good as the
  publisher's own latency difference between audio and video.
* The endpoint exists only in builds with IPTV and libavcodec 59 or newer
  (the `whip://` input needs them).
* Lost RTP packets are not retransmitted (no NACK); use a good network or
  rely on the next key frame.
* B-frames are not supported (timestamps are decode timestamps).
