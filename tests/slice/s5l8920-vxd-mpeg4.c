/* Rebuilt MPEG-4 VOL/VOP headers decode to the same pixels as the original I/P stream.
 * SLICE hw/arm/s5l8920_vxd_mpeg4.c range typedef struct MP4BitWriter | \n#else
 * PKG glib-2.0 libavcodec libavutil
 */
#define IT_HAVE_AVCODEC 1
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>

typedef struct VXDMPEG4 VXDMPEG4;
typedef struct VXDPicture {
    const uint8_t *plane[3];
    int stride[3];
    int width, height;
    int64_t tag;
} VXDPicture;
typedef struct VXDMPEG4Slice {
    const uint8_t *data;
    size_t len;
    unsigned sr_bit;
    uint32_t sps0, vop_sps0, vop_pps0, slice0;
    uint32_t be_vop_sps0, be_vop_pps0, trd;
    bool last;
    int64_t tag;
} VXDMPEG4Slice;
static inline int clz32(uint32_t v) { return v ? __builtin_clz(v) : 32; }
#include "slice.h"

typedef struct Bits {
    const uint8_t *p;
    size_t pos;
} Bits;

static unsigned bit(Bits *b, unsigned n)
{
    unsigned v = 0;
    while (n--) {
        v = v << 1 | ((b->p[b->pos / 8] >> (7 - b->pos % 8)) & 1);
        b->pos++;
    }
    return v;
}

static size_t start_code(const uint8_t *data, size_t size, size_t at, uint8_t code)
{
    for (; at + 4 <= size; at++) {
        if (!data[at] && !data[at + 1] && data[at + 2] == 1 && data[at + 3] == code) {
            return at;
        }
    }
    return size;
}

static AVFrame *reference_frame(AVCodecContext *ref, const uint8_t *data, size_t len)
{
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    assert(av_new_packet(pkt, len) == 0);
    memcpy(pkt->data, data, len);
    assert(avcodec_send_packet(ref, pkt) == 0);
    av_packet_free(&pkt);
    assert(avcodec_receive_frame(ref, frame) == 0);
    return frame;
}

static void compare(const VXDPicture *got, const AVFrame *want)
{
    assert(got->width == want->width && got->height == want->height);
    for (int y = 0; y < got->height; y++) {
        assert(!memcmp(got->plane[0] + y * got->stride[0], want->data[0] + y * want->linesize[0], got->width));
    }
    for (int c = 1; c < 3; c++) {
        for (int y = 0; y < got->height / 2; y++) {
            assert(!memcmp(got->plane[c] + y * got->stride[c],
                           want->data[c] + y * want->linesize[c], got->width / 2));
        }
    }
}

static void test_video_packet(void)
{
    static const uint8_t payload[] = { 0x46, 0x08, 0xf6, 0xdf, 0xc6 };
    VXDMPEG4Slice sl = {
        .sr_bit = 1, .vop_pps0 = 0, .slice0 = 2 << 14 | 1 << 7,
        .trd = 0,
    };
    GByteArray *packet = g_byte_array_new();
    MP4BitWriter writer = { .out = packet };
    assert(mp4_video_packet(&writer, &sl, 30, 20, 5, 0, 0));
    mp4_payload(&writer, payload, sizeof(payload));
    Bits b = { packet->data, 0 };
    unsigned zeros = 0;
    while (!bit(&b, 1)) zeros++;
    assert(zeros == 16);
    assert(bit(&b, 10) == 30 && bit(&b, 5) == 2 && bit(&b, 1) == 1);
    while (bit(&b, 1)) { }
    assert(bit(&b, 1) == 1 && bit(&b, 16) == 0 && bit(&b, 1) == 1);
    assert(bit(&b, 2) == 0 && bit(&b, 3) == 0 && (b.pos & 7) == 1);
    Bits original = { payload, 1 };
    for (unsigned i = 0; i < sizeof(payload) * 8 - 1; i++) {
        assert(bit(&b, 1) == bit(&original, 1));
    }
    sl.slice0 &= ~0x3fff;
    MP4BitWriter invalid = { .out = packet };
    assert(!mp4_video_packet(&invalid, &sl, 30, 20, 5, 0, 0));
    g_byte_array_unref(packet);
    puts("ok: video-packet headers preserve macroblock position, quantizer and bit alignment");
}

int main(void)
{
    assert(!system("ffmpeg -v error -y -f lavfi -i testsrc2=size=64x48:rate=30 "
                   "-frames:v 4 -c:v mpeg4 -bf 0 -g 2 -q:v 2 -ps 64 -f m4v sample.m4v"));
    char *bytes;
    size_t size;
    assert(g_file_get_contents("sample.m4v", &bytes, &size, NULL));
    uint8_t *data = (uint8_t *)bytes;
    assert(start_code(data, size, 0, 0x20) < size);

    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG4);
    AVCodecContext *ref = avcodec_alloc_context3(codec);
    ref->flags |= AV_CODEC_FLAG_LOW_DELAY;
    assert(avcodec_open2(ref, codec, NULL) == 0);
    VXDMPEG4 *h = vxd_mpeg4_new();
    size_t vop = start_code(data, size, 0, 0xb6);
    unsigned pictures = 0;
    while (vop < size) {
        size_t next = start_code(data, size, vop + 4, 0xb6);
        Bits b = { data + vop + 4, 0 };
        unsigned type = bit(&b, 2);
        while (bit(&b, 1)) { }
        assert(bit(&b, 1) == 1);
        unsigned trd = bit(&b, 5); /* FFmpeg's 30 Hz time increment resolution. */
        assert(bit(&b, 1) == 1 && bit(&b, 1) == 1);
        unsigned rounding = type ? bit(&b, 1) : 0;
        unsigned intra_dc = bit(&b, 3);
        unsigned quant = bit(&b, 5);
        unsigned fcode = type ? bit(&b, 3) : 0;
        VXDMPEG4Slice sl = {
            .data = data + vop + 4 + b.pos / 8,
            .len = next - vop - 4 - b.pos / 8,
            .sr_bit = b.pos & 7,
            .sps0 = 3,
            .vop_sps0 = 2 << 9 | 5 << 5,
            .vop_pps0 = type << 16 | intra_dc << 18 | fcode << 21,
            .slice0 = quant << 14,
            .be_vop_sps0 = 2,
            .be_vop_pps0 = rounding << 2,
            .trd = trd,
            .last = true,
            .tag = pictures,
        };
        AVFrame *want = reference_frame(ref, pictures ? data + vop : data, next - (pictures ? vop : 0));
        VXDPicture got;
        assert(vxd_mpeg4_decode(h, &sl, &got) == 1);
        assert(got.tag == (int64_t)pictures);
        compare(&got, want);
        av_frame_free(&want);
        pictures++;
        vop = next;
    }
    assert(pictures == 4);
    printf("ok: %u I/P pictures with rebuilt VOL/VOP headers are pixel-identical\n", pictures);
    test_video_packet();
    vxd_mpeg4_free(h);
    avcodec_free_context(&ref);
    g_free(bytes);
    return 0;
}
