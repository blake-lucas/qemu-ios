/* A client array with a NULL pointer still has guest memory behind a draw whose first element is past 0, when the
 * draw's position array is NULL-based too.
 *
 * GL reads element i at pointer + i * stride. GTA Chinatown Wars (GitHub issue 31) points its city's vertex array
 * at NULL (positions at offset 0, texture coordinates at 0xc of a 16-byte vertex) and draws each strip with
 * first = address / 16, which the MBX driver honors. The bridge took a NULL pointer for "no array", dropped every
 * city draw for lack of positions, and only the water, the player and the HUD drew. A NULL pointer with first 0, or
 * an enabled array never pointed anywhere beside real positions (an indexed draw's first is its lowest index), still
 * has nothing to read.
 *
 * SLICE hw/arm/gles-host.c fn gles_range_ok gles_array_range gles_array_sourced
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "slice.h"

int main(void)
{
    uint64_t off, len;

    /* NULL with first 0: no array, as before. */
    assert(!gles_array_sourced(0, false, 0, true));
    /* NULL positions with first past 0: the elements live at first * stride (GTA's strips, a 16-byte vertex). */
    assert(gles_array_sourced(0, false, 4929089, true));
    assert(gles_array_range(0, 16, 6, 4929089, 17, UINT64_C(1) << 32, &off, &len));
    assert(off == UINT64_C(4929089) * 16 && len == 16 * 16 + 6);
    /* Its texture coordinates sit 0xc into the same vertex. */
    assert(gles_array_sourced(0xc, false, 4929089, true));
    assert(gles_array_range(0xc, 16, 4, 4929089, 17, UINT64_C(1) << 32, &off, &len) &&
           off == UINT64_C(4929089) * 16 + 0xc);
    /* A NULL array beside real positions is not read, whatever first is. */
    assert(!gles_array_sourced(0, false, 37, false));
    /* A pointer or a buffer object is a source whatever first is. */
    assert(gles_array_sourced(0x1000, false, 0, false) && gles_array_sourced(0, true, 0, false));

    puts("PASS: a NULL client pointer with first past 0 reads first * stride when the positions are NULL-based");
    return 0;
}
