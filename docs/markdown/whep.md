##WebRTC streaming (WHEP)

Tvheadend can stream live channels, timeshifted channels and recordings to
WebRTC clients (web browsers, Kodi with a WHEP capable PVR client) with the
WHEP protocol (RFC 9725). It is available when tvheadend is built with
`--enable-webrtc --enable-libdatachannel_static` (libdatachannel is built
from source and linked statically, a system library is not supported yet).

### Playing

* Endpoints: `POST /whep/channel/<uuid or number>` (live),
  `POST /whep/recording/<id or uuid>` and `POST /whep/session` (a session
  without a channel, which is tuned later). The body is the SDP offer
  (`Content-Type: application/sdp`); the answer comes back as `201 Created`
  with the session URL in `Location`. `DELETE` on that URL ends the session.
* The optional URL argument `profile=<name>` selects a stream profile instead
  of the automatic choice. The bandwidth adaptation keeps that profile.
* A recording that consists of several files (it was restarted while
  recording) plays as one, with one timeline over all files. When the
  streams of the files differ it is refused with `415 Unsupported Media Type`.
* Authentication is HTTP basic or digest, a persistent authentication code
  as bearer token (`Authorization: Bearer <code>`), or a ticket from the HTSP
  `getTicket` request with `whep=1` for clients that have an HTSP login only.
  Streaming rights are needed; recordings need the recorder rights.
* `GET /whep/player` is a test page for a web browser (`?prepare=0`: do not
  prepare the neighbouring channels); `GET /whep/channels` lists the channels
  the user may stream (JSON).

### Streams

H.264 and H.265 video is sent unchanged; a stream whose random access
points are not IDR pictures is rewritten without transcoding. The answer
lists every video codec of the offer that the server can send, the codec of
the first channel first. When a channel change brings the other codec, the
server switches the payload type of the video track within the session
(RFC 3264, RFC 8829) and keeps SSRC, sequence numbers and RTP timeline. Audio is sent
unchanged when the client's offer lists its codec, otherwise it is converted
to Opus. Other video is transcoded when the stream profiles allow it.

A data channel named `tvh-control` carries JSON messages: change the
channel (`tune`, no new negotiation), select audio tracks, pause, seek and
change the speed of timeshift and recordings, and stop. A live channel gets a
timeshift buffer only when the client asks for it (URL argument
`timeshift=1`, the `timeshift` capability in `hello`, or `timeshift` in
`tune`). The end of a recording is an `eof` event, with `nomedia` when a
seek before it gave nothing playable (another seek can follow). The server sends
stream, signal and descrambling information over it. A client that lists
`status` in its capabilities also gets `status` events while a subscription
starts (tuning, descrambler or input problems, retries) and when the server
gives up.

### Bandwidth adaptation

With *WebRTC: bandwidth adaptation* (General configuration) the server
estimates the bandwidth of the client (transport-wide congestion control,
REMB as fallback). Transcoded video follows the estimate; with *Full*, a
passed through stream switches to a transcode profile when the estimate is
too low and back when it recovers. VAAPI encoders use the rate control mode
the device supports. A switch which needs a new subscription is not made
while the timeshift buffer holds history: the new one would start empty.

*WebRTC: send pacing rate* spreads the packets of a video frame (and their
retransmissions) over time instead of sending them back to back at the speed
of the server's link, which a slower link of the client (e.g. a 100 Mbit/s
adapter) would drop from large keyframes. The rate is at least 3 x the stream
bitrate; 0 switches pacing off.

### Network

STUN and TURN servers, with a static password or a TURN shared secret
(coturn `use-auth-secret`), are set in the General configuration and sent to
the client in `Link` headers. The server itself relays through UDP TURN
servers only; TCP and TLS (`turns:`) servers are of use to the clients. The
maximum number of sessions (total and per user) is configurable.
