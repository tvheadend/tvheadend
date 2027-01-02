/*
 *  IPTV Input: whip://<name>
 *
 *  Maps a WHIP publisher (POST /whip/<name>, see webrtc/whip.c) to an IPTV
 *  mux. The depacketized video (H.264/H.265, Annex B) is muxed unchanged
 *  into an MPEG transport stream; the audio (Opus, G.711) is decoded and
 *  encoded to AAC, which the transport stream layer and all streaming
 *  profiles know. The transport stream is delivered like the one of the
 *  libav input: through a pipe which wakes the IPTV thread pool.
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
#include "iptv_private.h"

#if ENABLE_LIBAV && ENABLE_WEBRTC

#include "libav.h"
#include "webrtc/whip.h"
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#if LIBAVCODEC_VERSION_MAJOR >= 59

#define WHIP_IO_SIZE   (188 * 100)
#define WHIP_MAX_QUEUE (5 * 1024 * 1024)

typedef struct {
  char             name[64];
  iptv_mux_t      *mux;
  tvh_mutex_t      lock;            /* sbuf */
  th_pipe_t        pipe;
  sbuf_t           sbuf;
  int              attached;
  int              pause;

  /* the muxer, only touched by the (serialized) sink callbacks */
  AVFormatContext *octx;
  uint8_t         *iobuf;
  AVStream        *vst, *ast;
  int              hdr;          /* the header is written */
  AVPacket        *pkt;
  /* audio: decoder -> resampler -> fifo -> AAC encoder */
  AVCodecContext  *adec, *aenc;
  SwrContext      *swr;
  AVAudioFifo     *fifo;
  AVFrame         *dframe, *rframe, *eframe;
  int64_t          a_pts;           /* 90 kHz, first sample of the fifo */
  int              a_valid;
  int              a_fill;          /* samples of silence for lost packets, ... */
  int64_t          a_fill_tl;       /* ... inserted at this time (90 kHz) */
  int              arate;
  int              acodec_alaw;
  whip_stream_info_t info;          /* of the running muxer */
  int64_t          tl_end;          /* end of the timeline (90 kHz) over all publisher sessions */
  int64_t          tl_off;          /* session pts -> timeline */
  int              tl_valid;
  int              dump;            /* TVH_WHIP_DUMP=<file>: copy of the stream (debugging) */
} iptv_whip_priv_t;

/* output: transport stream bytes ---------------------------------------- */

#if LIBAVFORMAT_VERSION_MAJOR > 60
static int
iptv_whip_write(void *opaque, const uint8_t *buf, int size)
#else
static int
iptv_whip_write(void *opaque, uint8_t *buf, int size)
#endif
{
  iptv_whip_priv_t *w = opaque;

  if (size <= 0)
    return 0;
  if (w->dump >= 0 && write(w->dump, buf, size)) {};
  tvh_mutex_lock(&w->lock);
  if (!w->pause && w->sbuf.sb_ptr < WHIP_MAX_QUEUE) {
    sbuf_append(&w->sbuf, buf, size);
    if (write(w->pipe.wr, "", 1)) {};
  }
  tvh_mutex_unlock(&w->lock);
  return size;
}

/* sink callbacks (one at a time, never under global_lock) ---------------- */

static void
iptv_whip_close_mux(iptv_whip_priv_t *w)
{
  if (w->octx) {
    if (w->hdr)
      av_write_trailer(w->octx);
    w->hdr = 0;
    if (w->octx->pb) {
      av_freep(&w->octx->pb->buffer);
      avio_context_free(&w->octx->pb);
    }
    avformat_free_context(w->octx);
    w->octx = NULL;
  }
  w->vst = w->ast = NULL;
  avcodec_free_context(&w->adec);
  avcodec_free_context(&w->aenc);
  swr_free(&w->swr);
  if (w->fifo) {
    av_audio_fifo_free(w->fifo);
    w->fifo = NULL;
  }
  av_frame_free(&w->dframe);
  av_frame_free(&w->rframe);
  av_frame_free(&w->eframe);
  av_packet_free(&w->pkt);
  w->a_valid = 0;
}

/* publisher pts (us) -> the timeline of the mux, which continues over reconnects */
static int64_t
iptv_whip_tl(iptv_whip_priv_t *w, int64_t pts_us)
{
  int64_t t = pts_us * 9 / 100;

  if (!w->tl_valid) {
    w->tl_valid = 1;
    w->tl_off = (w->tl_end ? w->tl_end + 90000 : 0) - t;
  }
  t += w->tl_off;
  if (t > w->tl_end)
    w->tl_end = t;
  return t;
}

