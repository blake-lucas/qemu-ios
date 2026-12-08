/* The Zephyr1's frame-length answer goes where the command's driver reads it: 1.0's AppleMultitouchSPI sends 46 and
 * reads AA len_hi len_lo ck_hi ck_lo; 1.1's sends 64 and 65 in turn and reads AA x x x len_hi len_lo ck_hi ck_lo, as
 * openiBoot does. Both see interface version 0x01, so the version cannot pick the layout: with the 1.0 layout every
 * 1.1 frame read failed and the driver killed the device ("Too many errors reading a frame of data").
 *
 * Mutations (named, each must fail this test): put the length at +1 for every command; put it at +4 for 46.
 *
 * SLICE hw/arm/s5l8900_multitouch_z1.c fn z1_put16 z1_prepare
 * CFLAGS -Wall -Werror -Wno-unused-function
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define MT_INTERFACE_VERSION 0x1
#define Z1_MAX_PACKET 0x294
typedef struct { int unused; } IPodTouchMultitouchState;
typedef struct {
    IPodTouchMultitouchState parent_obj;
    uint8_t cmd, in[16], out[0x400];
    uint32_t out_len, upload_sum, frame_len;
    uint8_t *frame;
} S5L8900MultitouchZ1State;
static uint8_t frame[52];
static uint32_t z1_report(IPodTouchMultitouchState *mt, uint8_t id, uint8_t *d) { return 0; }
/* A frame is pending: header + fingers, 52 bytes, offered as 54 with the trailing sum. */
static void z1_take_frame(S5L8900MultitouchZ1State *s)
{
    s->frame = frame;
    s->frame_len = sizeof(frame);
}
#include "slice.h"

int main(void)
{
    S5L8900MultitouchZ1State s = { .cmd = 0x46 };

    z1_prepare(&s);
    assert(s.out_len == 8 && s.out[0] == 0xAA);
    assert(s.out[1] == 0x00 && s.out[2] == 54 && s.out[3] == 0x00 && s.out[4] == 54);
    for (uint8_t cmd = 0x64; cmd <= 0x65; cmd++) {
        memset(&s, 0, sizeof(s));
        s.cmd = cmd;
        z1_prepare(&s);
        assert(s.out_len == 8 && s.out[0] == 0xAA);
        assert(!s.out[1] && !s.out[2] && !s.out[3]);
        assert(s.out[4] == 0x00 && s.out[5] == 54 && s.out[6] == 0x00 && s.out[7] == 54);
    }
    puts("PASS: Z1 frame length at +1 for 46 (1.0), at +4 for 64/65 (1.1, openiBoot)");
    return 0;
}
