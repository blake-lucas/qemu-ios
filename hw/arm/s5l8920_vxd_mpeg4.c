/*
 * VXD MPEG-4: rebuild the VOL, VOP and video-packet headers consumed by the
 * guest driver, retaining its macroblock payload and decode-order output.
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "s5l8920_vxd_mpeg4.h"

#ifdef IT_HAVE_AVCODEC
#include <libavcodec/avcodec.h>

typedef struct MP4BitWriter {
    GByteArray *out;
    uint8_t cur;
    unsigned n;
} MP4BitWriter;

static void mp4_bits(MP4BitWriter *w, unsigned n, uint32_t value)
{
    while (n--) {
        w->cur = w->cur << 1 | ((value >> n) & 1);
        if (++w->n == 8) {
            g_byte_array_append(w->out, &w->cur, 1);
            w->n = 0;
            w->cur = 0;
        }
    }
}

static unsigned mp4_modulo_bits(unsigned base, unsigned sr_bit)
{
    for (unsigned n = 0; n < 8; n++) {
        if (((base + n) & 7) == sr_bit) {
            return n;
        }
    }
    g_assert_not_reached();
}

static void mp4_modulo(MP4BitWriter *w, unsigned n)
{
    while (n--) {
        mp4_bits(w, 1, 1);
    }
    mp4_bits(w, 1, 0);
}

/* The byte containing the first macroblock also contains header bits. */
static void mp4_payload(MP4BitWriter *w, const uint8_t *data, size_t len)
{
    g_assert(w->n < 8 && len);
    if (w->n) {
        w->cur = (w->cur << (8 - w->n)) | (data[0] & (0xff >> w->n));
        g_byte_array_append(w->out, &w->cur, 1);
        g_byte_array_append(w->out, data + 1, len - 1);
        w->cur = 0;
        w->n = 0;
    } else {
        g_byte_array_append(w->out, data, len);
    }
}

static bool mp4_geometry(const VXDMPEG4Slice *sl, unsigned *width, unsigned *height,
                         unsigned *quant_precision, unsigned *type)
{
    *width = (sl->sps0 & 0x7f) + 1;
    *height = ((sl->vop_sps0 >> 9) & 0x7f) + 1;
    *quant_precision = (sl->vop_sps0 >> 5) & 15;
    *type = (sl->vop_pps0 >> 16) & 3;
    unsigned quant = (sl->slice0 >> 14) & 0x1ff;

    /* Simple profile I/P, rectangular progressive VOPs without partitioning. */
    return *width && *height && *quant_precision >= 3 && *quant_precision <= 9 &&
        *type <= 1 && !(sl->sps0 & (0x300 | 0x400)) && !(sl->vop_sps0 & 0x1f) &&
        !(sl->be_vop_sps0 & 5) && sl->sr_bit < 8 && sl->data && sl->len &&
        quant > 0 && quant < (1u << *quant_precision) &&
        (*type == 0 || ((sl->vop_pps0 >> 21) & 7));
}

static GByteArray *mp4_vol(unsigned width, unsigned height, unsigned quant_precision,
                           bool obmc_disable)
{
    uint8_t bytes[22] = { 0, 0, 1, 0xb0, 0xf5, 0, 0, 1, 0xb5,
        0x0e, 0xe0, 0x40, 0xc0, 0xcf, 0, 0, 1, 0, 0, 0, 1, 0x20 };
    GByteArray *out = g_byte_array_new();
    MP4BitWriter w = { .out = out };
    g_byte_array_append(out, bytes, 22);

    mp4_bits(&w, 1, 0);             /* random_accessible_vol */
    mp4_bits(&w, 8, 1);             /* video_object_type_indication */
    mp4_bits(&w, 1, 1);             /* is_object_layer_identifier */
    mp4_bits(&w, 4, 1);             /* version 1 */
    mp4_bits(&w, 3, 1);             /* object_layer_priority */
    mp4_bits(&w, 4, 1);             /* square pixels */
    mp4_bits(&w, 1, 0);             /* no vol_control_parameters */
    mp4_bits(&w, 2, 0);             /* rectangular shape */
    mp4_bits(&w, 1, 1);
    mp4_bits(&w, 16, 65535);        /* 16 bits of vop_time_increment */
    mp4_bits(&w, 1, 1);
    mp4_bits(&w, 1, 0);             /* variable vop rate */
    mp4_bits(&w, 1, 1);
    mp4_bits(&w, 13, width * 16);
    mp4_bits(&w, 1, 1);
    mp4_bits(&w, 13, height * 16);
    mp4_bits(&w, 1, 1);
    mp4_bits(&w, 1, 0);             /* progressive */
    mp4_bits(&w, 1, obmc_disable);
    mp4_bits(&w, 1, 0);             /* no sprite */
    mp4_bits(&w, 1, quant_precision != 5);
    if (quant_precision != 5) {
        mp4_bits(&w, 4, quant_precision);
        mp4_bits(&w, 4, 8);
    }
    mp4_bits(&w, 1, 0);             /* H.263 quantization */
    mp4_bits(&w, 1, 1);             /* complexity_estimation_disable */
    mp4_bits(&w, 1, 0);             /* resync markers permitted */
    mp4_bits(&w, 1, 0);             /* no data partition */
    mp4_bits(&w, 1, 0);             /* no scalability */
    while (w.n) {
        mp4_bits(&w, 1, 1);
    }
    return out;
}