static int
iptv_whip_audio_init(iptv_whip_priv_t *w, const whip_stream_info_t *info)
{
  /* G.711 is decoded here (the libav build of tvheadend has no PCM decoders) */
  int pcm = info->acodec != WHIP_A_OPUS;
  const AVCodec *dec = pcm ? NULL : avcodec_find_decoder(AV_CODEC_ID_OPUS),
                *enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
  AVChannelLayout layout;
  int ret;

  if ((!pcm && dec == NULL) || enc == NULL) {
    tvherror(LS_IPTV, "whip: %s%s not available in libav", (pcm || dec) ? "" : "Opus decoder ",
             enc ? "" : "AAC encoder");
    return -1;
  }
  av_channel_layout_default(&layout, info->achannels);
  w->arate = info->arate;
  w->acodec_alaw = info->acodec == WHIP_A_PCMA;

  if (dec) {
    w->adec = avcodec_alloc_context3(dec);
    if (w->adec == NULL)
      goto fail;
    w->adec->sample_rate = info->arate;
    av_channel_layout_copy(&w->adec->ch_layout, &layout);
    if ((ret = avcodec_open2(w->adec, dec, NULL)) < 0) {
      tvherror(LS_IPTV, "whip: audio decoder: %s", av_err2str(ret));
      goto fail;
    }
  }
  w->aenc = avcodec_alloc_context3(enc);
  if (w->aenc == NULL)
    goto fail;
  w->aenc->sample_fmt = AV_SAMPLE_FMT_FLTP;
  w->aenc->sample_rate = info->arate;
  av_channel_layout_copy(&w->aenc->ch_layout, &layout);
  w->aenc->bit_rate = info->achannels > 1 ? 128000 : 64000;
  w->aenc->time_base = (AVRational){1, info->arate};
  w->aenc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  if ((ret = avcodec_open2(w->aenc, enc, NULL)) < 0) {
    tvherror(LS_IPTV, "whip: AAC encoder: %s", av_err2str(ret));
    goto fail;
  }
  if ((ret = swr_alloc_set_opts2(&w->swr, &layout, AV_SAMPLE_FMT_FLTP, info->arate,
                                 &layout, w->adec ? w->adec->sample_fmt : AV_SAMPLE_FMT_S16,
                                 info->arate, 0, NULL)) < 0 ||
      swr_init(w->swr) < 0) {
    tvherror(LS_IPTV, "whip: audio resampler");
    goto fail;
  }
  w->fifo = av_audio_fifo_alloc(w->aenc->sample_fmt, w->aenc->ch_layout.nb_channels, 4096);
  w->dframe = av_frame_alloc();
  w->rframe = av_frame_alloc();
  w->eframe = av_frame_alloc();
  if (!w->fifo || !w->dframe || !w->rframe || !w->eframe)
    goto fail;
  av_channel_layout_uninit(&layout);
  return 0;
fail:
  av_channel_layout_uninit(&layout);
  return -1;
}

