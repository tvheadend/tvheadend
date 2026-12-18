// whip-pub: minimal WHIP publisher for tests (libdatachannel).
//   whip-pub <url> --video <fifo.h264> [--audio <fifo.ogg>|--pcmu <fifo.ulaw>] [--token T] [--seconds N]
// video: Annex B H.264 with access unit delimiters (ffmpeg -bsf:v h264_metadata=aud=insert -f h264),
// audio: Ogg Opus (ffmpeg -c:a libopus -f ogg) or raw G.711 mu-law 8 kHz mono (-f mulaw).
// Build: g++ -std=c++17 -DRTC_STATIC -I<libdatachannel>/include whip-pub.cpp -o whip-pub <libdatachannel.a libjuice.a libsrtp2.a libusrsctp.a> -lssl -lcrypto -lpthread
// Pace with ffmpeg -re. Timestamps are taken from the arrival time of the data.
#include <rtc/rtc.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netdb.h>
#include <openssl/ssl.h>

using namespace std::chrono;
static const char *urlArg;

// tiny HTTP/1.1 client (plain or TLS) -------------------------------------
struct Resp { int code = 0; std::string loc, link, body; };
static Resp http(const std::string &method, const std::string &url, const std::string &ctype,
                 const std::string &body, const std::string &token) {
  Resp r;
  bool tls = url.rfind("https://", 0) == 0;
  std::string rest = url.substr(tls ? 8 : 7);
  auto slash = rest.find('/');
  std::string hp = rest.substr(0, slash), path = slash == std::string::npos ? "/" : rest.substr(slash);
  std::string host = hp, port = tls ? "443" : "80";
  auto c = hp.rfind(':');
  if (c != std::string::npos) { host = hp.substr(0, c); port = hp.substr(c + 1); }
  addrinfo hints{}, *ai; hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &ai)) return r;
  int fd = socket(ai->ai_family, SOCK_STREAM, 0);
  if (connect(fd, ai->ai_addr, ai->ai_addrlen)) { close(fd); return r; }
  SSL_CTX *ctx = nullptr; SSL *ssl = nullptr;
  if (tls) {
    ctx = SSL_CTX_new(TLS_client_method());      // test tool: no certificate verification
    ssl = SSL_new(ctx); SSL_set_fd(ssl, fd);
    if (SSL_connect(ssl) != 1) { close(fd); return r; }
  }
  std::string req = method + " " + path + " HTTP/1.1\r\nHost: " + hp + "\r\nConnection: close\r\n";
  if (!token.empty()) req += "Authorization: Bearer " + token + "\r\n";
  if (!ctype.empty()) req += "Content-Type: " + ctype + "\r\n";
  req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  auto wr = [&](const void *b, size_t n) { return tls ? SSL_write(ssl, b, n) : (int)write(fd, b, n); };
  auto rd = [&](void *b, size_t n) { return tls ? SSL_read(ssl, b, n) : (int)read(fd, b, n); };
  wr(req.data(), req.size());
  std::string all; char buf[4096]; int n;
  while ((n = rd(buf, sizeof(buf))) > 0) all.append(buf, n);
  if (ssl) SSL_free(ssl);
  if (ctx) SSL_CTX_free(ctx);
  close(fd); freeaddrinfo(ai);
  auto he = all.find("\r\n\r\n");
  if (all.size() < 12 || he == std::string::npos) return r;
  r.code = atoi(all.c_str() + 9);
  std::string h = all.substr(0, he);
  auto find = [&](const char *k) { auto p = h.find(std::string("\r\n") + k + ": "); if (p == std::string::npos) return std::string();
    p += 4 + strlen(k); return h.substr(p, h.find("\r\n", p) - p); };
  r.loc = find("Location"); r.link = find("Link"); r.body = all.substr(he + 4);
  return r;
}

static std::string absUrl(const std::string &base, const std::string &loc) {
  if (loc.rfind("http", 0) == 0) return loc;
  auto p = base.find('/', base.find("//") + 2);
  return base.substr(0, p) + loc;
}

// input -------------------------------------------------------------------
static bool readFull(int fd, void *b, size_t n) {
  size_t o = 0; while (o < n) { ssize_t r = read(fd, (char *)b + o, n - o); if (r <= 0) return false; o += r; } return true;
}

