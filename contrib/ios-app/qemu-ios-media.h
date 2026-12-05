/*
 * The engine's media conversion for the apps' media import: FFmpeg (and libx264) inside the engine library,
 * so no second copy ships. Strings are UTF-8 paths; results are malloc'd JSON freed with qemu_ios_media_free.
 * Safe to call without starting the machine (a helper process loads the library just for this).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef QEMU_IOS_MEDIA_H
#define QEMU_IOS_MEDIA_H

#include <stdint.h>

/* 1; 0 in a build without FFmpeg, whose probe and convert only answer {"ok":false,"error":...}. */
int qemu_ios_media_api(void);

/*
 * What a file holds: {"ok":true,"format","duration_ms","audio","video","cover","tags"} (audio/video null when
 * absent), or {"ok":false,"error"}. With cover_path, an attached picture is written there as stored (JPEG/PNG).
 */
char *qemu_ios_media_probe(const char *path, const char *cover_path);

/* Called at most about ten times a second; a nonzero return cancels the conversion. */
typedef int (*qemu_ios_media_progress)(void *opaque, int64_t done_ms, int64_t total_ms);

/*
 * Convert one file to MP4 as request_json says ({"input","output","audio":{...},"video":{...},"threads"}).
 * Returns {"ok":true,"duration_ms","width","height","bytes"} or {"ok":false,"error"[,"cancelled":true]};
 * a failed or cancelled conversion leaves no output file behind.
 */
char *qemu_ios_media_convert(const char *request_json, qemu_ios_media_progress progress, void *opaque);

void qemu_ios_media_free(char *result);

#endif