static int
iptv_whip_start(void *opaque, const whip_stream_info_t *info)
{
  iptv_whip_priv_t *w = opaque;
  int ret;

  w->tl_valid = 0;
  if (w->octx && !memcmp(&w->info, info, sizeof(*info))) {
    /* the same publisher again: the transport stream goes on (continuity of
     * counters, PCR and timestamps), only the audio chain starts anew */
    if (w->adec)
      avcodec_flush_buffers(w->adec);
    if (w->fifo)
      av_audio_fifo_reset(w->fifo);
    w->a_valid = 0;
    tvhinfo(LS_IPTV, "whip: %s: publisher started again", w->name);
    return 0;
  }
  iptv_whip_close_mux(w);
  w->info = *info;
  avformat_alloc_output_context2(&w->octx, NULL, "mpegts", NULL);
  if (w->octx == NULL)
    return -1;
  w->iobuf = av_malloc(WHIP_IO_SIZE);
  if (w->iobuf == NULL)
    goto fail;
  w->octx->pb = avio_alloc_context(w->iobuf, WHIP_IO_SIZE, AVIO_FLAG_WRITE, w, NULL,
                                   iptv_whip_write, NULL);
  if (w->octx->pb == NULL) {
    av_freep(&w->iobuf);       /* not owned by an AVIOContext (which would free it) */
    goto fail;
  }
  w->iobuf = NULL;             /* from here on owned by octx->pb */
  w->octx->flags |= AVFMT_FLAG_FLUSH_PACKETS;
  w->octx->max_delay = 100000;                 /* PCR lead of the transport stream (us) */
  w->octx->max_interleave_delta = 500000;      /* publisher audio/video skew we sort out (us) */
  w->pkt = av_packet_alloc();
  if (w->pkt == NULL)
    goto fail;

  if (info->vcodec) {
    w->vst = avformat_new_stream(w->octx, NULL);
    if (w->vst == NULL)
      goto fail;
    w->vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    w->vst->codecpar->codec_id = info->vcodec == WHIP_V_H265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    w->vst->time_base = (AVRational){1, 90000};
  }
  if (info->acodec) {
    if (iptv_whip_audio_init(w, info))
      goto fail;
    w->ast = avformat_new_stream(w->octx, NULL);
    if (w->ast == NULL)
      goto fail;
    avcodec_parameters_from_context(w->ast->codecpar, w->aenc);
    w->ast->time_base = (AVRational){1, 90000};
  }
  if ((ret = avformat_write_header(w->octx, NULL)) < 0) {
    tvherror(LS_IPTV, "whip: %s: unable to write the header: %s", w->name, av_err2str(ret));
    goto fail;
  }
  w->hdr = 1;
  tvhinfo(LS_IPTV, "whip: %s: publisher started (video %s, audio %s -> AAC)", w->name,
          info->vcodec == WHIP_V_H265 ? "H265" : info->vcodec ? "H264" : "none",
          info->acodec == WHIP_A_OPUS ? "Opus" : info->acodec == WHIP_A_PCMU ? "PCMU" :
          info->acodec == WHIP_A_PCMA ? "PCMA" : "none");
  return 0;
fail:
  iptv_whip_close_mux(w);
  return -1;
}

static void
iptv_whip_stop_sink(void *opaque)
{
  iptv_whip_priv_t *w = opaque;

  tvhinfo(LS_IPTV, "whip: %s: publisher ended", w->name);
  /* the muxer stays: a reconnecting publisher continues the transport stream */
}

static void
iptv_whip_video(void *opaque, const uint8_t *data, size_t len, int64_t pts, int key)
{
  iptv_whip_priv_t *w = opaque;
  AVPacket *p = w->pkt;
  int ret;

  if (w->octx == NULL || w->vst == NULL)
    return;
  if (av_new_packet(p, len) < 0)
    return;
  memcpy(p->data, data, len);
  p->stream_index = w->vst->index;
  p->pts = p->dts = iptv_whip_tl(w, pts);
  if (key)
    p->flags |= AV_PKT_FLAG_KEY;
  ret = av_interleaved_write_frame(w->octx, p);
  if (ret < 0)
    tvhwarn(LS_IPTV, "whip: %s: video mux error: %s", w->name, av_err2str(ret));
  av_packet_unref(p);
}

static void
iptv_whip_encode(iptv_whip_priv_t *w, AVFrame *f)
{
  AVPacket *p = w->pkt;
  int ret;

  if (avcodec_send_frame(w->aenc, f) < 0)
    return;
  while ((ret = avcodec_receive_packet(w->aenc, p)) >= 0) {
    p->stream_index = w->ast->index;
    p->pts = p->dts = av_rescale_q(p->pts, w->aenc->time_base, w->ast->time_base);
    p->duration = 0;
    ret = av_interleaved_write_frame(w->octx, p);
    if (ret < 0)
      tvhwarn(LS_IPTV, "whip: %s: audio mux error: %s (pts %"PRId64" size %d)", w->name,
              av_err2str(ret), p->pts, p->size);
    av_packet_unref(p);
  }
}

/* G.711 samples into dframe (S16, mono) */
static int
iptv_whip_g711(iptv_whip_priv_t *w, const uint8_t *d, size_t len, int alaw)
{
  AVFrame *f = w->dframe;
  int16_t *o;
  size_t i;

  av_frame_unref(f);
  f->format = AV_SAMPLE_FMT_S16;
  f->sample_rate = w->arate;
  av_channel_layout_default(&f->ch_layout, 1);
  f->nb_samples = len;
  if (av_frame_get_buffer(f, 0) < 0)
    return -1;
  o = (int16_t *)f->data[0];
  for (i = 0; i < len; i++) {
    int v = d[i], t, seg;

    if (alaw) {
      v ^= 0x55;
      t = (v & 0x0f) << 4;
      seg = (v & 0x70) >> 4;
      switch (seg) {
      case 0:  t += 8; break;
      case 1:  t += 0x108; break;
      default: t += 0x108; t <<= seg - 1; break;
      }
      o[i] = (v & 0x80) ? t : -t;
    } else {
      v = ~v;
      t = (((v & 0x0f) << 3) + 0x84) << ((v & 0x70) >> 4);
      o[i] = (v & 0x80) ? (0x84 - t) : (t - 0x84);
    }
  }
  return 0;
}

