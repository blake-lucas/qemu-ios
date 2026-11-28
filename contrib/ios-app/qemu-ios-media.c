/*
 * Media conversion for the apps' media import (qemu-ios-media.h): probe a user's file, then make an MP4 the
 * guest's Music and Videos apps play (AAC-LC sound, H.264 Baseline/Main picture through libx264).
 *
 * It lives in the engine library because FFmpeg is already linked into it for the guest's media decoders, so the
 * apps ship one copy. hw/arm/meson.build compiles it rather than the make-shared scripts: meson knows FFmpeg's
 * include paths and links its libraries on every host, and without them (IT_HAVE_MEDIA unset) the same file
 * compiles to stubs that say this build can't convert. Nothing here touches the machine, so a helper process may
 * load the library only to call these functions.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qnum.h"
#include "qapi/error.h"
#include <glib/gstdio.h>
#include "qemu-ios-media.h"

#ifdef IT_HAVE_MEDIA
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#endif

#define MEDIA_MAX_DIMENSION 8192

static char *media_json(QDict *dict)
{
    GString *json = qobject_to_json(QOBJECT(dict));

    qobject_unref(dict);
    return g_string_free(json, false);
}

static char *media_failure(const char *error)
{
    QDict *dict = qdict_new();

    qdict_put_bool(dict, "ok", false);
    qdict_put_str(dict, "error", error);
    return media_json(dict);
}

void qemu_ios_media_free(char *result)
{
    g_free(result);
}

#ifndef IT_HAVE_MEDIA

int qemu_ios_media_api(void)
{
    return 0;
}

char *qemu_ios_media_probe(const char *path, const char *cover_path)
{
    return media_failure("This build can't convert media.");
}

char *qemu_ios_media_convert(const char *request_json, qemu_ios_media_progress progress, void *opaque)
{
    return media_failure("This build can't convert media.");
}

#else

int qemu_ios_media_api(void)
{
    return 1;
}

static const char ERR_READ[] = "The file couldn't be read.";
static const char ERR_NOTHING[] = "The file has no sound or picture LightTouch can use.";
static const char ERR_WRITE[] = "The converted file couldn't be written.";

/* The first stream of a kind that holds media: not a cover picture, not a codec FFmpeg doesn't know. */
static int media_first_stream(AVFormatContext *fmt, enum AVMediaType type)
{
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        const AVStream *st = fmt->streams[i];

        if (st->codecpar->codec_type == type && st->codecpar->codec_id != AV_CODEC_ID_NONE &&
            !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            return i;
        }
    }
    return -1;
}

/* Degrees to turn the picture clockwise to stand it upright (0, 90, 180, 270), as the display matrix says. */
static int media_rotation(const AVStream *st)
{
    const AVPacketSideData *sd = av_packet_side_data_get(st->codecpar->coded_side_data,
                                                         st->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    double theta;

    if (!sd || sd->size < 9 * sizeof(int32_t)) {
        return 0;
    }
    /* av_display_rotation_get() is counterclockwise. */
    theta = -av_display_rotation_get((const int32_t *)sd->data);
    if (!isfinite(theta)) {
        return 0;
    }
    return (int)((lround(theta / 90.0) % 4 + 4) % 4) * 90;
}

static int media_open_input(const char *path, AVFormatContext **fmt)
{
    *fmt = NULL;
    if (!path || !*path || avformat_open_input(fmt, path, NULL, NULL) < 0) {
        return -1;
    }
    if (avformat_find_stream_info(*fmt, NULL) < 0) {
        avformat_close_input(fmt);
        return -1;
    }
    return 0;
}

static int64_t media_duration_ms(const AVFormatContext *fmt)
{
    if (fmt->duration == AV_NOPTS_VALUE || fmt->duration <= 0) {
        return 0;
    }
    return av_rescale(fmt->duration, 1000, AV_TIME_BASE);
}

/* Tags can hold anything (ID3v1 is Latin-1); the JSON must stay UTF-8. */
static void media_put_tags(QDict *tags, const AVDictionary *metadata)
{
    const AVDictionaryEntry *entry = NULL;

    while ((entry = av_dict_iterate(metadata, entry))) {
        g_autofree char *valid_key = g_utf8_make_valid(entry->key, -1);
        g_autofree char *key = g_utf8_strdown(valid_key, -1);

        if (*key && !qdict_haskey(tags, key)) {
            g_autofree char *value = g_utf8_make_valid(entry->value ? entry->value : "", -1);

            qdict_put_str(tags, key, value);
        }
    }
}

static void media_put_name(QDict *dict, const char *key, const char *name)
{
    if (name) {
        qdict_put_str(dict, key, name);
    } else {
        qdict_put_null(dict, key);
    }
}

static QDict *media_probe_audio(const AVStream *st)
{
    const AVCodecParameters *par = st->codecpar;
    QDict *audio = qdict_new();

    qdict_put_str(audio, "codec", avcodec_get_name(par->codec_id));
    media_put_name(audio, "profile", avcodec_profile_name(par->codec_id, par->profile));
    qdict_put_int(audio, "sample_rate", par->sample_rate);
    qdict_put_int(audio, "channels", par->ch_layout.nb_channels);
    qdict_put_int(audio, "bit_rate", par->bit_rate);
    return audio;
}

static AVRational media_frame_rate(const AVStream *st)
{
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
        return st->avg_frame_rate;
    }
    if (st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0) {
        return st->r_frame_rate;
    }
    return (AVRational){ 0, 1 };
}

