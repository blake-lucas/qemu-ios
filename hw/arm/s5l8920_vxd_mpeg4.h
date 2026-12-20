/* VXD MPEG-4 on the host (s5l8920_vxd_mpeg4.c). */
#ifndef HW_ARM_S5L8920_VXD_MPEG4_H
#define HW_ARM_S5L8920_VXD_MPEG4_H

#include "s5l8920_vxd_h264.h"

typedef struct VXDMPEG4 VXDMPEG4;

typedef struct VXDMPEG4Slice {
    const uint8_t *data;
    size_t len;
    unsigned sr_bit;
    uint32_t sps0, vop_sps0, vop_pps0, slice0;
    uint32_t be_vop_sps0, be_vop_pps0, trd;
    bool last;
    int64_t tag;
} VXDMPEG4Slice;

VXDMPEG4 *vxd_mpeg4_new(void);
void vxd_mpeg4_free(VXDMPEG4 *h);
int vxd_mpeg4_decode(VXDMPEG4 *h, const VXDMPEG4Slice *sl, VXDPicture *pic);

#endif