static bool mp4_vop(MP4BitWriter *w, const VXDMPEG4Slice *sl, unsigned quant_precision,
                    unsigned type)
{
    static const uint8_t start[4] = { 0, 0, 1, 0xb6 };
    unsigned quant = (sl->slice0 >> 14) & 0x1ff;
    unsigned base = 2 + 1 + 1 + 16 + 1 + 1 + (type != 0) + 3 + quant_precision +
        (type != 0 ? 3 : 0);
    unsigned modulo = mp4_modulo_bits(base, sl->sr_bit);

    g_byte_array_append(w->out, start, sizeof(start));
    mp4_bits(w, 2, type);
    mp4_modulo(w, modulo);
    mp4_bits(w, 1, 1);
    mp4_bits(w, 16, sl->trd % 65535);
    mp4_bits(w, 1, 1);
    mp4_bits(w, 1, 1);              /* vop_coded */
    if (type) {
        mp4_bits(w, 1, (sl->be_vop_pps0 >> 2) & 1);
    }
    mp4_bits(w, 3, (sl->vop_pps0 >> 18) & 7);
    mp4_bits(w, quant_precision, quant);
    if (type) {
        mp4_bits(w, 3, (sl->vop_pps0 >> 21) & 7);
    }
    return w->n == sl->sr_bit;
}

static bool mp4_video_packet(MP4BitWriter *w, const VXDMPEG4Slice *sl,
                             unsigned mb_width, unsigned mb_height,
                             unsigned quant_precision, unsigned type, unsigned fcode)
{
    unsigned x = sl->slice0 & 0x7f, y = (sl->slice0 >> 7) & 0x7f;
    unsigned mb = y * mb_width + x, count = mb_width * mb_height;
    unsigned mb_bits = count > 1 ? 32 - clz32(count - 1) : 1;
    unsigned prefix = type ? fcode + 15 : 16;
    unsigned quant = (sl->slice0 >> 14) & 0x1ff;
    unsigned base = prefix + 1 + mb_bits + quant_precision + 1 + 1 + 1 + 16 + 1 + 2 + 3 +
        (type ? 3 : 0);
    unsigned modulo;

    if (!mb || mb >= count || x >= mb_width || y >= mb_height) {
        return false;
    }
    modulo = mp4_modulo_bits(base, sl->sr_bit);
    mp4_bits(w, prefix, 0);
    mp4_bits(w, 1, 1);
    mp4_bits(w, mb_bits, mb);
    mp4_bits(w, quant_precision, quant);
    mp4_bits(w, 1, 1);              /* header_extension */
    mp4_modulo(w, modulo);
    mp4_bits(w, 1, 1);
    mp4_bits(w, 16, sl->trd % 65535);
    mp4_bits(w, 1, 1);
    mp4_bits(w, 2, type);
    mp4_bits(w, 3, (sl->vop_pps0 >> 18) & 7);
    if (type) {
        mp4_bits(w, 3, fcode);
    }
    return w->n == sl->sr_bit;
}

struct VXDMPEG4 {
    AVCodecContext *codec;
    AVFrame *frame;
    GByteArray *pending;
    GByteArray *vol;
    uint32_t key[3];
    bool have_key;
    unsigned mb_width, mb_height, quant_precision, type, fcode;
    size_t pending_bytes, pending_slices;
    struct {
        uint8_t *plane[3];
        int stride[3];
        int width, height;
        bool valid;
    } cur;
};

#define VXD_MPEG4_PICTURE_BYTES ((size_t)64 << 20)
#define VXD_MPEG4_PICTURE_SLICES 65536

static void mp4_pending_clear(VXDMPEG4 *h)
{
    g_byte_array_set_size(h->pending, 0);
    h->pending_bytes = 0;
    h->pending_slices = 0;
}

static int mp4_get_buffer(AVCodecContext *c, AVFrame *frame, int flags)
{
    VXDMPEG4 *h = c->opaque;
    int err = avcodec_default_get_buffer2(c, frame, flags);

    if (err >= 0 && (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P)) {
        for (int i = 0; i < 3; i++) {
            h->cur.plane[i] = frame->data[i];
            h->cur.stride[i] = frame->linesize[i];
        }
        h->cur.width = frame->width;
        h->cur.height = frame->height;
        h->cur.valid = true;
    }
    return err;
}

static void mp4_discard_output(VXDMPEG4 *h)
{
    while (h->codec && avcodec_receive_frame(h->codec, h->frame) >= 0) {
        av_frame_unref(h->frame);
    }
}