static QDict *media_probe_video(const AVStream *st)
{
    const AVCodecParameters *par = st->codecpar;
    QDict *video = qdict_new();

    qdict_put_str(video, "codec", avcodec_get_name(par->codec_id));
    media_put_name(video, "profile", avcodec_profile_name(par->codec_id, par->profile));
    if (par->level == AV_LEVEL_UNKNOWN) {
        qdict_put_null(video, "level");
    } else {
        qdict_put_int(video, "level", par->level);
    }
    qdict_put_int(video, "width", par->width);
    qdict_put_int(video, "height", par->height);
    qdict_put(video, "fps", qnum_from_double(av_q2d(media_frame_rate(st))));
    media_put_name(video, "pix_fmt", av_get_pix_fmt_name(par->format));
    qdict_put_int(video, "rotation", media_rotation(st));
    qdict_put_int(video, "b_frames", par->video_delay);
    return video;
}

char *qemu_ios_media_probe(const char *path, const char *cover_path)
{
    AVFormatContext *fmt;
    QDict *result, *tags;
    const AVStream *cover = NULL;
    int audio, video;

    if (media_open_input(path, &fmt) < 0) {
        return media_failure(ERR_READ);
    }
    audio = media_first_stream(fmt, AVMEDIA_TYPE_AUDIO);
    video = media_first_stream(fmt, AVMEDIA_TYPE_VIDEO);
    for (unsigned i = 0; i < fmt->nb_streams && !cover; i++) {
        const AVStream *st = fmt->streams[i];

        if ((st->disposition & AV_DISPOSITION_ATTACHED_PIC) && st->attached_pic.size > 0) {
            cover = st;
        }
    }
    if (audio < 0 && video < 0) {
        avformat_close_input(&fmt);
        return media_failure(ERR_NOTHING);
    }
    if (cover && cover_path && *cover_path &&
        !g_file_set_contents(cover_path, (const char *)cover->attached_pic.data, cover->attached_pic.size, NULL)) {
        avformat_close_input(&fmt);
        return media_failure("The file's artwork couldn't be saved.");
    }

    result = qdict_new();
    qdict_put_bool(result, "ok", true);
    qdict_put_str(result, "format", fmt->iformat->name);
    qdict_put_int(result, "duration_ms", media_duration_ms(fmt));
    if (audio >= 0) {
        qdict_put(result, "audio", media_probe_audio(fmt->streams[audio]));
    } else {
        qdict_put_null(result, "audio");
    }
    if (video >= 0) {
        qdict_put(result, "video", media_probe_video(fmt->streams[video]));
    } else {
        qdict_put_null(result, "video");
    }
    qdict_put_bool(result, "cover", cover != NULL);
    tags = qdict_new();
    /* The container's tags win; Ogg and Opus keep theirs on the audio stream. */
    media_put_tags(tags, fmt->metadata);
    if (audio >= 0) {
        media_put_tags(tags, fmt->streams[audio]->metadata);
    }
    qdict_put(result, "tags", tags);
    avformat_close_input(&fmt);
    return media_json(result);
}

/* Conversion. */

typedef enum MediaMode {
    MEDIA_NONE,
    MEDIA_COPY,
    MEDIA_ENCODE,
} MediaMode;

typedef struct MediaStream {
    MediaMode mode;
    AVStream *in;
    AVStream *out;
    AVCodecContext *dec;
    AVCodecContext *enc;
    int64_t start;    /* the input's start, in the input stream's time base */
    int64_t last_dts; /* copy: the last DTS written, in the output time base */
    int64_t shift;    /* added to the stream's times after a cut (media_follow) */
    int64_t end_ms;   /* where the stream's output ends */

    /* Picture. */
    int rotation;
    int width, height; /* the encoded, upright size */
    SwsContext *sws;
    AVFrame *scaled;  /* the picture at its encoded size, before turning */
    AVFrame *upright; /* what the encoder gets */
    int64_t last_slot;

    /* Sound. */
    SwrContext *swr;
    int swr_format, swr_rate;
    AVChannelLayout swr_layout;
    AVAudioFifo *fifo;
    AVFrame *chunk;
    uint8_t **samples;
    int samples_room;
    int64_t next_pts;
    bool pts_started;
} MediaStream;

typedef struct MediaJob {
    const char *input;
    const char *output;
    int threads;

    int64_t audio_bit_rate;
    int audio_rate, audio_channels;

    int max_width, max_height;
    double max_fps;
    const char *profile, *level, *preset;
    double crf;
    int64_t max_bit_rate;

    qemu_ios_media_progress progress;
    void *opaque;
    int64_t total_ms;
    int64_t last_report_us;
    bool cancelled;

    AVFormatContext *ifmt;
    AVFormatContext *ofmt;
    bool output_created;
    MediaStream audio, video;
    AVPacket *pkt;
    AVPacket *encoded;
    AVFrame *frame;
    const char *error;
} MediaJob;

static int media_fail(MediaJob *job, const char *error)
{
    if (!job->error) {
        job->error = error;
    }
    return -1;
}

static int64_t media_number(QDict *dict, const char *key, int64_t fallback)
{
    QNum *num = dict ? qobject_to(QNum, qdict_get(dict, key)) : NULL;
    int64_t value;
    double real;

    if (!num) {
        return fallback;
    }
    if (qnum_get_try_int(num, &value)) {
        return value;
    }
    real = qnum_get_double(num);
    return isfinite(real) && fabs(real) < 1e15 ? (int64_t)real : fallback;
}

static double media_real(QDict *dict, const char *key, double fallback)
{
    QNum *num = dict ? qobject_to(QNum, qdict_get(dict, key)) : NULL;
    double real = num ? qnum_get_double(num) : fallback;

    return isfinite(real) ? real : fallback;
}

static const char *media_string(QDict *dict, const char *key, const char *fallback)
{
    const char *value = dict ? qdict_get_try_str(dict, key) : NULL;

    return value && *value ? value : fallback;
}