/* silence for lost audio packets, in the format of the fifo (that of the encoder) */
static void
iptv_whip_silence(iptv_whip_priv_t *w, int n)
{
  enum AVSampleFormat fmt = w->aenc->sample_fmt;
  int ch = w->aenc->ch_layout.nb_channels;
  uint8_t **buf = NULL;

  if (n <= 0 || av_samples_alloc_array_and_samples(&buf, NULL, ch, n, fmt, 0) < 0)
    return;
  av_samples_set_silence(buf, 0, n, ch, fmt);
  av_audio_fifo_write(w->fifo, (void **)buf, n);
  av_freep(&buf[0]);
  av_freep(&buf);
}

static void
iptv_whip_audio(void *opaque, const uint8_t *data, size_t len, int64_t pts)
{
  iptv_whip_priv_t *w = opaque;
  AVPacket *in;
  int ret, fs, first = 1;

  if (w->octx == NULL || w->ast == NULL)
    return;
  if (w->adec) {
    in = av_packet_alloc();
    if (in == NULL || av_new_packet(in, len) < 0) {
      av_packet_free(&in);
      return;
    }
    memcpy(in->data, data, len);
    ret = avcodec_send_packet(w->adec, in);
    av_packet_free(&in);
    if (ret < 0)
      return;
  } else if (iptv_whip_g711(w, data, len, w->acodec_alaw)) {
    return;
  }
  while (w->adec ? avcodec_receive_frame(w->adec, w->dframe) >= 0 : w->dframe->nb_samples > 0) {
    int64_t implied, gap, tl = iptv_whip_tl(w, pts);
    int n = w->dframe->nb_samples;

    /*
     * The timeline of the audio is counted in samples from the first frame; the
     * publisher timestamps are only used to jump forward over a gap (never back:
     * the muxer needs increasing timestamps, a burst of packets has equal ones).
     * Lost packets (above 10 ms) are filled with silence, which keeps A/V in sync;
     * a packet which comes late (reordered) into such silence is dropped.
     */
    implied = tl - (int64_t)av_audio_fifo_size(w->fifo) * 90000 / w->arate;
    gap = implied - w->a_pts;
    if (w->a_fill && tl - w->a_fill_tl > 18000)
      w->a_fill = 0;
    if (!w->a_valid) {
      w->a_pts = implied;
      w->a_valid = 1;
      w->a_fill = 0;
    } else if (gap > 90000) {
      av_audio_fifo_reset(w->fifo);
      w->a_pts = tl;
      w->a_fill = 0;
    } else if (gap > 900) {
      int k = gap * w->arate / 90000;
      iptv_whip_silence(w, k);
      w->a_fill = MIN(w->a_fill + k, w->arate / 10);   /* reordering needs a few frames */
      w->a_fill_tl = tl;
    } else if (first && gap < -900 && w->a_fill >= n) {
      w->a_fill -= n;
      goto next;
    }
    av_frame_unref(w->rframe);
    w->rframe->format = AV_SAMPLE_FMT_FLTP;
    w->rframe->sample_rate = w->arate;
    av_channel_layout_copy(&w->rframe->ch_layout, &w->aenc->ch_layout);
    w->rframe->nb_samples = n;
    if (av_frame_get_buffer(w->rframe, 0) >= 0 && swr_convert_frame(w->swr, w->rframe, w->dframe) >= 0)
      av_audio_fifo_write(w->fifo, (void **)w->rframe->extended_data, w->rframe->nb_samples);
next:
    first = 0;
    av_frame_unref(w->dframe);
    if (!w->adec)
      break;
  }
  fs = w->aenc->frame_size ?: 1024;
  while (av_audio_fifo_size(w->fifo) >= fs) {
    av_frame_unref(w->eframe);
    w->eframe->format = AV_SAMPLE_FMT_FLTP;
    w->eframe->sample_rate = w->arate;
    av_channel_layout_copy(&w->eframe->ch_layout, &w->aenc->ch_layout);
    w->eframe->nb_samples = fs;
    if (av_frame_get_buffer(w->eframe, 0) < 0)
      break;
    if (av_audio_fifo_read(w->fifo, (void **)w->eframe->extended_data, fs) < fs)
      break;
    /* the encoder time base is 1/rate: convert from the 90 kHz of the timeline */
    w->eframe->pts = w->a_pts * w->arate / 90000;
    w->a_pts += (int64_t)fs * 90000 / w->arate;
    iptv_whip_encode(w, w->eframe);
  }
}

