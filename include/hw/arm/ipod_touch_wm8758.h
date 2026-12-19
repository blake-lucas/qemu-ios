/*
 * Wolfson WM8758 codec (hw/arm/ipod_touch_wm8758.c), the iPod touch 1G's and
 * the original iPhone's: what the I2S port it clocks needs from it.
 */
#ifndef HW_ARM_IPOD_TOUCH_WM8758_H
#define HW_ARM_IPOD_TOUCH_WM8758_H

#define TYPE_WM8758 "wm8758"

/*
 * The headphone output's level for channel 0 (left) or 1 (right) as a linear
 * factor on the PCM: 0 while that output is off or muted. An I2S port's
 * codec-gain hook, with the codec as its opaque.
 */
double wm8758_headphone_gain(void *codec, unsigned channel);

#endif