static int media_parse_mode(QDict *dict, const char *encode, MediaMode *mode)
{
    const char *value = media_string(dict, "mode", "none");

    if (!strcmp(value, "none")) {
        *mode = MEDIA_NONE;
    } else if (!strcmp(value, "copy")) {
        *mode = MEDIA_COPY;
    } else if (!strcmp(value, encode)) {
        *mode = MEDIA_ENCODE;
    } else {
        return -1;
    }
    return 0;
}

static int media_parse_request(MediaJob *job, QDict *request)
{
    QDict *audio = qobject_to(QDict, qdict_get(request, "audio"));
    QDict *video = qobject_to(QDict, qdict_get(request, "video"));

    job->input = media_string(request, "input", NULL);
    job->output = media_string(request, "output", NULL);
    if (!job->input || !job->output || media_parse_mode(audio, "aac", &job->audio.mode) < 0 ||
        media_parse_mode(video, "h264", &job->video.mode) < 0) {
        return media_fail(job, "The conversion request isn't valid.");
    }
    if (!strcmp(job->input, job->output)) {
        return media_fail(job, "The converted file can't replace the original.");
    }
    job->threads = (int)MIN(MAX(media_number(request, "threads", 0), 0), 64);

    job->audio_bit_rate = MIN(MAX(media_number(audio, "bit_rate", 128000), 16000), 512000);
    job->audio_rate = (int)MIN(MAX(media_number(audio, "sample_rate", 0), 0), 96000);
    job->audio_channels = (int)MIN(MAX(media_number(audio, "channels", 0), 0), 2);

    job->max_width = (int)media_number(video, "max_width", 640);
    job->max_height = (int)media_number(video, "max_height", 480);
    if (job->max_width <= 0 || job->max_width > MEDIA_MAX_DIMENSION) {
        job->max_width = MEDIA_MAX_DIMENSION;
    }
    if (job->max_height <= 0 || job->max_height > MEDIA_MAX_DIMENSION) {
        job->max_height = MEDIA_MAX_DIMENSION;
    }
    job->max_fps = media_real(video, "max_fps", 30);
    job->profile = media_string(video, "profile", "baseline");
    job->level = media_string(video, "level", "3.0");
    job->preset = media_string(video, "preset", "veryfast");
    job->crf = MIN(MAX(media_real(video, "crf", 21), 0), 51);
    job->max_bit_rate = MAX(media_number(video, "max_bit_rate", 0), 0);
    return 0;
}

static void media_report(MediaJob *job, bool force)
{
    int64_t now = av_gettime_relative();
    int64_t done = MAX(job->audio.end_ms, job->video.end_ms);

    if (!job->progress || job->cancelled || (!force && now - job->last_report_us < 100000)) {
        return;
    }
    job->last_report_us = now;
    if (job->total_ms > 0) {
        done = MIN(done, job->total_ms);
    }
    if (job->progress(job->opaque, MAX(done, 0), job->total_ms)) {
        job->cancelled = true;
    }
}

static void media_note_end(MediaStream *ms, const AVPacket *pkt)
{
    int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;

    if (ts != AV_NOPTS_VALUE) {
        ms->end_ms = MAX(ms->end_ms, av_rescale_q(ts + MAX(pkt->duration, 0), ms->out->time_base, (AVRational){ 1, 1000 }));
    }
}

static int media_write(MediaJob *job, MediaStream *ms, AVPacket *pkt)
{
    pkt->stream_index = ms->out->index;
    media_note_end(ms, pkt);
    if (av_interleaved_write_frame(job->ofmt, pkt) < 0) {
        return media_fail(job, ERR_WRITE);
    }
    return 0;
}

/*
 * Damaged or spliced files jump in time. A jump of over ten seconds that lands past the end of the file (its length
 * unknown: ten minutes on), or ten seconds back, is taken as a cut: the stream goes on right after its last time,
 * so one broken timestamp can't make an hours-long file. Times running steadily past an estimated length (VBR MP3,
 * concatenated streams) are left alone. ts and last are in tb; returns ts corrected, keeping the shift.
 */
/* ts (in the input stream's time base) from the input's start, in tb; hostile values can't overflow. */
static int64_t media_offset(const MediaStream *ms, int64_t ts, AVRational tb)
{
    int64_t bound = INT64_C(1) << 60;

    return av_rescale_q(MIN(MAX(ts, -bound), bound) - ms->start, ms->in->time_base, tb);
}

static int64_t media_follow(MediaStream *ms, int64_t ts, int64_t last, AVRational tb, int64_t total_ms)
{
    const AVRational ms_tb = { 1, 1000 };
    int64_t back = av_rescale_q(10000, ms_tb, tb);
    int64_t end = total_ms > 0 ? av_rescale_q(total_ms + 10000, ms_tb, tb) : INT64_MAX;
    int64_t ahead = total_ms > 0 ? INT64_MAX : av_rescale_q(600000, ms_tb, tb);
    int64_t bound = INT64_C(1) << 60;

    ts = MIN(MAX(ts, -bound), bound) + ms->shift;
    if (last == AV_NOPTS_VALUE) {
        if (ts > end) {
            ms->shift -= ts;
            ts = 0;
        }
    } else if ((ts > end && ts - last > back) || ts - last > ahead || last - ts > back) {
        ms->shift += last + 1 - ts;
        ts = last + 1;
    }
    return ts;
}