static bool mp4_open(VXDMPEG4 *h)
{
    const AVCodec *codec;

    if (h->codec) {
        return true;
    }
    codec = avcodec_find_decoder(AV_CODEC_ID_MPEG4);
    h->codec = codec ? avcodec_alloc_context3(codec) : NULL;
    h->frame = av_frame_alloc();
    if (!h->codec || !h->frame) {
        return false;
    }
    h->codec->thread_count = 1;
    h->codec->opaque = h;
    h->codec->get_buffer2 = mp4_get_buffer;
    h->codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    return avcodec_open2(h->codec, codec, NULL) >= 0;
}

static int mp4_send(VXDMPEG4 *h, const uint8_t *data, size_t len)
{
    AVPacket *pkt = av_packet_alloc();
    int err = -1;

    if (pkt && av_new_packet(pkt, len) == 0) {
        memcpy(pkt->data, data, len);
        err = avcodec_send_packet(h->codec, pkt);
    }
    av_packet_free(&pkt);
    return err;
}

VXDMPEG4 *vxd_mpeg4_new(void)
{
    VXDMPEG4 *h = g_new0(VXDMPEG4, 1);
    h->pending = g_byte_array_new();
    return h;
}

void vxd_mpeg4_free(VXDMPEG4 *h)
{
    if (h) {
        avcodec_free_context(&h->codec);
        av_frame_free(&h->frame);
        g_clear_pointer(&h->pending, g_byte_array_unref);
        g_clear_pointer(&h->vol, g_byte_array_unref);
        g_free(h);
    }
}

int vxd_mpeg4_decode(VXDMPEG4 *h, const VXDMPEG4Slice *sl, VXDPicture *pic)
{
    unsigned width, height, quant_precision, type;
    uint32_t key[3];
    MP4BitWriter w = { .out = h->pending };
    bool first = !(sl->slice0 & 0x3fff);

    if (!mp4_geometry(sl, &width, &height, &quant_precision, &type) ||
        sl->len > VXD_MPEG4_PICTURE_BYTES) {
        return -1;
    }
    if (first) {
        mp4_discard_output(h);
        mp4_pending_clear(h);
        key[0] = sl->sps0;
        key[1] = sl->vop_sps0;
        key[2] = sl->be_vop_sps0;
        if (!h->have_key || memcmp(key, h->key, sizeof(key))) {
            if (h->codec) {
                avcodec_flush_buffers(h->codec);
            }
            g_clear_pointer(&h->vol, g_byte_array_unref);
            memcpy(h->key, key, sizeof(key));
            h->have_key = true;
        }
        h->mb_width = width;
        h->mb_height = height;
        h->quant_precision = quant_precision;
        h->type = type;
        h->fcode = (sl->vop_pps0 >> 21) & 7;
        if (!mp4_vop(&w, sl, quant_precision, type)) {
            return -1;
        }
    } else {
        if (!h->pending_slices || h->mb_width != width || h->mb_height != height ||
            h->quant_precision != quant_precision || h->type != type ||
            h->fcode != ((sl->vop_pps0 >> 21) & 7) ||
            !mp4_video_packet(&w, sl, width, height, quant_precision, type, h->fcode)) {
            mp4_pending_clear(h);
            return -1;
        }
    }
    if (h->pending_slices >= VXD_MPEG4_PICTURE_SLICES ||
        sl->len > VXD_MPEG4_PICTURE_BYTES - h->pending_bytes) {
        mp4_pending_clear(h);
        return -1;
    }
    mp4_payload(&w, sl->data, sl->len);
    h->pending_bytes += sl->len;
    h->pending_slices++;
    if (!sl->last) {
        return 0;
    }
    if (!mp4_open(h)) {
        mp4_pending_clear(h);
        return -1;
    }
    if (!h->vol) {
        h->vol = mp4_vol(width, height, quant_precision, sl->be_vop_sps0 & 2);
    }
    g_autoptr(GByteArray) packet = g_byte_array_new();
    g_byte_array_append(packet, h->vol->data, h->vol->len);
    g_byte_array_append(packet, h->pending->data, h->pending->len);
    h->cur.valid = false;
    int err = mp4_send(h, packet->data, packet->len);
    mp4_pending_clear(h);
    if (err < 0 || !h->cur.valid) {
        return -1;
    }
    for (int i = 0; i < 3; i++) {
        pic->plane[i] = h->cur.plane[i];
        pic->stride[i] = h->cur.stride[i];
    }
    pic->width = h->cur.width;
    pic->height = h->cur.height;
    pic->tag = sl->tag;
    h->cur.valid = false;
    return 1;
}

#else

VXDMPEG4 *vxd_mpeg4_new(void) { return NULL; }
void vxd_mpeg4_free(VXDMPEG4 *h) { }
int vxd_mpeg4_decode(VXDMPEG4 *h, const VXDMPEG4Slice *sl, VXDPicture *pic) { return -1; }

#endif
