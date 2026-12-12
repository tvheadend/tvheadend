/*
 * Unit test of whip_sdp_filter() and whip_vparam_merge(), built with AddressSanitizer by
 *   make whip-sdp-test
 * (an LF-only offer used to overflow the output buffer).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "webrtc/whip.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* an offer with LF only line ends and 'pad' extra attribute lines */
static char *
mkoffer(int pad, const char *eol, int final_eol)
{
  size_t cap = 65536 + (size_t)pad * 64;
  char *s = malloc(cap), *p = s;
  int i;

/* the buffer is large enough for every offer built here */
#define PUT(...) do { int n_ = snprintf(p, cap - (size_t)(p - s), __VA_ARGS__); \
                      if (n_ < 0 || (size_t)n_ >= cap - (size_t)(p - s)) abort(); \
                      p += n_; } while (0)
#define L(...) do { PUT(__VA_ARGS__); PUT("%s", eol); } while (0)
  L("v=0");
  L("o=- 1 2 IN IP4 127.0.0.1");
  L("s=-");
  L("t=0 0");
  L("m=video 9 UDP/TLS/RTP/SAVPF 96 97 98");
  L("a=mid:0");
  L("a=sendonly");
  for (i = 0; i < pad / 2; i++)
    L("a=x%d:y", i);
  L("a=rtpmap:96 VP8/90000");
  L("a=rtpmap:97 H264/90000");
  L("a=fmtp:97 packetization-mode=1;profile-level-id=42e01f");
  L("a=rtpmap:98 H265/90000");
  L("a=rtcp-fb:97 nack");
  L("m=audio 9 UDP/TLS/RTP/SAVPF 111 0");
  L("a=mid:1");
  for (i = 0; i < pad / 2; i++)
    L("a=y%d:z", i);
  L("a=rtpmap:111 opus/48000/2");
  L("a=rtpmap:0 PCMU/8000");
  if (!final_eol)
    p -= strlen(eol);
  *p = '\0';
  return s;
}

static void
run(int pad, const char *eol, int final_eol, int expect_ok)
{
  char *offer = mkoffer(pad, eol, final_eol), *out;
  whip_stream_info_t info;
  char mid0[32], err[160] = "";

  out = whip_sdp_filter(offer, &info, mid0, sizeof(mid0), err, sizeof(err));
  CHECK((out != NULL) == expect_ok);
  if (out) {
    CHECK(info.vcodec == WHIP_V_H264);
    CHECK(info.acodec == WHIP_A_OPUS);
    CHECK(strstr(out, "m=video 9 UDP/TLS/RTP/SAVPF 97\r\n") != NULL);
    CHECK(strstr(out, "VP8") == NULL);
    CHECK(strstr(out, "PCMU") == NULL);
    CHECK(strcmp(mid0, "0") == 0);
    CHECK(strlen(out) > 0 && out[strlen(out) - 1] == '\n');
  }
  free(out);
  free(offer);
}