/* Copy one packet, its times moved to start at the input's start and kept increasing as MP4 needs. */
static int media_copy_packet(MediaJob *job, MediaStream *ms, AVPacket *pkt)
{
    int64_t dts;

    if (pkt->dts == AV_NOPTS_VALUE && pkt->pts == AV_NOPTS_VALUE) {
        return 0;
    }
    if (pkt->dts == AV_NOPTS_VALUE) {
        pkt->dts = pkt->pts;
    }
    if (pkt->pts != AV_NOPTS_VALUE) {
        pkt->pts = media_offset(ms, pkt->pts, ms->out->time_base);
    }
    pkt->dts = media_offset(ms, pkt->dts, ms->out->time_base);
    pkt->duration = av_rescale_q(pkt->duration, ms->in->time_base, ms->out->time_base);
    dts = media_follow(ms, pkt->dts, ms->last_dts, ms->out->time_base, job->total_ms);
    if (pkt->pts != AV_NOPTS_VALUE) {
        pkt->pts += dts - pkt->dts;
    }
    pkt->dts = dts;
    if (ms->last_dts != AV_NOPTS_VALUE && pkt->dts <= ms->last_dts) {
        pkt->dts = ms->last_dts + 1;
    }
    if (pkt->pts != AV_NOPTS_VALUE && pkt->pts < pkt->dts) {
        pkt->pts = pkt->dts;
    }
    ms->last_dts = pkt->dts;
    pkt->pos = -1;
    return media_write(job, ms, pkt);
}

static int media_drain_encoder(MediaJob *job, MediaStream *ms)
{
    int err;

    for (;;) {
        err = avcodec_receive_packet(ms->enc, job->encoded);
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) {
            return 0;
        }
        if (err < 0) {
            return media_fail(job, "The file couldn't be converted.");
        }
        av_packet_rescale_ts(job->encoded, ms->enc->time_base, ms->out->time_base);
        err = media_write(job, ms, job->encoded);
        av_packet_unref(job->encoded);
        if (err < 0) {
            return err;
        }
    }
}

static int media_encode(MediaJob *job, MediaStream *ms, AVFrame *frame)
{
    if (avcodec_send_frame(ms->enc, frame) < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    return media_drain_encoder(job, ms);
}

static int media_open_decoder(MediaJob *job, MediaStream *ms)
{
    const AVCodec *codec = avcodec_find_decoder(ms->in->codecpar->codec_id);

    if (!codec) {
        return media_fail(job, ms->in->codecpar->codec_type == AVMEDIA_TYPE_VIDEO
                                   ? "LightTouch can't read this file's picture."
                                   : "LightTouch can't read this file's sound.");
    }
    ms->dec = avcodec_alloc_context3(codec);
    if (!ms->dec || avcodec_parameters_to_context(ms->dec, ms->in->codecpar) < 0) {
        return media_fail(job, ERR_READ);
    }
    ms->dec->pkt_timebase = ms->in->time_base;
    ms->dec->thread_count = job->threads;
    ms->dec->flags |= AV_CODEC_FLAG_BITEXACT;
    if (avcodec_open2(ms->dec, codec, NULL) < 0) {
        return media_fail(job, ERR_READ);
    }
    return 0;
}

static int media_new_stream(MediaJob *job, MediaStream *ms)
{
    ms->out = avformat_new_stream(job->ofmt, NULL);
    if (!ms->out) {
        return media_fail(job, ERR_WRITE);
    }
    ms->start = job->ifmt->start_time == AV_NOPTS_VALUE
                    ? 0
                    : av_rescale_q(job->ifmt->start_time, AV_TIME_BASE_Q, ms->in->time_base);
    ms->last_dts = AV_NOPTS_VALUE;
    return 0;
}

static int media_setup_copy(MediaJob *job, MediaStream *ms)
{
    if (media_new_stream(job, ms) < 0) {
        return -1;
    }
    if (avcodec_parameters_copy(ms->out->codecpar, ms->in->codecpar) < 0) {
        return media_fail(job, ERR_WRITE);
    }
    /*
     * MP4 picks its own sample entry. ADTS AAC needs aac_adtstoasc, which the muxer inserts itself when it sees an
     * ADTS header (mov_check_bitstream through av_interleaved_write_frame).
     */
    ms->out->codecpar->codec_tag = 0;
    ms->out->time_base = ms->in->time_base;
    if (ms->in->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        ms->width = ms->in->codecpar->width;
        ms->height = ms->in->codecpar->height;
        ms->out->sample_aspect_ratio = ms->in->sample_aspect_ratio;
        ms->out->avg_frame_rate = ms->in->avg_frame_rate;
    }
    return 0;
}

static int media_aac_rate(int requested, int source)
{
    static const int rates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };

    if (!requested) {
        return source == 44100 || source == 48000 ? source : 44100;
    }
    for (size_t i = 0; i < ARRAY_SIZE(rates); i++) {
        if (rates[i] == requested) {
            return requested;
        }
    }
    return 0;
}

static int media_setup_audio(MediaJob *job, MediaStream *ms)
{
    const AVCodec *codec;
    int channels, rate;

    if (media_open_decoder(job, ms) < 0 || media_new_stream(job, ms) < 0) {
        return -1;
    }
    codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    rate = media_aac_rate(job->audio_rate, ms->dec->sample_rate);
    if (!codec) {
        return media_fail(job, "This build can't make AAC sound.");
    }
    if (!rate) {
        return media_fail(job, "The requested sound settings aren't supported.");
    }
    /* Mono stays mono unless asked otherwise; more than two channels are mixed down to stereo. */
    channels = job->audio_channels ? job->audio_channels : (ms->dec->ch_layout.nb_channels == 1 ? 1 : 2);
    ms->enc = avcodec_alloc_context3(codec);
    if (!ms->enc) {
        return media_fail(job, "The file couldn't be converted.");
    }
    ms->enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    ms->enc->sample_rate = rate;
    av_channel_layout_default(&ms->enc->ch_layout, channels);
    ms->enc->bit_rate = job->audio_bit_rate;
    ms->enc->profile = AV_PROFILE_AAC_LOW;
    ms->enc->time_base = (AVRational){ 1, rate };
    ms->enc->flags |= AV_CODEC_FLAG_BITEXACT;
    if (job->ofmt->oformat->flags & AVFMT_GLOBALHEADER) {
        ms->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    if (avcodec_open2(ms->enc, codec, NULL) < 0 || avcodec_parameters_from_context(ms->out->codecpar, ms->enc) < 0) {
        return media_fail(job, "The requested sound settings aren't supported.");
    }
    ms->out->time_base = ms->enc->time_base;
    ms->fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, channels, MAX(ms->enc->frame_size, 1024) * 2);
    ms->chunk = av_frame_alloc();
    if (!ms->fifo || !ms->chunk) {
        return media_fail(job, "The file couldn't be converted.");
    }
    return 0;
}