int main(int argc, char **argv) {
  if (argc < 3) { fprintf(stderr, "usage: whip-pub <url> --video F [--audio F.ogg|--pcmu F] [--token T] [--seconds N] [--stop-after-delete]\n"); return 2; }
  std::string url = argv[1], vf, af, pf, token; int secs = 0;
  for (int i = 2; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--video") vf = argv[++i]; else if (a == "--audio") af = argv[++i];
    else if (a == "--pcmu") pf = argv[++i]; else if (a == "--token") token = argv[++i];
    else if (a == "--seconds") secs = atoi(argv[++i]);
  }
  rtc::InitLogger(rtc::LogLevel::Warning);
  rtc::PeerConnection pc{rtc::Configuration()};
  auto t0 = steady_clock::now();
  auto nowTs = [&](uint32_t clock) { return (uint32_t)(duration_cast<microseconds>(steady_clock::now() - t0).count() * clock / 1000000); };

  std::shared_ptr<rtc::Track> vt, at;
  std::shared_ptr<rtc::RtpPacketizationConfig> vcfg, acfg;
  std::shared_ptr<rtc::RtcpSrReporter> vsr, asr;
  if (!vf.empty()) {
    rtc::Description::Video v("video", rtc::Description::Direction::SendOnly);
    v.addH264Codec(96, "profile-level-id=42e01f;packetization-mode=1;level-asymmetry-allowed=1");
    v.addSSRC(0x11111111, "pub");
    vt = pc.addTrack(v);
    vcfg = std::make_shared<rtc::RtpPacketizationConfig>(0x11111111, "pub", 96, 90000);
    auto pk = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::LongStartSequence, vcfg);
    vsr = std::make_shared<rtc::RtcpSrReporter>(vcfg);
    pk->addToChain(vsr);
    pk->addToChain(std::make_shared<rtc::RtcpNackResponder>());
    pk->addToChain(std::make_shared<rtc::PliHandler>([] { fprintf(stderr, "PLI\n"); }));
    vt->setMediaHandler(pk);
  }
  bool opus = !af.empty();
  if (opus || !pf.empty()) {
    rtc::Description::Audio a("audio", rtc::Description::Direction::SendOnly);
    if (opus) a.addOpusCodec(111); else a.addPCMUCodec(0);
    a.addSSRC(0x22222222, "pub");
    at = pc.addTrack(a);
    acfg = std::make_shared<rtc::RtpPacketizationConfig>(0x22222222, "pub", opus ? 111 : 0, opus ? 48000 : 8000);
    std::shared_ptr<rtc::MediaHandler> pk;
    if (opus) pk = std::make_shared<rtc::OpusRtpPacketizer>(acfg);
    else pk = std::make_shared<rtc::RtpPacketizer>(acfg);
    asr = std::make_shared<rtc::RtcpSrReporter>(acfg);
    pk->addToChain(asr);
    at->setMediaHandler(pk);
  }
  std::mutex m; std::condition_variable cv; bool gathered = false, connected = false, failed = false;
  pc.onGatheringStateChange([&](rtc::PeerConnection::GatheringState s) {
    if (s == rtc::PeerConnection::GatheringState::Complete) { std::lock_guard<std::mutex> l(m); gathered = true; cv.notify_all(); } });
  pc.onStateChange([&](rtc::PeerConnection::State s) {
    std::lock_guard<std::mutex> l(m);
    if (s == rtc::PeerConnection::State::Connected) connected = true;
    if (s == rtc::PeerConnection::State::Failed || s == rtc::PeerConnection::State::Closed) failed = true;
    cv.notify_all(); });
  pc.setLocalDescription();
  { std::unique_lock<std::mutex> l(m); cv.wait_for(l, seconds(5), [&] { return gathered; }); }
  auto offer = pc.localDescription();
  Resp r = http("POST", url, "application/sdp", std::string(*offer), token);
  fprintf(stderr, "POST -> %d Location=%s Link=%s\n", r.code, r.loc.c_str(), r.link.c_str());
  if (r.code != 201) { fprintf(stderr, "%s\n", r.body.substr(0, 200).c_str()); return 10 + (r.code == 409); }
  std::string res = absUrl(url, r.loc);
  pc.setRemoteDescription(rtc::Description(r.body, rtc::Description::Type::Answer));
  { std::unique_lock<std::mutex> l(m); if (!cv.wait_for(l, seconds(10), [&] { return connected || failed; }) || failed) { fprintf(stderr, "no connection\n"); return 12; } }
  fprintf(stderr, "connected\n");

  std::thread vth, ath;
  bool stop = false;
  if (vt) vth = std::thread([&] {
    int fd = open(vf.c_str(), O_RDONLY); if (fd < 0) return;
    std::string au; uint8_t b; int zeros = 0; uint64_t frames = 0;
    std::vector<uint8_t> buf(65536);
    std::string pending;
    auto flush = [&](const std::string &a) {
      if (a.size() < 8 || !vt->isOpen()) return;
      uint32_t ts = nowTs(90000);
      vcfg->timestamp = ts; 
      rtc::FrameInfo fi(ts);
      try { vt->sendFrame(reinterpret_cast<const std::byte *>(a.data()), a.size(), fi); } catch (...) {}
      frames++;
    };
    ssize_t n;
    while (!stop && (n = read(fd, buf.data(), buf.size())) > 0) {
      for (ssize_t i = 0; i < n; i++) {
        pending.push_back((char)buf[i]);
        // AU boundary: start code + NAL type 9 (AUD) begins the next unit
        size_t s = pending.size();
        if (s >= 5 && (uint8_t)pending[s - 5] == 0 && (uint8_t)pending[s - 4] == 0 && (uint8_t)pending[s - 3] == 0 &&
            (uint8_t)pending[s - 2] == 1 && (buf[i] & 0x1f) == 9 && s > 5 + 8) {
          std::string a = pending.substr(0, s - 5); pending = pending.substr(s - 5); flush(a);
        }
      }
    }
    close(fd); (void)au; (void)b; (void)zeros;
  });
  if (at && !pf.empty()) ath = std::thread([&] {
    int fd = open(pf.c_str(), O_RDONLY); if (fd < 0) return;
    uint8_t buf[160]; uint32_t ts = 0; auto st = steady_clock::now(); acfg->timestamp = 0;
    while (!stop && readFull(fd, buf, 160)) {
      try { acfg->timestamp = ts; at->send(reinterpret_cast<const std::byte *>(buf), 160); } catch (...) {}
      ts += 160;
    }
    close(fd); (void)st;
  });
  if (at && opus) ath = std::thread([&] {
    int fd = open(af.c_str(), O_RDONLY); if (fd < 0) return;
    // Ogg pages -> Opus packets (skip OpusHead/OpusTags)
    std::string partial; int pktno = 0; uint32_t ts = 0;
    for (;;) {
      uint8_t h[27]; if (!readFull(fd, h, 27)) break;
      if (memcmp(h, "OggS", 4)) break;
      int nseg = h[26]; uint8_t seg[255]; if (!readFull(fd, seg, nseg)) break;
      for (int i = 0; i < nseg; i++) {
        std::string d(seg[i], 0); if (seg[i] && !readFull(fd, &d[0], seg[i])) return;
        partial += d;
        if (seg[i] < 255) {
          if (pktno++ >= 2 && !partial.empty()) {
            int samples = 960; int cfg = (uint8_t)partial[0] >> 3; int c = (uint8_t)partial[0] & 3;
            static const int base[32] = {480,960,1920,2880,480,960,1920,2880,480,960,1920,2880,480,960,480,960,
              120,240,480,960,120,240,480,960,120,240,480,960,120,240,480,960};
            samples = base[cfg] * (c == 0 ? 1 : c == 3 ? ((uint8_t)partial[1] & 63) : 2);
            // sample clock (an Ogg page carries many packets), anchored at the first packet
            static uint32_t abase = nowTs(48000);
            acfg->timestamp = abase + ts;
            try { at->send(reinterpret_cast<const std::byte *>(partial.data()), partial.size()); } catch (...) {}
            ts += samples;
          }
          partial.clear();
        }
      }
    }
    close(fd); (void)ts;
  });

  auto end = steady_clock::now() + seconds(secs ? secs : 100000);
  while (steady_clock::now() < end) {
    { std::unique_lock<std::mutex> l(m); if (cv.wait_for(l, milliseconds(500), [&] { return failed; })) break; }
   
  }
  stop = true;
  Resp d = http("DELETE", res, "", "", token);
  fprintf(stderr, "DELETE -> %d\n", d.code);
  _exit(0);
}