int
main(void)
{
  static const int pads[] = { 0, 10, 64, 66, 130, 192, 200, 400, 3000 };
  size_t i;

  for (i = 0; i < sizeof(pads) / sizeof(pads[0]); i++) {
    run(pads[i], "\n", 1, 1);       /* LF only: the overflow case (200 lines and more) */
    run(pads[i], "\n", 0, 1);       /* no final line end */
    run(pads[i], "\r\n", 1, 1);
  }
  run(8000, "\n", 1, 0);            /* too many lines: an error, not a truncation */

  /* a degenerate m= line (fewer than three blanks) must stay inside the buffer */
  {
    char err[160] = "", mid0[32];
    whip_stream_info_t info;
    char *out = whip_sdp_filter("v=0\nm=audio\na=rtpmap:111 opus/48000/2\n", &info, mid0,
                                sizeof(mid0), err, sizeof(err));
    free(out);
  }
  /* an inactive video section: answered, but the stream info has audio only (no keyframe gate) */
  {
    char err[160] = "", mid0[32];
    whip_stream_info_t info;
    char *out = whip_sdp_filter("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 97\r\na=mid:0\r\na=inactive\r\n"
                                "a=rtpmap:97 H264/90000\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:1\r\n"
                                "a=sendonly\r\na=rtpmap:111 opus/48000/2\r\n", &info, mid0,
                                sizeof(mid0), err, sizeof(err));
    CHECK(out != NULL);
    if (out) {
      CHECK(info.vcodec == WHIP_V_NONE);
      CHECK(info.acodec == WHIP_A_OPUS);
      CHECK(strstr(out, "m=video 9 UDP/TLS/RTP/SAVPF 97\r\n") != NULL);
    }
    free(out);
    /* nothing sent at all (session level recvonly) */
    out = whip_sdp_filter("v=0\r\na=recvonly\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
                          "a=rtpmap:111 opus/48000/2\r\n", &info, mid0, sizeof(mid0), err, sizeof(err));
    CHECK(out == NULL);
    free(out);
  }

  /* a disabled video section (port 0) is not ingested, a bundle-only one (port 0 as well) is */
  {
    static const char *const v[2] = { "", "a=bundle-only\r\n" };
    char err[160] = "", mid0[32], offer[512];
    whip_stream_info_t info;
    char *out;
    int o;

    for (o = 0; o < 2; o++) {
      snprintf(offer, sizeof(offer), "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:0\r\n"
               "a=sendonly\r\na=rtpmap:111 opus/48000/2\r\nm=video 0 UDP/TLS/RTP/SAVPF 97\r\n"
               "a=mid:1\r\n%sa=sendonly\r\na=rtpmap:97 H264/90000\r\n", v[o]);
      out = whip_sdp_filter(offer, &info, mid0, sizeof(mid0), err, sizeof(err));
      CHECK(out != NULL);
      if (out) {
        CHECK(info.acodec == WHIP_A_OPUS);
        CHECK(info.vcodec == (o ? WHIP_V_H264 : WHIP_V_NONE));
      }
      free(out);
    }
  }

  /* a sending and an inactive H.264 section (either order): both answered, the sending one ingested */
  {
    static const char *const v[2] = {
      "m=video 9 UDP/TLS/RTP/SAVPF 97\r\na=mid:%d\r\na=sendonly\r\na=rtpmap:97 H264/90000\r\n",
      "m=video 9 UDP/TLS/RTP/SAVPF 97\r\na=mid:%d\r\na=inactive\r\na=rtpmap:97 H264/90000\r\n" };
    char err[160] = "", mid0[32], offer[512], s0[160], s1[160];
    whip_stream_info_t info;
    char *out;
    int o;

    for (o = 0; o < 2; o++) {
      snprintf(s0, sizeof(s0), v[o], 0);
      snprintf(s1, sizeof(s1), v[!o], 1);
      snprintf(offer, sizeof(offer), "v=0\r\n%s%sm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:2\r\n"
               "a=sendonly\r\na=rtpmap:111 opus/48000/2\r\n", s0, s1);
      out = whip_sdp_filter(offer, &info, mid0, sizeof(mid0), err, sizeof(err));
      CHECK(out != NULL);
      if (out) {
        CHECK(info.vcodec == WHIP_V_H264 && strcmp(info.vmid, o ? "1" : "0") == 0);
        CHECK(info.acodec == WHIP_A_OPUS && strcmp(info.amid, "2") == 0);
        CHECK(strstr(out, "a=mid:0\r\n") != NULL && strstr(out, "a=mid:1\r\n") != NULL);
        CHECK(strstr(out, "a=inactive\r\n") != NULL);
      }
      free(out);
    }
  }

  /* static G.711 payload types without a=rtpmap; Opus still preferred when offered */
  {
    char err[160] = "", mid0[32];
    whip_stream_info_t info;
    char *out = whip_sdp_filter("v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 0 8\r\na=mid:0\r\na=sendonly\r\n",
                                &info, mid0, sizeof(mid0), err, sizeof(err));
    CHECK(out != NULL);
    if (out) {
      CHECK(info.acodec == WHIP_A_PCMU && info.arate == 8000);
      CHECK(strstr(out, "m=audio 9 UDP/TLS/RTP/SAVPF 0\r\na=mid:0\r\na=sendonly\r\na=rtpmap:0 PCMU/8000\r\n") != NULL);
    }
    free(out);
    out = whip_sdp_filter("v=0\nm=audio 9 UDP/TLS/RTP/SAVPF 8\na=mid:0\n", &info, mid0, sizeof(mid0),
                          err, sizeof(err));
    CHECK(out != NULL && info.acodec == WHIP_A_PCMA && strstr(out, "a=rtpmap:8 PCMA/8000\r\n") != NULL);
    free(out);
    out = whip_sdp_filter("v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 0 111\r\na=rtpmap:111 opus/48000/2\r\n",
                          &info, mid0, sizeof(mid0), err, sizeof(err));
    CHECK(out != NULL && info.acodec == WHIP_A_OPUS && strstr(out, "PCMU") == NULL &&
          strstr(out, "SAVPF 111\r\n") != NULL);
    free(out);
    /* 10 and 80 are not 0 / 8 */
    out = whip_sdp_filter("v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 10 80\r\n", &info, mid0, sizeof(mid0),
                          err, sizeof(err));
    CHECK(out == NULL);
    free(out);
  }
  /* parameter sets of the SDP (sprop-*): Annex B, VPS/SPS/PPS in that order, invalid base64 left out */
  {
    static const unsigned char pps264[] = { 0, 0, 0, 1, 0x68, 0xcb, 0x8c, 0xb2 };
    char err[160] = "", mid0[32];
    whip_stream_info_t info;
    char *out = whip_sdp_filter("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96 98\r\na=mid:0\r\n"
                                "a=rtpmap:96 H264/90000\r\n"
                                "a=fmtp:96 packetization-mode=1; sprop-parameter-sets=Z0LAHg==,aMuMsg==\r\n"
                                "a=rtpmap:98 H265/90000\r\n",
                                &info, mid0, sizeof(mid0), err, sizeof(err));
    CHECK(out != NULL && info.vcodec == WHIP_V_H264);
    CHECK(info.vparam_len == 8 + sizeof(pps264));
    CHECK(memcmp(info.vparam, "\0\0\0\1\x67\x42\xc0\x1e", 8) == 0);
    CHECK(memcmp(info.vparam + 8, pps264, sizeof(pps264)) == 0);
    free(out);
    out = whip_sdp_filter("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 98\r\na=mid:0\r\n"
                          "a=rtpmap:98 H265/90000\r\n"
                          "a=fmtp:98 sprop-pps=RAHA;sprop-sps=QgEB,!!;sprop-vps=QAEM\r\n",
                          &info, mid0, sizeof(mid0), err, sizeof(err));
    CHECK(out != NULL && info.vcodec == WHIP_V_H265);
    CHECK(info.vparam_len == 21);
    CHECK(memcmp(info.vparam, "\0\0\0\1\x40\x01\x0c\0\0\0\1\x42\x01\x01\0\0\0\1\x44\x01\xc0", 21) == 0);
    free(out);
    out = whip_sdp_filter("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 98\r\na=rtpmap:98 H265/90000\r\n",
                          &info, mid0, sizeof(mid0), err, sizeof(err));
    CHECK(out != NULL && info.vparam_len == 0);
    free(out);
  }
  /* in band parameter sets: those of the access unit replace the known ones of their type */
  {
    static const uint8_t cur[] = { 0, 0, 0, 1, 0x40, 1,  0, 0, 0, 1, 0x42, 1,  0, 0, 0, 1, 0x44, 1 };
    static const uint8_t pps[] = { 0, 0, 1, 0x44, 2, 0, 0, 0, 1, 0x26, 1, 0xaf };
    static const uint8_t all[] = { 0, 0, 0, 1, 0x40, 1,  0, 0, 0, 1, 0x42, 1,  0, 0, 0, 1, 0x44, 2 };
    static const uint8_t sps264[] = { 0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x65, 0x88 };
    uint8_t out[64];

    CHECK(whip_vparam_types(WHIP_V_H265, pps, sizeof(pps)) == 4);
    CHECK(whip_vparam_types(WHIP_V_H265, cur, sizeof(cur)) == WHIP_VPARAM_ALL(WHIP_V_H265));
    CHECK(whip_vparam_merge(WHIP_V_H265, cur, sizeof(cur), pps, sizeof(pps), out, sizeof(out)) == sizeof(all));
    CHECK(memcmp(out, all, sizeof(all)) == 0);
    CHECK(whip_vparam_merge(WHIP_V_H265, cur, sizeof(cur), pps, sizeof(pps), out, 17) == 0);
    /* nothing known yet: the SPS alone */
    CHECK(whip_vparam_merge(WHIP_V_H264, NULL, 0, sps264, sizeof(sps264), out, sizeof(out)) == 6);
    CHECK(memcmp(out, sps264, 6) == 0);
  }
  printf(fails ? "whip_sdp_test: %d FAILED\n" : "whip_sdp_test: all ok\n", fails);
  return fails != 0;
}