/* The upright size that fits the box, in square pixels, never larger than the picture, both sides even. */
static void media_fit(const AVCodecParameters *par, AVRational sar, int rotation, int max_width, int max_height,
                      int *width, int *height)
{
    double w = par->width, h = par->height, scale = 1.0, t;

    if (sar.num > 0 && sar.den > 0) {
        w = w * sar.num / sar.den;
    }
    if (rotation == 90 || rotation == 270) {
        t = w;
        w = h;
        h = t;
    }
    if (w > max_width) {
        scale = max_width / w;
    }
    if (h * scale > max_height) {
        scale = max_height / h;
    }
    *width = MAX((int)(w * scale + 0.5) & ~1, 2);
    *height = MAX((int)(h * scale + 0.5) & ~1, 2);
}

static AVRational media_output_rate(AVFormatContext *fmt, AVStream *st, double max_fps)
{
    /* FFmpeg's own pick between the stream's base and average rates (an AVI's average can be 24.8 for 25). */
    AVRational rate = av_guess_frame_rate(fmt, st, NULL);
    double fps = av_q2d(rate);

    /* No usable rate, or a time base posing as one (r_frame_rate of variable-rate files). */
    if (fps <= 0 || fps > 240) {
        rate = (AVRational){ 30, 1 };
        fps = 30;
    }
    if (max_fps > 0 && fps > max_fps + 0.001) {
        rate = av_d2q(max_fps, 1001000);
    }
    av_reduce(&rate.num, &rate.den, rate.num, rate.den, INT_MAX);
    return rate;
}

