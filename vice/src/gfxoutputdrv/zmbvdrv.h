/*
 * zmbvdrv.h - zmbv movie driver using screenshot API
 *
 * Written by
 *  groepaz <groepaz@gmx.net>
 *
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#ifndef VICE_ZMBVDRV_H
#define VICE_ZMBVDRV_H

#include "screenshot.h"
#include "gfxoutput.h"
#include "../lib/libzmbv/zmbv_avi.h"

#define ZMBV_SEGMENT_PATH_LEN 1024
#define ZMBV_MAX_SEGMENTS 1024
#define ZMBV_DEFAULT_SEGMENT_BYTES 2000000000ULL
#define ZMBV_MAX_SEGMENT_BYTES (ZMBV_AVI_MAX_FILE_BYTES - 16ULL * 1024ULL * 1024ULL)
#define ZMBV_DEFAULT_KEYFRAME_INTERVAL 300
#define ZMBV_MIN_KEYFRAME_INTERVAL 1
#define ZMBV_MAX_KEYFRAME_INTERVAL 100000

typedef struct zmbv_recording_segment_s {
    int index;
    int closed;
    int rotation_reason; /* 0=active/final, 1=size threshold, 2=recovered? */
    int discontinuity;   /* 0=continuous native rotation */
    char path[ZMBV_SEGMENT_PATH_LEN];
    uint64_t bytes;
    uint64_t frames;
    uint64_t frame_start; /* zero-based inclusive video frame index */
    uint64_t frame_end;   /* zero-based exclusive video frame index */
    uint64_t audio_bytes;
    uint64_t audio_samples; /* per-channel sample frames */
    uint64_t emulated_cycles_start;
    uint64_t emulated_cycles_end;
    uint64_t host_start_ticks;
    uint64_t host_end_ticks;
    double host_start_s;
    double host_end_s;
} zmbv_recording_segment_t;

void gfxoutput_init_zmbv(int help);

/* Segmentation configuration for the next ZMBV AVI recording. 0 disables
 * rotation (the AVI writer still refuses to wrap the 32-bit RIFF fields). */
void zmbvdrv_set_segment_bytes(uint64_t bytes);
uint64_t zmbvdrv_get_segment_bytes(void);

/* Destination collision policy for the first segment and every rotated
 * segment. 0 (default) refuses an existing file without touching it. */
void zmbvdrv_set_overwrite(int enable);
int zmbvdrv_get_overwrite(void);

/* Maximum distance between ZMBV keyframes for the next recording. 1 makes
 * every frame a keyframe (large but fully seekable and lossless). */
void zmbvdrv_set_keyframe_interval(int frames);
int zmbvdrv_get_keyframe_interval(void);

/* Store keyframes without zlib (ZMBV COMPRESSION_NONE). Only qualified with
 * keyframe_interval 1; output stays lossless ZMBV and is much larger. */
void zmbvdrv_set_no_compression(int enable);
int zmbvdrv_get_no_compression(void);

/* Completed and active segment metadata for the current/last recording. */
int zmbvdrv_segment_count(void);
int zmbvdrv_segment_get(int index, zmbv_recording_segment_t *segment);

#endif