static const whip_sink_ops_t iptv_whip_ops = {
  .start = iptv_whip_start,
  .video = iptv_whip_video,
  .audio = iptv_whip_audio,
  .stop  = iptv_whip_stop_sink,
};

/* handler ---------------------------------------------------------------- */

static int
iptv_whip_start_handler
  ( iptv_input_t *mi, iptv_mux_t *im, const char *raw, const url_t *url )
{
  iptv_whip_priv_t *w;
  const char *n = raw, *dump;
  size_t l;
  int r;

  if (strncmp(n, "whip://", 7) == 0)
    n += 7;
  l = strcspn(n, "?/#");
  if (l == 0 || l >= sizeof(w->name)) {
    tvherror(LS_IPTV, "%s - whip: invalid name [%s]", im->mm_nicename, raw);
    return SM_CODE_TUNING_FAILED;
  }
  w = tvh_calloc(1, sizeof(*w));
  memcpy(w->name, n, l);
  w->mux = im;
  dump = getenv("TVH_WHIP_DUMP");
  w->dump = dump ? open(dump, O_WRONLY | O_CREAT | O_TRUNC, 0600) : -1;
  tvh_mutex_init(&w->lock, NULL);
  sbuf_init(&w->sbuf);
  tvh_pipe(O_NONBLOCK, &w->pipe);
  r = whip_sink_attach(w->name, &iptv_whip_ops, w);
  if (r) {
    if (r == WHIP_ATTACH_BADNAME)
      tvherror(LS_IPTV, "%s - whip: [%s] is not a valid name (letters, digits, '.', '_', '-', at most 63)",
               im->mm_nicename, w->name);
    else
      tvherror(LS_IPTV, "%s - whip: [%s] is already used by another mux", im->mm_nicename, w->name);
    close(w->pipe.rd);
    close(w->pipe.wr);
    if (w->dump >= 0)
      close(w->dump);
    sbuf_free(&w->sbuf);
    free(w);
    return SM_CODE_TUNING_FAILED;
  }
  w->attached = 1;
  im->im_opaque = w;
  im->mm_iptv_fd = w->pipe.rd;
  iptv_input_fd_started(mi, im);
  iptv_input_mux_started(mi, im, 1);
  return 0;
}

static void
iptv_whip_stop_handler ( iptv_input_t *mi, iptv_mux_t *im )
{
  iptv_whip_priv_t *w = im->im_opaque;

  if (w == NULL)
    return;
  im->im_opaque = NULL;
  whip_sink_detach(w->name, w);     /* waits for the callbacks, closes the muxer */
  iptv_whip_close_mux(w);
  /* the read end is im->mm_iptv_fd, which iptv_input_close_fds() closes */
  close(w->pipe.wr);
  if (w->dump >= 0)
    close(w->dump);
  sbuf_free(&w->sbuf);
  tvh_mutex_destroy(&w->lock);
  free(w);
}

static ssize_t
iptv_whip_read ( iptv_input_t *mi, iptv_mux_t *im )
{
  iptv_whip_priv_t *w = im->im_opaque;
  char buf[256];
  ssize_t ret;

  if (w == NULL)
    return 0;
  tvh_mutex_lock(&w->lock);
  ret = w->sbuf.sb_ptr;
  sbuf_append_from_sbuf(&im->mm_iptv_buffer, &w->sbuf);
  sbuf_reset(&w->sbuf, WHIP_IO_SIZE * 4);
  if (read(w->pipe.rd, buf, sizeof(buf))) {};
  tvh_mutex_unlock(&w->lock);
  return ret;
}

static void
iptv_whip_pause ( iptv_input_t *mi, iptv_mux_t *im, int pause )
{
  iptv_whip_priv_t *w = im->im_opaque;

  if (w)
    atomic_set(&w->pause, pause);
}

void
iptv_whip_init ( void )
{
  static iptv_handler_t ih[] = {
    {
      .scheme = "whip",
      .buffer_limit = 5000,
      .start  = iptv_whip_start_handler,
      .stop   = iptv_whip_stop_handler,
      .read   = iptv_whip_read,
      .pause  = iptv_whip_pause,
    },
  };
  iptv_handler_register(ih, ARRAY_SIZE(ih));
  whip_sink_available();
}

#else
void iptv_whip_init ( void ) { }
#endif /* LIBAVCODEC_VERSION_MAJOR >= 59 */

#else
void iptv_whip_init ( void ) { }
#endif