static int media_setup_video(MediaJob *job, MediaStream *ms)
{
    const AVCodecParameters *par = ms->in->codecpar;
    const AVCodec *codec;
    AVRational rate, sar;
    int pre_width, pre_height;

    if (par->width <= 0 || par->height <= 0) {
        return media_fail(job, ERR_READ);
    }
    if (par->width > MEDIA_MAX_DIMENSION || par->height > MEDIA_MAX_DIMENSION) {
        return media_fail(job, "The file's picture is too large to convert.");
    }
    if (media_open_decoder(job, ms) < 0 || media_new_stream(job, ms) < 0) {
        return -1;
    }
    codec = avcodec_find_encoder_by_name("libx264");
    if (!codec) {
        return media_fail(job, "This build can't make H.264 video.");
    }
    ms->rotation = media_rotation(ms->in);
    sar = av_guess_sample_aspect_ratio(job->ifmt, ms->in, NULL);
    media_fit(par, sar, ms->rotation, job->max_width, job->max_height, &ms->width, &ms->height);
    rate = media_output_rate(job->ifmt, ms->in, job->max_fps);

    ms->enc = avcodec_alloc_context3(codec);
    if (!ms->enc) {
        return media_fail(job, "The file couldn't be converted.");
    }
    ms->enc->width = ms->width;
    ms->enc->height = ms->height;
    ms->enc->pix_fmt = AV_PIX_FMT_YUV420P;
    ms->enc->sample_aspect_ratio = (AVRational){ 1, 1 };
    ms->enc->framerate = rate;
    ms->enc->time_base = av_inv_q(rate);
    /* A keyframe at least every two seconds, so the guest's player seeks promptly. */
    ms->enc->gop_size = MAX((int)ceil(2 * av_q2d(rate)), 1);
    if (!strcmp(job->profile, "baseline")) {
        ms->enc->max_b_frames = 0;
    }
    if (job->max_bit_rate > 0) {
        ms->enc->rc_max_rate = job->max_bit_rate;
        ms->enc->rc_buffer_size = (int)MIN(job->max_bit_rate, INT_MAX);
    }
    ms->enc->thread_count = job->threads;
    ms->enc->color_range = AVCOL_RANGE_MPEG;
    /* Scaling keeps a YUV picture's colors as they were; say what they are. */
    if (av_pix_fmt_desc_get(par->format) && !(av_pix_fmt_desc_get(par->format)->flags & AV_PIX_FMT_FLAG_RGB)) {
        ms->enc->colorspace = par->color_space;
        ms->enc->color_primaries = par->color_primaries;
        ms->enc->color_trc = par->color_trc;
    }
    ms->enc->flags |= AV_CODEC_FLAG_BITEXACT;
    if (job->ofmt->oformat->flags & AVFMT_GLOBALHEADER) {
        ms->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    /* libx264's own options; a number goes in as one, so a host locale can't change its decimal point. */
    if (av_opt_set(ms->enc->priv_data, "preset", job->preset, 0) < 0 ||
        av_opt_set(ms->enc->priv_data, "profile", job->profile, 0) < 0 ||
        av_opt_set(ms->enc->priv_data, "level", job->level, 0) < 0 ||
        av_opt_set_double(ms->enc->priv_data, "crf", job->crf, 0) < 0 || avcodec_open2(ms->enc, codec, NULL) < 0 ||
        avcodec_parameters_from_context(ms->out->codecpar, ms->enc) < 0) {
        return media_fail(job, "The requested video settings aren't supported.");
    }
    ms->out->time_base = ms->enc->time_base;
    ms->out->sample_aspect_ratio = ms->enc->sample_aspect_ratio;
    ms->out->avg_frame_rate = rate;

    /* Turned pictures are scaled at their sideways size, then turned. */
    pre_width = ms->rotation == 90 || ms->rotation == 270 ? ms->height : ms->width;
    pre_height = ms->rotation == 90 || ms->rotation == 270 ? ms->width : ms->height;
    ms->scaled = av_frame_alloc();
    ms->upright = av_frame_alloc();
    if (!ms->scaled || !ms->upright) {
        return media_fail(job, "The file couldn't be converted.");
    }
    ms->scaled->format = AV_PIX_FMT_YUV420P;
    ms->scaled->width = pre_width;
    ms->scaled->height = pre_height;
    if (av_frame_get_buffer(ms->scaled, 0) < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    if (ms->rotation) {
        ms->upright->format = AV_PIX_FMT_YUV420P;
        ms->upright->width = ms->width;
        ms->upright->height = ms->height;
        if (av_frame_get_buffer(ms->upright, 0) < 0) {
            return media_fail(job, "The file couldn't be converted.");
        }
    }
    ms->last_slot = AV_NOPTS_VALUE;
    return 0;
}

/* Turn one plane clockwise by rotation degrees; src is width x height. */
static void media_turn_plane(const uint8_t *src, int src_stride, int width, int height, uint8_t *dst, int dst_stride,
                             int rotation)
{
    for (int y = 0; y < height; y++) {
        const uint8_t *row = src + (ptrdiff_t)y * src_stride;

        for (int x = 0; x < width; x++) {
            int dx, dy;

            if (rotation == 90) {
                dx = height - 1 - y;
                dy = x;
            } else if (rotation == 180) {
                dx = width - 1 - x;
                dy = height - 1 - y;
            } else {
                dx = y;
                dy = width - 1 - x;
            }
            dst[(ptrdiff_t)dy * dst_stride + dx] = row[x];
        }
    }
}

static int media_video_frame(MediaJob *job, MediaStream *ms, AVFrame *frame)
{
    AVFrame *out = ms->rotation ? ms->upright : ms->scaled;
    int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
    int64_t slot;

    if (frame->width <= 0 || frame->height <= 0 || frame->format < 0) {
        return 0;
    }
    if (frame->width > MEDIA_MAX_DIMENSION || frame->height > MEDIA_MAX_DIMENSION) {
        return media_fail(job, "The file's picture is too large to convert.");
    }
    /*
     * Each frame takes the output frame slot its time falls in; a frame landing in a slot already taken is dropped,
     * which caps the rate at max_fps and keeps the timing of the source.
     */
    if (ts == AV_NOPTS_VALUE) {
        slot = ms->last_slot == AV_NOPTS_VALUE ? 0 : ms->last_slot + 1;
    } else {
        slot = media_follow(ms, media_offset(ms, ts, ms->enc->time_base), ms->last_slot,
                            ms->enc->time_base, job->total_ms);
    }
    if (ms->last_slot == AV_NOPTS_VALUE) {
        slot = MAX(slot, 0);
    } else if (slot <= ms->last_slot) {
        return 0;
    }

    /*
     * swscale's frame API: it follows a size or format that changes midway (hostile or spliced files) and scales in
     * slices on several threads, which matters as FFmpeg's x86 assembly is left out and a 1080p picture is scaled
     * in plain C.
     */
    if (!ms->sws) {
        ms->sws = sws_alloc_context();
        if (!ms->sws) {
            return media_fail(job, "The file couldn't be converted.");
        }
        ms->sws->flags = SWS_BICUBIC | SWS_ACCURATE_RND | SWS_BITEXACT;
        ms->sws->threads = job->threads;
    }
    if (av_frame_make_writable(ms->scaled) < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    /* A YUV picture keeps its colors (the encoder says which); an RGB one becomes the usual BT.601. */
    if (av_pix_fmt_desc_get(frame->format) && (av_pix_fmt_desc_get(frame->format)->flags & AV_PIX_FMT_FLAG_RGB)) {
        ms->scaled->colorspace = AVCOL_SPC_BT470BG;
    } else {
        ms->scaled->colorspace = frame->colorspace;
        ms->scaled->color_primaries = frame->color_primaries;
        ms->scaled->color_trc = frame->color_trc;
    }
    ms->scaled->color_range = AVCOL_RANGE_MPEG;
    if (sws_scale_frame(ms->sws, ms->scaled, frame) < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    if (ms->rotation) {
        if (av_frame_make_writable(ms->upright) < 0) {
            return media_fail(job, "The file couldn't be converted.");
        }
        for (int plane = 0; plane < 3; plane++) {
            int shift = plane ? 1 : 0;

            media_turn_plane(ms->scaled->data[plane], ms->scaled->linesize[plane], ms->scaled->width >> shift,
                             ms->scaled->height >> shift, ms->upright->data[plane], ms->upright->linesize[plane],
                             ms->rotation);
        }
    }
    ms->last_slot = slot;
    out->pts = slot;
    out->sample_aspect_ratio = (AVRational){ 1, 1 };
    return media_encode(job, ms, out);
}

/* Encode whole encoder frames from the FIFO (and at the end, what is left). */
static int media_audio_drain_fifo(MediaJob *job, MediaStream *ms, bool final)
{
    int frame_size = ms->enc->frame_size > 0 ? ms->enc->frame_size : 1024;

    while (av_audio_fifo_size(ms->fifo) >= frame_size || (final && av_audio_fifo_size(ms->fifo) > 0)) {
        int count = MIN(av_audio_fifo_size(ms->fifo), frame_size);

        av_frame_unref(ms->chunk);
        ms->chunk->nb_samples = count;
        ms->chunk->format = ms->enc->sample_fmt;
        ms->chunk->sample_rate = ms->enc->sample_rate;
        if (av_channel_layout_copy(&ms->chunk->ch_layout, &ms->enc->ch_layout) < 0 ||
            av_frame_get_buffer(ms->chunk, 0) < 0 ||
            av_audio_fifo_read(ms->fifo, (void **)ms->chunk->data, count) != count) {
            return media_fail(job, "The file couldn't be converted.");
        }
        ms->chunk->pts = ms->next_pts;
        ms->next_pts += count;
        if (media_encode(job, ms, ms->chunk) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Resample into the FIFO; a NULL frame flushes the resampler. */
static int media_resample(MediaJob *job, MediaStream *ms, const AVFrame *frame)
{
    int room, made;

    if (!ms->swr) {
        return 0;
    }
    room = swr_get_out_samples(ms->swr, frame ? frame->nb_samples : 0);
    if (room < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    if (room == 0) {
        return 0;
    }
    if (room > ms->samples_room) {
        if (ms->samples) {
            av_freep(&ms->samples[0]);
            av_freep(&ms->samples);
        }
        ms->samples_room = 0;
        if (av_samples_alloc_array_and_samples(&ms->samples, NULL, ms->enc->ch_layout.nb_channels, room,
                                               ms->enc->sample_fmt, 0) < 0) {
            return media_fail(job, "The file couldn't be converted.");
        }
        ms->samples_room = room;
    }
    made = swr_convert(ms->swr, ms->samples, room, frame ? (const uint8_t **)frame->extended_data : NULL,
                       frame ? frame->nb_samples : 0);
    if (made < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    if (made > 0 && av_audio_fifo_write(ms->fifo, (void **)ms->samples, made) != made) {
        return media_fail(job, "The file couldn't be converted.");
    }
    return 0;
}

static int media_audio_frame(MediaJob *job, MediaStream *ms, AVFrame *frame)
{
    AVChannelLayout layout = { 0 };
    int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
    int err;

    if (frame->nb_samples <= 0 || frame->sample_rate <= 0 || frame->ch_layout.nb_channels <= 0 || frame->format < 0) {
        return 0;
    }
    /* Channels in no known order still need a mix down to stereo: take the usual order for their count. */
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&layout, frame->ch_layout.nb_channels);
    } else if (av_channel_layout_copy(&layout, &frame->ch_layout) < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    /* A new sound format midway (spliced files): a new resampler, its leftovers dropped. */
    if (!ms->swr || ms->swr_format != frame->format || ms->swr_rate != frame->sample_rate ||
        av_channel_layout_compare(&ms->swr_layout, &layout)) {
        swr_free(&ms->swr);
        av_channel_layout_uninit(&ms->swr_layout);
        err = swr_alloc_set_opts2(&ms->swr, &ms->enc->ch_layout, ms->enc->sample_fmt, ms->enc->sample_rate, &layout,
                                  frame->format, frame->sample_rate, 0, NULL);
        if (err < 0 || swr_init(ms->swr) < 0) {
            swr_free(&ms->swr);
            av_channel_layout_uninit(&layout);
            return media_fail(job, "LightTouch can't read this file's sound.");
        }
        ms->swr_format = frame->format;
        ms->swr_rate = frame->sample_rate;
        ms->swr_layout = layout;
    } else {
        av_channel_layout_uninit(&layout);
    }
    if (!ms->pts_started) {
        ms->pts_started = true;
        ms->next_pts = ts == AV_NOPTS_VALUE ? 0
                                            : MAX(media_follow(ms, media_offset(ms, ts, ms->enc->time_base),
                                                               AV_NOPTS_VALUE, ms->enc->time_base, job->total_ms),
                                                  0);
    }
    if (media_resample(job, ms, frame) < 0) {
        return -1;
    }
    return media_audio_drain_fifo(job, ms, false);
}

/* Decode a packet (NULL: the end) and pass every frame on. */
static int media_decode(MediaJob *job, MediaStream *ms, const AVPacket *pkt)
{
    int err = avcodec_send_packet(ms->dec, pkt);

    /* A damaged packet costs its own frames, not the conversion; only running out of memory stops it. */
    if (err == AVERROR(ENOMEM)) {
        return media_fail(job, "The file couldn't be converted.");
    }
    for (;;) {
        err = avcodec_receive_frame(ms->dec, job->frame);
        if (err == AVERROR(ENOMEM)) {
            return media_fail(job, "The file couldn't be converted.");
        }
        if (err < 0) {
            return 0;
        }
        err = ms->dec->codec_type == AVMEDIA_TYPE_VIDEO ? media_video_frame(job, ms, job->frame)
                                                        : media_audio_frame(job, ms, job->frame);
        av_frame_unref(job->frame);
        if (err < 0) {
            return err;
        }
    }
}

static int media_finish_stream(MediaJob *job, MediaStream *ms)
{
    if (ms->mode != MEDIA_ENCODE) {
        return 0;
    }
    if (media_decode(job, ms, NULL) < 0) {
        return -1;
    }
    if (ms->fifo && (media_resample(job, ms, NULL) < 0 || media_audio_drain_fifo(job, ms, true) < 0)) {
        return -1;
    }
    if (avcodec_send_frame(ms->enc, NULL) < 0) {
        return media_fail(job, "The file couldn't be converted.");
    }
    return media_drain_encoder(job, ms);
}

static void media_free_stream(MediaStream *ms)
{
    avcodec_free_context(&ms->dec);
    avcodec_free_context(&ms->enc);
    sws_free_context(&ms->sws);
    av_frame_free(&ms->scaled);
    av_frame_free(&ms->upright);
    swr_free(&ms->swr);
    av_channel_layout_uninit(&ms->swr_layout);
    if (ms->fifo) {
        av_audio_fifo_free(ms->fifo);
        ms->fifo = NULL;
    }
    av_frame_free(&ms->chunk);
    if (ms->samples) {
        av_freep(&ms->samples[0]);
        av_freep(&ms->samples);
    }
}

static int media_setup_stream(MediaJob *job, MediaStream *ms, enum AVMediaType type)
{
    int index;

    if (ms->mode == MEDIA_NONE) {
        return 0;
    }
    index = media_first_stream(job->ifmt, type);
    if (index < 0) {
        ms->mode = MEDIA_NONE;
        return 0;
    }
    ms->in = job->ifmt->streams[index];
    if (ms->mode == MEDIA_COPY) {
        return media_setup_copy(job, ms);
    }
    return type == AVMEDIA_TYPE_VIDEO ? media_setup_video(job, ms) : media_setup_audio(job, ms);
}

static int media_run(MediaJob *job)
{
    AVDictionary *options = NULL;
    bool any = false;
    int err;

    if (media_open_input(job->input, &job->ifmt) < 0) {
        return media_fail(job, ERR_READ);
    }
    job->total_ms = media_duration_ms(job->ifmt);
    if (avformat_alloc_output_context2(&job->ofmt, NULL, "mp4", job->output) < 0 || !job->ofmt) {
        return media_fail(job, ERR_WRITE);
    }
    /* No source metadata, no encoder or creation-time tags: the same input gives the same bytes. */
    job->ofmt->flags |= AVFMT_FLAG_BITEXACT;
    if (media_setup_stream(job, &job->video, AVMEDIA_TYPE_VIDEO) < 0 ||
        media_setup_stream(job, &job->audio, AVMEDIA_TYPE_AUDIO) < 0) {
        return -1;
    }
    if (job->audio.mode == MEDIA_NONE && job->video.mode == MEDIA_NONE) {
        return media_fail(job, ERR_NOTHING);
    }
    job->pkt = av_packet_alloc();
    job->encoded = av_packet_alloc();
    job->frame = av_frame_alloc();
    if (!job->pkt || !job->encoded || !job->frame) {
        return media_fail(job, "The file couldn't be converted.");
    }
    if (avio_open(&job->ofmt->pb, job->output, AVIO_FLAG_WRITE) < 0) {
        return media_fail(job, ERR_WRITE);
    }
    job->output_created = true;
    /* The index goes first, so the guest can start playing before it has read the whole file. */
    av_dict_set(&options, "movflags", "+faststart", 0);
    err = avformat_write_header(job->ofmt, &options);
    av_dict_free(&options);
    if (err < 0) {
        return media_fail(job, "LightTouch can't put this file's sound or picture in an MP4 file.");
    }
    media_report(job, true);

    /* A read error past the start ends the input, as a damaged tail shouldn't lose what came before. */
    while (!job->cancelled && av_read_frame(job->ifmt, job->pkt) >= 0) {
        MediaStream *ms = NULL;

        if (job->video.mode != MEDIA_NONE && job->pkt->stream_index == job->video.in->index) {
            ms = &job->video;
        } else if (job->audio.mode != MEDIA_NONE && job->pkt->stream_index == job->audio.in->index) {
            ms = &job->audio;
        }
        if (ms) {
            any = true;
            err = ms->mode == MEDIA_COPY ? media_copy_packet(job, ms, job->pkt) : media_decode(job, ms, job->pkt);
            if (err < 0) {
                return -1;
            }
        }
        av_packet_unref(job->pkt);
        media_report(job, false);
    }
    av_packet_unref(job->pkt);
    if (job->cancelled) {
        return -1;
    }
    if (!any) {
        return media_fail(job, ERR_READ);
    }
    if (media_finish_stream(job, &job->video) < 0 || media_finish_stream(job, &job->audio) < 0) {
        return -1;
    }
    if (av_write_trailer(job->ofmt) < 0) {
        return media_fail(job, ERR_WRITE);
    }
    if (avio_closep(&job->ofmt->pb) < 0) {
        return media_fail(job, ERR_WRITE);
    }
    media_report(job, true);
    return job->cancelled ? -1 : 0;
}

char *qemu_ios_media_convert(const char *request_json, qemu_ios_media_progress progress, void *opaque)
{
    MediaJob job = { .progress = progress, .opaque = opaque };
    QObject *parsed = request_json ? qobject_from_json(request_json, NULL) : NULL;
    QDict *request = qobject_to(QDict, parsed);
    QDict *result = NULL;
    int err;

    if (!request) {
        qobject_unref(parsed);
        return media_failure("The conversion request isn't valid.");
    }
    err = media_parse_request(&job, request);
    if (!err) {
        err = media_run(&job);
    }
    if (!err) {
        GStatBuf st;

        result = qdict_new();
        qdict_put_bool(result, "ok", true);
        qdict_put_int(result, "duration_ms", MAX(job.audio.end_ms, job.video.end_ms));
        qdict_put_int(result, "width", job.video.mode == MEDIA_NONE ? 0 : job.video.width);
        qdict_put_int(result, "height", job.video.mode == MEDIA_NONE ? 0 : job.video.height);
        qdict_put_int(result, "bytes", g_stat(job.output, &st) == 0 ? (int64_t)st.st_size : 0);
    }

    media_free_stream(&job.video);
    media_free_stream(&job.audio);
    av_packet_free(&job.pkt);
    av_packet_free(&job.encoded);
    av_frame_free(&job.frame);
    if (job.ofmt) {
        avio_closep(&job.ofmt->pb);
        avformat_free_context(job.ofmt);
    }
    avformat_close_input(&job.ifmt);
    if (!result && job.output_created) {
        g_remove(job.output);
    }
    if (!result && job.cancelled) {
        result = qdict_new();
        qdict_put_bool(result, "ok", false);
        qdict_put_bool(result, "cancelled", true);
        qdict_put_str(result, "error", "Cancelled.");
    } else if (!result) {
        result = qdict_new();
        qdict_put_bool(result, "ok", false);
        qdict_put_str(result, "error", job.error ? job.error : "The file couldn't be converted.");
    }
    /* The request owns the paths the job pointed at. */
    qobject_unref(request);
    return media_json(result);
}

#endif
