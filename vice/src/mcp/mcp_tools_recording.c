/*
 * mcp_tools_recording.c - Native movie recording control and diagnostics
 *
 * Written by:
 *  Commodore Lab / Freebuff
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

#include "mcp_tools_internal.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

#include "archdep.h"
#include "gfxoutput.h"
#include "gfxoutputdrv/zmbvdrv.h"
#include "lib.h"
#include "log.h"
#include "machine.h"
#include "machine-video.h"
#include "maincpu.h"
#include "resources.h"
#include "screenshot.h"
#include "sounddrv/soundmovie.h"
#include "video.h"
#include "videoarch.h"
#include "vsync.h"

/* =========================================================================
 * Helpers
 * ========================================================================= */

static int recording_str_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static const char *recording_video_standard_name(int value)
{
    switch (value) {
        case MACHINE_SYNC_PAL: return "PAL";
        case MACHINE_SYNC_NTSC: return "NTSC";
        case MACHINE_SYNC_NTSCOLD: return "NTSC-OLD";
        case MACHINE_SYNC_PALN: return "PAL-N";
        default: return "unknown";
    }
}

static const char *recording_main_chip(void)
{
    switch (machine_class) {
        case VICE_MACHINE_VIC20:
            return "vic";
        case VICE_MACHINE_PLUS4:
            return "ted";
        case VICE_MACHINE_PET:
        case VICE_MACHINE_CBM6x0:
            return "crtc";
        default:
            return "vicii";
    }
}

static int recording_canvas_number(void)
{
    return (machine_class == VICE_MACHINE_C128) ? 1 : 0;
}

static int recording_canvas_for_display(const char *display)
{
    if (display != NULL && strcmp(display, "vdc") == 0) {
        return 0;
    }
    return recording_canvas_number();
}

/* Last display selected by a successful start, for status/stop reporting.
 * The machine class is stored too so a later machine switch cannot carry a
 * display name that does not exist on the new machine. */
static char recording_selected_display[16];
static int recording_selected_machine_class;

static const char *recording_current_display(void)
{
    if (recording_selected_display[0] != '\0' &&
        recording_selected_machine_class == (int)machine_class) {
        return recording_selected_display;
    }
    return recording_main_chip();
}

static const char *recording_driver_prefix(const char *driver)
{
    if (recording_str_ieq(driver, "ZMBV")) {
        return "ZMBV";
    }
    if (recording_str_ieq(driver, "FFMPEG")) {
        return "FFMPEG";
    }
    return NULL;
}

static int recording_driver_is_lossless(const char *driver)
{
    /* ZMBV is VICE's lossless video codec paired with uncompressed PCM. */
    return recording_str_ieq(driver, "ZMBV");
}

static gfxoutputdrv_t *recording_find_driver(const char *name)
{
    gfxoutputdrv_t *drv;

    if (name == NULL) {
        return NULL;
    }
    drv = gfxoutput_drivers_iter_init();
    while (drv != NULL) {
        if (drv->type == GFXOUTPUTDRV_TYPE_VIDEO && drv->record != NULL &&
            (recording_str_ieq(drv->name, name) ||
             (drv->displayname != NULL && recording_str_ieq(drv->displayname, name)))) {
            return drv;
        }
        drv = gfxoutput_drivers_iter_next();
    }
    return NULL;
}

static gfxoutputdrv_format_t *recording_find_format(gfxoutputdrv_t *drv, const char *name)
{
    int i;

    if (drv == NULL || drv->formatlist == NULL || name == NULL) {
        return NULL;
    }
    for (i = 0; drv->formatlist[i].name != NULL; i++) {
        if (recording_str_ieq(drv->formatlist[i].name, name)) {
            return &drv->formatlist[i];
        }
    }
    return NULL;
}

static gfxoutputdrv_codec_t *recording_find_codec(gfxoutputdrv_codec_t *list, cJSON *param)
{
    int i;
    long requested = -1;

    if (list == NULL || param == NULL) {
        return NULL;
    }
    if (cJSON_IsNumber(param)) {
        requested = (long)param->valueint;
    } else if (cJSON_IsString(param) && param->valuestring != NULL) {
        for (i = 0; list[i].name != NULL; i++) {
            if (recording_str_ieq(list[i].name, param->valuestring)) {
                return &list[i];
            }
        }
        requested = strtol(param->valuestring, NULL, 10);
    } else {
        return NULL;
    }
    for (i = 0; list[i].name != NULL; i++) {
        if ((long)list[i].id == requested) {
            return &list[i];
        }
    }
    return NULL;
}

static const char *recording_codec_name_by_id(gfxoutputdrv_codec_t *list, int id)
{
    int i;

    if (list == NULL) {
        return NULL;
    }
    for (i = 0; list[i].name != NULL; i++) {
        if (list[i].id == id) {
            return list[i].name;
        }
    }
    return NULL;
}

static void recording_add_codec_list(cJSON *parent, const char *key, gfxoutputdrv_codec_t *list)
{
    cJSON *array = cJSON_CreateArray();
    int i;

    if (array == NULL) {
        return;
    }
    if (list != NULL) {
        for (i = 0; list[i].name != NULL; i++) {
            cJSON *codec = cJSON_CreateObject();
            if (codec == NULL) {
                continue;
            }
            cJSON_AddNumberToObject(codec, "id", list[i].id);
            cJSON_AddStringToObject(codec, "name", list[i].name);
            cJSON_AddItemToArray(array, codec);
        }
    }
    cJSON_AddItemToObject(parent, key, array);
}

static void recording_canvas_resolution(struct video_canvas_s *canvas,
                                       unsigned int *width, unsigned int *height,
                                       unsigned int *visible_width, unsigned int *visible_height)
{
    *width = *height = *visible_width = *visible_height = 0;
    if (canvas != NULL && canvas->draw_buffer != NULL) {
        *width = canvas->draw_buffer->canvas_physical_width;
        *height = canvas->draw_buffer->canvas_physical_height;
        if (*width == 0) {
            *width = canvas->draw_buffer->visible_width;
        }
        if (*height == 0) {
            *height = canvas->draw_buffer->visible_height;
        }
        *visible_width = canvas->draw_buffer->visible_width;
        *visible_height = canvas->draw_buffer->visible_height;
    }
}

static void recording_add_display_entry(cJSON *displays, const char *id,
                                        unsigned int canvas_number, int is_default)
{
    cJSON *item = cJSON_CreateObject();
    cJSON *resolution = cJSON_CreateObject();
    unsigned int width, height, visible_width, visible_height;

    if (item == NULL || resolution == NULL) {
        if (item != NULL) cJSON_Delete(item);
        if (resolution != NULL) cJSON_Delete(resolution);
        return;
    }
    recording_canvas_resolution(machine_video_canvas_get(canvas_number),
                                &width, &height, &visible_width, &visible_height);
    cJSON_AddStringToObject(item, "id", id);
    cJSON_AddNumberToObject(item, "canvas_number", canvas_number);
    cJSON_AddBoolToObject(item, "default", is_default);
    cJSON_AddNumberToObject(resolution, "width", width);
    cJSON_AddNumberToObject(resolution, "height", height);
    cJSON_AddNumberToObject(resolution, "visible_width", visible_width);
    cJSON_AddNumberToObject(resolution, "visible_height", visible_height);
    cJSON_AddItemToObject(item, "native_resolution", resolution);
    cJSON_AddItemToArray(displays, item);
}

static void recording_add_machine_info(cJSON *parent)
{
    cJSON *machine = cJSON_CreateObject();
    cJSON *resolution = cJSON_CreateObject();
    cJSON *displays = cJSON_CreateArray();
    struct video_canvas_s *canvas;
    const char *display = recording_current_display();
    int canvas_number = recording_canvas_for_display(display);
    int video_standard = 0;
    long cps = machine_get_cycles_per_second();
    long cpf = machine_get_cycles_per_frame();
    double fps = (cpf > 0 && cps > 0) ? ((double)cps / (double)cpf) : 0.0;
    unsigned int width = 0, height = 0, visible_width = 0, visible_height = 0;

    if (machine == NULL) {
        return;
    }
    resources_get_int("MachineVideoStandard", &video_standard);
    canvas = machine_video_canvas_get((unsigned int)canvas_number);
    recording_canvas_resolution(canvas, &width, &height, &visible_width, &visible_height);

    if (displays != NULL) {
        recording_add_display_entry(displays, recording_main_chip(),
                                    (unsigned int)recording_canvas_number(), 1);
        if (machine_class == VICE_MACHINE_C128) {
            recording_add_display_entry(displays, "vdc", 0, 0);
        }
    }

    cJSON_AddStringToObject(machine, "machine", machine_name);
    cJSON_AddStringToObject(machine, "display", display);
    cJSON_AddNumberToObject(machine, "canvas_number", canvas_number);
    cJSON_AddNumberToObject(machine, "video_standard_resource", video_standard);
    cJSON_AddStringToObject(machine, "video_standard",
                            recording_video_standard_name(video_standard));
    cJSON_AddNumberToObject(machine, "cycles_per_second", (double)cps);
    cJSON_AddNumberToObject(machine, "cycles_per_frame", (double)cpf);
    cJSON_AddNumberToObject(machine, "fps", fps);
    cJSON_AddStringToObject(machine, "fps_basis",
                            "calculated from machine cycles_per_second / cycles_per_frame");
    cJSON_AddNumberToObject(resolution, "width", width);
    cJSON_AddNumberToObject(resolution, "height", height);
    cJSON_AddNumberToObject(resolution, "visible_width", visible_width);
    cJSON_AddNumberToObject(resolution, "visible_height", visible_height);
    cJSON_AddStringToObject(resolution, "note",
                            "recorder output is the emulator's own framebuffer at native resolution");
    cJSON_AddItemToObject(machine, "native_resolution", resolution);
    if (displays != NULL) {
        cJSON_AddItemToObject(machine, "available_displays", displays);
    }
    cJSON_AddItemToObject(parent, "machine", machine);
}

static void recording_add_events(cJSON *parent)
{
    cJSON *events = cJSON_CreateArray();
    int count = screenshot_recording_event_count();
    int i;

    if (events == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        screenshot_recording_event_t event;
        cJSON *item;
        if (screenshot_recording_event_get(i, &event) < 0) {
            continue;
        }
        item = cJSON_CreateObject();
        if (item == NULL) {
            continue;
        }
        cJSON_AddStringToObject(item, "event", event.name);
        if (event.detail[0] != '\0') {
            cJSON_AddStringToObject(item, "detail", event.detail);
        }
        cJSON_AddNumberToObject(item, "host_elapsed_s", event.host_elapsed_s);
        cJSON_AddNumberToObject(item, "host_elapsed_ticks", (double)event.host_elapsed_ticks);
        cJSON_AddNumberToObject(item, "emulated_frames", (double)event.emulated_frames);
        cJSON_AddNumberToObject(item, "emulated_cycles", (double)event.emulated_cycles);
        cJSON_AddItemToArray(events, item);
    }
    cJSON_AddItemToObject(parent, "events", events);
}

static uint64_t recording_add_segments(cJSON *parent)
{
    cJSON *segments;
    int count = zmbvdrv_segment_count();
    int i;
    uint64_t total_bytes = 0;
    long cps = machine_get_cycles_per_second();
    uint64_t base_cycles = 0;
    int have_base = 0;

    if (count <= 0) {
        return 0;
    }
    segments = cJSON_CreateArray();
    if (segments == NULL) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        zmbv_recording_segment_t segment;
        cJSON *item;
        double emulated_start_s = 0.0;
        double emulated_end_s = 0.0;

        if (zmbvdrv_segment_get(i, &segment) < 0) {
            continue;
        }
        if (!have_base) {
            base_cycles = segment.emulated_cycles_start;
            have_base = 1;
        }
        if (cps > 0) {
            emulated_start_s = (double)(segment.emulated_cycles_start - base_cycles) / (double)cps;
            emulated_end_s = (double)(segment.emulated_cycles_end - base_cycles) / (double)cps;
        }
        total_bytes += segment.bytes;
        item = cJSON_CreateObject();
        if (item == NULL) {
            continue;
        }
        cJSON_AddNumberToObject(item, "index", segment.index);
        cJSON_AddStringToObject(item, "path", segment.path);
        cJSON_AddNumberToObject(item, "bytes", (double)segment.bytes);
        cJSON_AddNumberToObject(item, "frames", (double)segment.frames);
        cJSON_AddNumberToObject(item, "frame_start", (double)segment.frame_start);
        cJSON_AddNumberToObject(item, "frame_end", (double)segment.frame_end);
        cJSON_AddNumberToObject(item, "audio_bytes", (double)segment.audio_bytes);
        cJSON_AddNumberToObject(item, "audio_samples", (double)segment.audio_samples);
        cJSON_AddNumberToObject(item, "emulated_cycles_start", (double)segment.emulated_cycles_start);
        cJSON_AddNumberToObject(item, "emulated_cycles_end", (double)segment.emulated_cycles_end);
        cJSON_AddNumberToObject(item, "emulated_start_s", emulated_start_s);
        cJSON_AddNumberToObject(item, "emulated_end_s", emulated_end_s);
        cJSON_AddNumberToObject(item, "host_start_ticks", (double)segment.host_start_ticks);
        cJSON_AddNumberToObject(item, "host_end_ticks", (double)segment.host_end_ticks);
        cJSON_AddNumberToObject(item, "host_start_s", segment.host_start_s);
        cJSON_AddNumberToObject(item, "host_end_s", segment.host_end_s);
        cJSON_AddBoolToObject(item, "closed", segment.closed ? 1 : 0);
        cJSON_AddNumberToObject(item, "rotation_reason", segment.rotation_reason);
        cJSON_AddStringToObject(item, "rotation_reason_name",
            segment.rotation_reason == 1 ? "size_threshold" :
            (segment.closed ? "final" : "active"));
        cJSON_AddBoolToObject(item, "discontinuity", segment.discontinuity ? 1 : 0);
        cJSON_AddStringToObject(item, "continuity",
            segment.discontinuity ? "discontinuous" : "continuous");
        cJSON_AddItemToArray(segments, item);
    }
    cJSON_AddItemToObject(parent, "segments", segments);
    cJSON_AddNumberToObject(parent, "segment_count", count);
    cJSON_AddBoolToObject(parent, "segmented", count > 1 ? 1 : 0);
    cJSON_AddNumberToObject(parent, "segment_bytes_limit", (double)zmbvdrv_get_segment_bytes());
    cJSON_AddNumberToObject(parent, "total_bytes", (double)total_bytes);
    return total_bytes;
}

static uint64_t recording_cycles_elapsed(const screenshot_recording_stats_t *stats)
{
    if (stats->emulated_cycles_now >= stats->emulated_cycles_start) {
        return stats->emulated_cycles_now - stats->emulated_cycles_start;
    }
    return 0;
}

static const char *recording_incomplete_reason(const screenshot_recording_stats_t *stats)
{
    if (stats->incomplete && stats->incomplete_reason[0] != '\0') {
        return stats->incomplete_reason;
    }
    if (stats->frames_skipped_warp > 0) {
        return "warp_skipped_frames";
    }
    if (stats->frames_failed > 0) {
        return "frames_failed";
    }
    return NULL;
}

static void recording_add_incomplete_info(cJSON *response,
                                          const screenshot_recording_stats_t *stats)
{
    const char *reason = recording_incomplete_reason(stats);

    cJSON_AddBoolToObject(response, "incomplete", reason != NULL ? 1 : 0);
    if (reason != NULL) {
        cJSON_AddStringToObject(response, "incomplete_reason", reason);
    } else {
        cJSON_AddNullToObject(response, "incomplete_reason");
    }
    cJSON_AddBoolToObject(response, "incomplete_due_to_warp",
                          stats->frames_skipped_warp > 0 ? 1 : 0);
    cJSON_AddBoolToObject(response, "incomplete_due_to_size_limit",
                          (reason != NULL &&
                           strcmp(reason, "avi_size_limit_reached") == 0) ? 1 : 0);
}

/* Validate that the parent directory of path exists and path itself is usable.
 * Returns 0 on success, -1 with an error message in err on failure. */
static int recording_validate_path(const char *path, int overwrite, char *err, size_t err_size)
{
    size_t len = 0;
    unsigned int isdir = 0;
    char *copy;
    char *sep;
    char *slash;
    int ok = 0;

    if (path == NULL || path[0] == '\0') {
        snprintf(err, err_size, "path cannot be empty");
        return -1;
    }
    if (strlen(path) >= SCREENSHOT_RECORDING_PATH_LEN) {
        snprintf(err, err_size, "path is too long (max %d characters)",
                 SCREENSHOT_RECORDING_PATH_LEN - 1);
        return -1;
    }
    if (archdep_stat(path, &len, &isdir) == 0) {
        if (isdir) {
            snprintf(err, err_size, "path is a directory: %s", path);
            return -1;
        }
        if (!overwrite) {
            snprintf(err, err_size,
                     "output file already exists (set overwrite=true to replace it): %s", path);
            return -1;
        }
    }

    copy = lib_strdup(path);
    if (copy == NULL) {
        snprintf(err, err_size, "out of memory");
        return -1;
    }
    sep = strrchr(copy, '/');
    slash = strrchr(copy, '\\');
    if (slash != NULL && (sep == NULL || slash > sep)) {
        sep = slash;
    }
    if (sep == NULL) {
        /* Current directory. */
        ok = 1;
    } else if (sep == copy) {
        /* Root directory on POSIX systems. */
        sep[1] = '\0';
        ok = (archdep_stat(copy, &len, &isdir) == 0 && isdir);
    } else if (sep == copy + 2 && copy[1] == ':') {
        /* Windows drive root, e.g. C:/file. */
        sep[1] = '\0';
        ok = (archdep_stat(copy, &len, &isdir) == 0 && isdir);
    } else {
        *sep = '\0';
        ok = (archdep_stat(copy, &len, &isdir) == 0 && isdir);
        if (!ok) {
            snprintf(err, err_size, "output directory does not exist: %s", copy);
        }
    }
    lib_free(copy);
    if (!ok) {
        if (err[0] == '\0') {
            snprintf(err, err_size, "output directory does not exist: %s", path);
        }
        return -1;
    }
    return 0;
}

/* =========================================================================
 * vice.recording.capabilities
 * ========================================================================= */

cJSON* mcp_tool_recording_capabilities(cJSON *params)
{
    cJSON *response, *drivers_array, *defaults, *formats_note;
    gfxoutputdrv_t *drv;
    static const char *string_settings[] = {
        "ZMBVFormat", "FFMPEGFormat", NULL
    };
    static const char *int_settings[] = {
        "ZMBVVideoCodec", "ZMBVAudioCodec",
        "FFMPEGVideoCodec", "FFMPEGAudioCodec", NULL
    };
    int i;

    (void)params;
    log_message(mcp_tools_log, "Handling vice.recording.capabilities");

    response = cJSON_CreateObject();
    if (response == NULL) {
        return mcp_error(MCP_ERROR_INTERNAL_ERROR, "Out of memory");
    }
    cJSON_AddStringToObject(response, "status", "ok");
    cJSON_AddBoolToObject(response, "native_recording", 1);
    cJSON_AddBoolToObject(response, "active", screenshot_is_recording());
    cJSON_AddNumberToObject(response, "zmbv_keyframe_interval_min",
                            ZMBV_MIN_KEYFRAME_INTERVAL);
    cJSON_AddNumberToObject(response, "zmbv_keyframe_interval_default",
                            ZMBV_DEFAULT_KEYFRAME_INTERVAL);
    cJSON_AddNumberToObject(response, "zmbv_keyframe_interval_max",
                            ZMBV_MAX_KEYFRAME_INTERVAL);
    cJSON_AddBoolToObject(response, "zmbv_no_compression_default", 0);
    cJSON_AddNumberToObject(response, "zmbv_no_compression_requires_keyframe_interval",
                            ZMBV_MIN_KEYFRAME_INTERVAL);
    {
        cJSON *accel = cJSON_AddObjectToObject(response, "accelerated_recording");
        if (accel != NULL) {
            cJSON_AddBoolToObject(accel, "sound_density_lock", 1);
            cJSON_AddStringToObject(accel, "sound_density_lock_scope",
                "active movie recording keeps 48 kHz audio density tied to emulated "
                "time at -speed > 100; normal and reduced speeds are unchanged");
            cJSON_AddBoolToObject(accel, "playback_suppression_supported", 1);
            cJSON_AddStringToObject(accel, "playback_suppression_parameter", "suppress_playback");
            cJSON_AddStringToObject(accel, "playback_suppression_scope",
                "explicit suppress_playback=true suspends host playback and waits only "
                "while an active recording runs at -speed > 100; the recording stream "
                "keeps full-density audio; playback returns at Speed <= 100 and on stop");
            cJSON_AddBoolToObject(accel, "playback_suppression_default", 0);
            cJSON_AddBoolToObject(accel, "warp_recording_qualified", 0);
            cJSON_AddStringToObject(accel, "warp_note",
                "warp mode skips movie frames and is not a preservation master");
        }
    }
    drivers_array = cJSON_CreateArray();
    if (drivers_array == NULL) {
        cJSON_Delete(response);
        return mcp_error(MCP_ERROR_INTERNAL_ERROR, "Out of memory");
    }

    drv = gfxoutput_drivers_iter_init();
    while (drv != NULL) {
        if (drv->type == GFXOUTPUTDRV_TYPE_VIDEO && drv->record != NULL) {
            cJSON *item = cJSON_CreateObject();
            cJSON *formats = cJSON_CreateArray();
            int f;

            if (item == NULL || formats == NULL) {
                if (item != NULL) cJSON_Delete(item);
                if (formats != NULL) cJSON_Delete(formats);
                drv = gfxoutput_drivers_iter_next();
                continue;
            }
            cJSON_AddStringToObject(item, "name", drv->name);
            cJSON_AddStringToObject(item, "display_name",
                                    drv->displayname ? drv->displayname : drv->name);
            cJSON_AddStringToObject(item, "type", "video");
            cJSON_AddBoolToObject(item, "lossless", recording_driver_is_lossless(drv->name));
            cJSON_AddStringToObject(item, "lossless_basis",
                recording_driver_is_lossless(drv->name)
                    ? "ZMBV lossless video codec with uncompressed PCM audio"
                    : "depends on the selected codecs; not guaranteed by this driver");
            if (recording_str_ieq(drv->name, "FFMPEG")) {
                cJSON_AddStringToObject(item, "external_requirement", "ffmpeg executable on PATH");
            }
            if (drv->formatlist != NULL) {
                for (f = 0; drv->formatlist[f].name != NULL; f++) {
                    cJSON *fmt = cJSON_CreateObject();
                    unsigned int flags = drv->formatlist[f].flags;
                    if (fmt == NULL) {
                        continue;
                    }
                    cJSON_AddStringToObject(fmt, "container", drv->formatlist[f].name);
                    cJSON_AddBoolToObject(fmt, "has_audio_codecs",
                                          (flags & GFXOUTPUTDRV_HAS_AUDIO_CODECS) ? 1 : 0);
                    cJSON_AddBoolToObject(fmt, "has_video_codecs",
                                          (flags & GFXOUTPUTDRV_HAS_VIDEO_CODECS) ? 1 : 0);
                    cJSON_AddBoolToObject(fmt, "has_audio_bitrate",
                                          (flags & GFXOUTPUTDRV_HAS_AUDIO_BITRATE) ? 1 : 0);
                    cJSON_AddBoolToObject(fmt, "has_video_bitrate",
                                          (flags & GFXOUTPUTDRV_HAS_VIDEO_BITRATE) ? 1 : 0);
                    cJSON_AddBoolToObject(fmt, "has_half_framerate",
                                          (flags & GFXOUTPUTDRV_HAS_HALF_VIDEO_FRAMERATE) ? 1 : 0);
                    recording_add_codec_list(fmt, "audio_codecs", drv->formatlist[f].audio_codecs);
                    recording_add_codec_list(fmt, "video_codecs", drv->formatlist[f].video_codecs);
                    cJSON_AddItemToArray(formats, fmt);
                }
            }
            cJSON_AddItemToObject(item, "formats", formats);
            cJSON_AddItemToArray(drivers_array, item);
        }
        drv = gfxoutput_drivers_iter_next();
    }
    cJSON_AddItemToObject(response, "drivers", drivers_array);

    defaults = cJSON_CreateObject();
    if (defaults != NULL) {
        for (i = 0; string_settings[i] != NULL; i++) {
            const char *value = NULL;
            if (resources_get_string(string_settings[i], &value) == 0 && value != NULL) {
                cJSON_AddStringToObject(defaults, string_settings[i], value);
            }
        }
        for (i = 0; int_settings[i] != NULL; i++) {
            int int_value = 0;
            if (resources_get_int(int_settings[i], &int_value) == 0) {
                cJSON_AddNumberToObject(defaults, int_settings[i], int_value);
            }
        }
        cJSON_AddItemToObject(response, "current_driver_settings", defaults);
    }

    recording_add_machine_info(response);
    formats_note = cJSON_CreateObject();
    if (formats_note != NULL) {
        cJSON_AddStringToObject(formats_note, "capabilities",
                                "enumerated from VICE gfxoutput video drivers");
        cJSON_AddStringToObject(formats_note, "containers",
                                "selected per driver with the 'container' parameter");
        cJSON_AddStringToObject(formats_note, "codecs",
                                "selected per driver with 'video_codec' and 'audio_codec' (name or id)");
        cJSON_AddStringToObject(formats_note, "resolution_and_fps",
                                "written by the driver from the emulator configuration; not user-settable");
        cJSON_AddItemToObject(response, "notes", formats_note);
    }

    return response;
}

/* =========================================================================
 * vice.recording.start
 * ========================================================================= */

cJSON* mcp_tool_recording_start(cJSON *params)
{
    cJSON *response, *item;
    const char *path = NULL;
    const char *driver_name = "ZMBV";
    const char *container = NULL;
    const char *prefix;
    gfxoutputdrv_t *drv;
    gfxoutputdrv_format_t *fmt = NULL;
    gfxoutputdrv_codec_t *audio_codec = NULL;
    gfxoutputdrv_codec_t *video_codec = NULL;
    struct video_canvas_s *canvas;
    const char *display = NULL;
    const char *display_error = NULL;
    int canvas_number;
    int overwrite = 0;
    uint64_t segment_bytes = 0;
    int segment_bytes_specified = 0;
    int keyframe_interval = ZMBV_DEFAULT_KEYFRAME_INTERVAL;
    int keyframe_interval_specified = 0;
    int zmbv_no_compression = 0;
    int zmbv_no_compression_specified = 0;
    int suppress_playback = 0;
    int result;
    char err[1200];
    char resource_name[64];
    char *old_format = NULL;
    int old_video_codec = -1, old_audio_codec = -1;
    int changed_format = 0, changed_video_codec = 0, changed_audio_codec = 0;
    int cur_video_codec = 0, cur_audio_codec = 0;
    const char *cur_format = NULL;
    const char *cur_video_name = NULL, *cur_audio_name = NULL;
    screenshot_recording_stats_t stats;

    log_message(mcp_tools_log, "Handling vice.recording.start");

    err[0] = '\0';
    if (params != NULL) {
        item = cJSON_GetObjectItem(params, "path");
        if (item != NULL) {
            if (!cJSON_IsString(item) || item->valuestring == NULL) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS, "path must be a string");
            }
            path = item->valuestring;
        }
        item = cJSON_GetObjectItem(params, "driver");
        if (item != NULL) {
            if (!cJSON_IsString(item) || item->valuestring == NULL) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS, "driver must be a string");
            }
            driver_name = item->valuestring;
        }
        item = cJSON_GetObjectItem(params, "container");
        if (item != NULL) {
            if (!cJSON_IsString(item) || item->valuestring == NULL) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS, "container must be a string");
            }
            container = item->valuestring;
        }
        item = cJSON_GetObjectItem(params, "overwrite");
        if (item != NULL) {
            if (!cJSON_IsBool(item)) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS, "overwrite must be a boolean");
            }
            overwrite = cJSON_IsTrue(item) ? 1 : 0;
        }
        item = cJSON_GetObjectItem(params, "segment_bytes");
        if (item != NULL) {
            double value;
            if (!cJSON_IsNumber(item)) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS, "segment_bytes must be an integer");
            }
            value = item->valuedouble;
            if (!(value >= 0.0) || value != floor(value) ||
                value > (double)ZMBV_MAX_SEGMENT_BYTES) {
                snprintf(err, sizeof(err),
                         "segment_bytes must be 0 (disabled) or between 1 and %.0f",
                         (double)ZMBV_MAX_SEGMENT_BYTES);
                return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
            }
            segment_bytes = (uint64_t)value;
            segment_bytes_specified = 1;
        }
        item = cJSON_GetObjectItem(params, "keyframe_interval");
        if (item != NULL) {
            double value;
            if (!cJSON_IsNumber(item)) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS, "keyframe_interval must be an integer");
            }
            value = item->valuedouble;
            if (!(value >= (double)ZMBV_MIN_KEYFRAME_INTERVAL) ||
                value != floor(value) || value > (double)ZMBV_MAX_KEYFRAME_INTERVAL) {
                snprintf(err, sizeof(err),
                         "keyframe_interval must be between %d and %d frames",
                         ZMBV_MIN_KEYFRAME_INTERVAL, ZMBV_MAX_KEYFRAME_INTERVAL);
                return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
            }
            keyframe_interval = (int)value;
            keyframe_interval_specified = 1;
        }
        item = cJSON_GetObjectItem(params, "zmbv_no_compression");
        if (item != NULL) {
            if (!cJSON_IsBool(item)) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS,
                                 "zmbv_no_compression must be a boolean");
            }
            zmbv_no_compression = cJSON_IsTrue(item) ? 1 : 0;
            zmbv_no_compression_specified = 1;
        }
        item = cJSON_GetObjectItem(params, "suppress_playback");
        if (item != NULL) {
            if (!cJSON_IsBool(item)) {
                return mcp_error(MCP_ERROR_INVALID_PARAMS,
                                 "suppress_playback must be a boolean");
            }
            suppress_playback = cJSON_IsTrue(item) ? 1 : 0;
        }
    }

    if (path == NULL || path[0] == '\0') {
        return mcp_error(MCP_ERROR_INVALID_PARAMS, "Missing required 'path' parameter");
    }
    if (screenshot_is_recording()) {
        screenshot_recording_get_stats(&stats);
        snprintf(err, sizeof(err), "A recording is already active (driver=%s, path=%s)",
                 stats.driver, stats.filename);
        return mcp_error(MCP_ERROR_RECORDING_FAILED, err);
    }

    drv = recording_find_driver(driver_name);
    if (drv == NULL) {
        if (recording_str_ieq(driver_name, "ZMBV") || recording_str_ieq(driver_name, "FFMPEG")) {
            snprintf(err, sizeof(err),
                     "Recording driver '%s' is not available in this build", driver_name);
        } else {
            snprintf(err, sizeof(err),
                     "Unsupported recording driver '%s'; call vice.recording.capabilities",
                     driver_name);
        }
        return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
    }
    if (drv->record == NULL || drv->type != GFXOUTPUTDRV_TYPE_VIDEO) {
        snprintf(err, sizeof(err), "Driver '%s' is not a movie recorder", drv->name);
        return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
    }
    prefix = recording_driver_prefix(drv->name);

    if (recording_validate_path(path, overwrite, err, sizeof(err)) < 0) {
        return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
    }

    if (container != NULL) {
        fmt = recording_find_format(drv, container);
        if (fmt == NULL) {
            snprintf(err, sizeof(err), "Container '%s' is not supported by driver '%s'",
                     container, drv->name);
            return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
        }
    } else {
        /* Current resource value, or the first format. */
        if (prefix != NULL) {
            snprintf(resource_name, sizeof(resource_name), "%sFormat", prefix);
            if (resources_get_string(resource_name, &cur_format) == 0 && cur_format != NULL) {
                fmt = recording_find_format(drv, cur_format);
            }
        }
        if (fmt == NULL && drv->formatlist != NULL) {
            fmt = &drv->formatlist[0];
        }
    }

    item = (params != NULL) ? cJSON_GetObjectItem(params, "video_codec") : NULL;
    if (item != NULL) {
        if (fmt == NULL || fmt->video_codecs == NULL) {
            snprintf(err, sizeof(err), "Container '%s' has no video codec list",
                     fmt ? fmt->name : "?");
            return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
        }
        video_codec = recording_find_codec(fmt->video_codecs, item);
        if (video_codec == NULL) {
            snprintf(err, sizeof(err), "Video codec not supported by %s/%s",
                     drv->name, fmt->name);
            return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
        }
        if (prefix == NULL) {
            return mcp_error(MCP_ERROR_NOT_IMPLEMENTED,
                             "This driver does not expose codec selection resources");
        }
    }
    item = (params != NULL) ? cJSON_GetObjectItem(params, "audio_codec") : NULL;
    if (item != NULL) {
        if (fmt == NULL || fmt->audio_codecs == NULL) {
            snprintf(err, sizeof(err), "Container '%s' has no audio codec list",
                     fmt ? fmt->name : "?");
            return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
        }
        audio_codec = recording_find_codec(fmt->audio_codecs, item);
        if (audio_codec == NULL) {
            snprintf(err, sizeof(err), "Audio codec not supported by %s/%s",
                     drv->name, fmt->name);
            return mcp_error(MCP_ERROR_INVALID_PARAMS, err);
        }
        if (prefix == NULL) {
            return mcp_error(MCP_ERROR_NOT_IMPLEMENTED,
                             "This driver does not expose codec selection resources");
        }
    }

    if (recording_str_ieq(drv->name, "ZMBV")) {
        if (!segment_bytes_specified) {
            if (fmt == NULL || recording_str_ieq(fmt->name, "avi")) {
                segment_bytes = ZMBV_DEFAULT_SEGMENT_BYTES;
            } else {
                segment_bytes = 0;
            }
        }
        if (segment_bytes > 0 && fmt != NULL && !recording_str_ieq(fmt->name, "avi")) {
            return mcp_error(MCP_ERROR_INVALID_PARAMS,
                             "segment_bytes is supported only for the ZMBV AVI container");
        }
    } else if (segment_bytes_specified && segment_bytes > 0) {
        return mcp_error(MCP_ERROR_NOT_IMPLEMENTED,
                         "segment_bytes is implemented only for the ZMBV AVI driver");
    }
    if (keyframe_interval_specified && !recording_str_ieq(drv->name, "ZMBV")) {
        return mcp_error(MCP_ERROR_NOT_IMPLEMENTED,
                         "keyframe_interval is implemented only for the ZMBV AVI driver");
    }
    if (zmbv_no_compression_specified && !recording_str_ieq(drv->name, "ZMBV")) {
        return mcp_error(MCP_ERROR_NOT_IMPLEMENTED,
                         "zmbv_no_compression is implemented only for the ZMBV AVI driver");
    }
    if (zmbv_no_compression && keyframe_interval != 1) {
        return mcp_error(MCP_ERROR_INVALID_PARAMS,
                         "zmbv_no_compression requires keyframe_interval 1");
    }

    canvas_number = mcp_display_select(params, &display, &display_error);
    if (canvas_number < 0) {
        return mcp_error(MCP_ERROR_INVALID_PARAMS, display_error);
    }
    canvas = machine_video_canvas_get((unsigned int)canvas_number);
    if (canvas == NULL) {
        return mcp_error(MCP_ERROR_INTERNAL_ERROR, "Cannot get video canvas");
    }
    if (recording_str_ieq(drv->name, "ZMBV")) {
        zmbvdrv_set_segment_bytes(segment_bytes);
        zmbvdrv_set_overwrite(overwrite);
        zmbvdrv_set_keyframe_interval(keyframe_interval);
        zmbvdrv_set_no_compression(zmbv_no_compression);
    }

    /* Remember old settings so a failed start can restore them. */
    if (prefix != NULL) {
        const char *value = NULL;
        snprintf(resource_name, sizeof(resource_name), "%sFormat", prefix);
        if (resources_get_string(resource_name, &value) == 0 && value != NULL) {
            old_format = lib_strdup(value);
        }
        snprintf(resource_name, sizeof(resource_name), "%sVideoCodec", prefix);
        resources_get_int(resource_name, &old_video_codec);
        snprintf(resource_name, sizeof(resource_name), "%sAudioCodec", prefix);
        resources_get_int(resource_name, &old_audio_codec);
    }

    if (prefix != NULL && container != NULL) {
        snprintf(resource_name, sizeof(resource_name), "%sFormat", prefix);
        if (resources_set_string(resource_name, fmt->name) < 0) {
            snprintf(err, sizeof(err), "Cannot set %s to '%s'", resource_name, fmt->name);
            lib_free(old_format);
            return mcp_error(MCP_ERROR_RECORDING_FAILED, err);
        }
        changed_format = 1;
    }
    if (video_codec != NULL) {
        snprintf(resource_name, sizeof(resource_name), "%sVideoCodec", prefix);
        if (resources_set_int(resource_name, video_codec->id) < 0) {
            snprintf(err, sizeof(err), "Cannot set %s to %d", resource_name, video_codec->id);
            goto restore_and_fail;
        }
        changed_video_codec = 1;
    }
    if (audio_codec != NULL) {
        snprintf(resource_name, sizeof(resource_name), "%sAudioCodec", prefix);
        if (resources_set_int(resource_name, audio_codec->id) < 0) {
            snprintf(err, sizeof(err), "Cannot set %s to %d", resource_name, audio_codec->id);
            goto restore_and_fail;
        }
        changed_audio_codec = 1;
    }

    log_message(mcp_tools_log,
                "Starting native recording: driver=%s container=%s path=%s overwrite=%d suppress_playback=%d",
                drv->name, fmt ? fmt->name : "(default)", path, overwrite, suppress_playback);

    sound_set_recording_playback_suppression(suppress_playback);
    result = screenshot_save(drv->name, path, canvas);
    if (result < 0 || !screenshot_is_recording()) {
        if (result >= 0) {
            /* Some drivers (FFMPEG executable) stop the recording and return 0
             * when initialization fails, so the return value is not enough. */
            snprintf(err, sizeof(err),
                     "Recorder stopped before recording started (driver=%s path=%s); check the VICE log for the driver error",
                     drv->name, path);
        } else {
            snprintf(err, sizeof(err),
                     "Recorder failed to start (driver=%s path=%s); check the VICE log for the driver error",
                     drv->name, path);
        }
        goto restore_and_fail;
    }

    lib_free(old_format);
    snprintf(recording_selected_display, sizeof(recording_selected_display), "%s", display);
    recording_selected_machine_class = (int)machine_class;
    screenshot_recording_get_stats(&stats);
    if (prefix != NULL) {
        snprintf(resource_name, sizeof(resource_name), "%sFormat", prefix);
        if (resources_get_string(resource_name, &cur_format) != 0) {
            cur_format = NULL;
        }
        snprintf(resource_name, sizeof(resource_name), "%sVideoCodec", prefix);
        if (resources_get_int(resource_name, &cur_video_codec) != 0) {
            cur_video_codec = 0;
        }
        snprintf(resource_name, sizeof(resource_name), "%sAudioCodec", prefix);
        if (resources_get_int(resource_name, &cur_audio_codec) != 0) {
            cur_audio_codec = 0;
        }
        if (fmt != NULL) {
            cur_video_name = recording_codec_name_by_id(fmt->video_codecs, cur_video_codec);
            cur_audio_name = recording_codec_name_by_id(fmt->audio_codecs, cur_audio_codec);
        }
    } else if (fmt != NULL) {
        cur_format = fmt->name;
    }

    response = cJSON_CreateObject();
    if (response == NULL) {
        return mcp_error(MCP_ERROR_INTERNAL_ERROR, "Out of memory");
    }
    cJSON_AddStringToObject(response, "status", "recording");
    cJSON_AddBoolToObject(response, "active", 1);
    cJSON_AddStringToObject(response, "driver", drv->name);
    cJSON_AddStringToObject(response, "path", path);
    cJSON_AddStringToObject(response, "display", display);
    cJSON_AddNumberToObject(response, "canvas_number", canvas_number);
    if (cur_format != NULL) {
        cJSON_AddStringToObject(response, "container", cur_format);
    } else if (fmt != NULL) {
        cJSON_AddStringToObject(response, "container", fmt->name);
    }
    cJSON_AddNumberToObject(response, "video_codec", cur_video_codec);
    if (cur_video_name != NULL) {
        cJSON_AddStringToObject(response, "video_codec_name", cur_video_name);
    }
    cJSON_AddNumberToObject(response, "audio_codec", cur_audio_codec);
    if (cur_audio_name != NULL) {
        cJSON_AddStringToObject(response, "audio_codec_name", cur_audio_name);
    }
    cJSON_AddBoolToObject(response, "lossless", recording_driver_is_lossless(drv->name));
    cJSON_AddBoolToObject(response, "playback_suppression", suppress_playback ? 1 : 0);
    cJSON_AddBoolToObject(response, "playback_suppression_active",
                          sound_is_recording_playback_suppressed() ? 1 : 0);
    cJSON_AddBoolToObject(response, "warp_mode_at_start", stats.warp_mode_at_start ? 1 : 0);
    cJSON_AddNumberToObject(response, "started_unix_s", (double)stats.started_unix_s);
    cJSON_AddNumberToObject(response, "emulated_cycles_start", (double)stats.emulated_cycles_start);
    if (stats.warp_mode_at_start) {
        cJSON_AddStringToObject(response, "warning",
            "warp mode is active; VICE skips movie frames while warp is on (see vice.recording.status)");
    }
    recording_add_machine_info(response);
    if (recording_str_ieq(drv->name, "ZMBV")) {
        cJSON_AddNumberToObject(response, "segment_bytes_limit", (double)segment_bytes);
        cJSON_AddNumberToObject(response, "keyframe_interval", keyframe_interval);
        cJSON_AddBoolToObject(response, "zmbv_no_compression", zmbv_no_compression ? 1 : 0);
        recording_add_segments(response);
    }
    return response;

restore_and_fail:
    sound_set_recording_playback_suppression(0);
    if (changed_format && prefix != NULL && old_format != NULL) {
        snprintf(resource_name, sizeof(resource_name), "%sFormat", prefix);
        resources_set_string(resource_name, old_format);
    }
    if (changed_video_codec && prefix != NULL && old_video_codec >= 0) {
        snprintf(resource_name, sizeof(resource_name), "%sVideoCodec", prefix);
        resources_set_int(resource_name, old_video_codec);
    }
    if (changed_audio_codec && prefix != NULL && old_audio_codec >= 0) {
        snprintf(resource_name, sizeof(resource_name), "%sAudioCodec", prefix);
        resources_set_int(resource_name, old_audio_codec);
    }
    lib_free(old_format);
    return mcp_error(MCP_ERROR_RECORDING_FAILED, err);
}

/* =========================================================================
 * vice.recording.stop
 * ========================================================================= */

cJSON* mcp_tool_recording_stop(cJSON *params)
{
    cJSON *response;
    screenshot_recording_stats_t stats;
    size_t file_size = 0;
    unsigned int isdir = 0;
    int file_exists;
    char path[SCREENSHOT_RECORDING_PATH_LEN];
    char msg[1200];
    uint64_t cycles_elapsed;
    const char *display;
    int canvas_number;

    (void)params;
    log_message(mcp_tools_log, "Handling vice.recording.stop");

    if (!screenshot_is_recording()) {
        return mcp_error(MCP_ERROR_RECORDING_FAILED, "No recording is active");
    }

    screenshot_recording_get_stats(&stats);
    snprintf(path, sizeof(path), "%s", stats.filename);
    screenshot_stop_recording();
    sound_set_recording_playback_suppression(0);
    screenshot_recording_get_stats(&stats);
    cycles_elapsed = recording_cycles_elapsed(&stats);
    file_exists = (path[0] != '\0' && archdep_stat(path, &file_size, &isdir) == 0 && !isdir);

    log_message(mcp_tools_log, "Stopped native recording: path=%s bytes=%lu frames=%llu skipped_warp=%llu",
                path, (unsigned long)file_size,
                (unsigned long long)stats.frames_recorded,
                (unsigned long long)stats.frames_skipped_warp);

    if (!file_exists || file_size == 0) {
        snprintf(msg, sizeof(msg),
                 "Recording stopped but the output file is missing or empty: %s "
                 "(frames submitted=%llu, recorded=%llu, skipped_warp=%llu, failed=%llu)",
                 path[0] ? path : "(unknown)",
                 (unsigned long long)stats.frames_submitted,
                 (unsigned long long)stats.frames_recorded,
                 (unsigned long long)stats.frames_skipped_warp,
                 (unsigned long long)stats.frames_failed);
        return mcp_error(MCP_ERROR_RECORDING_FAILED, msg);
    }

    response = cJSON_CreateObject();
    if (response == NULL) {
        return mcp_error(MCP_ERROR_INTERNAL_ERROR, "Out of memory");
    }
    cJSON_AddStringToObject(response, "status", "stopped");
    cJSON_AddBoolToObject(response, "active", 0);
    cJSON_AddBoolToObject(response, "playback_suppression",
                          sound_get_recording_playback_suppression() ? 1 : 0);
    cJSON_AddBoolToObject(response, "playback_suppression_active",
                          sound_is_recording_playback_suppressed() ? 1 : 0);
    cJSON_AddStringToObject(response, "driver", stats.driver);
    cJSON_AddStringToObject(response, "path", path);
    display = recording_current_display();
    canvas_number = recording_canvas_for_display(display);
    cJSON_AddStringToObject(response, "display", display);
    cJSON_AddNumberToObject(response, "canvas_number", canvas_number);
    cJSON_AddNumberToObject(response, "bytes", (double)file_size);
    cJSON_AddNumberToObject(response, "frames_submitted", (double)stats.frames_submitted);
    cJSON_AddNumberToObject(response, "frames_recorded", (double)stats.frames_recorded);
    cJSON_AddNumberToObject(response, "frames_skipped_warp", (double)stats.frames_skipped_warp);
    cJSON_AddNumberToObject(response, "frames_failed", (double)stats.frames_failed);
    cJSON_AddNumberToObject(response, "emulated_cycles_elapsed", (double)cycles_elapsed);
    cJSON_AddNumberToObject(response, "host_elapsed_s", stats.host_elapsed_s);
    cJSON_AddNumberToObject(response, "host_elapsed_ticks", (double)stats.host_elapsed_ticks);
    recording_add_incomplete_info(response, &stats);
    recording_add_machine_info(response);
    if (recording_str_ieq(stats.driver, "ZMBV")) {
        recording_add_segments(response);
    }
    return response;
}

/* =========================================================================
 * vice.recording.status
 * ========================================================================= */

cJSON* mcp_tool_recording_status(cJSON *params)
{
    cJSON *response, *measured, *audio, *calculated, *estimated, *unavailable;
    cJSON *resolution;
    screenshot_recording_stats_t stats;
    soundmovie_stats_t audio_stats;
    struct video_canvas_s *canvas;
    uint64_t cycles_elapsed;
    long cps = machine_get_cycles_per_second();
    long cpf = machine_get_cycles_per_frame();
    double fps = (cpf > 0 && cps > 0) ? ((double)cps / (double)cpf) : 0.0;
    double emulated_duration = 0.0;
    uint64_t expected_samples = 0;
    int sample_rate = 0;
    int channels = 0;
    unsigned int width = 0, height = 0;
    const char *display;
    int canvas_number;

    (void)params;
    screenshot_recording_get_stats(&stats);
    soundmovie_get_stats(&audio_stats);
    cycles_elapsed = recording_cycles_elapsed(&stats);
    if (fps > 0.0) {
        emulated_duration = (double)stats.frames_submitted / fps;
    }
    sample_rate = audio_stats.sample_rate;
    channels = audio_stats.channels;
    if ((sample_rate <= 0 || channels <= 0) && resources_get_int("SoundSampleRate", &sample_rate) != 0) {
        sample_rate = 0;
    }
    if (cps > 0 && sample_rate > 0) {
        expected_samples = (uint64_t)(((double)cycles_elapsed * (double)sample_rate) / (double)cps);
    }
    display = recording_current_display();
    canvas_number = recording_canvas_for_display(display);
    canvas = machine_video_canvas_get((unsigned int)canvas_number);
    if (canvas != NULL && canvas->draw_buffer != NULL) {
        width = canvas->draw_buffer->canvas_physical_width;
        height = canvas->draw_buffer->canvas_physical_height;
        if (width == 0) width = canvas->draw_buffer->visible_width;
        if (height == 0) height = canvas->draw_buffer->visible_height;
    }

    response = cJSON_CreateObject();
    if (response == NULL) {
        return mcp_error(MCP_ERROR_INTERNAL_ERROR, "Out of memory");
    }
    cJSON_AddStringToObject(response, "status", "ok");
    cJSON_AddBoolToObject(response, "active", stats.active ? 1 : 0);
    cJSON_AddBoolToObject(response, "playback_suppression",
                          sound_get_recording_playback_suppression() ? 1 : 0);
    cJSON_AddBoolToObject(response, "playback_suppression_active",
                          sound_is_recording_playback_suppressed() ? 1 : 0);
    cJSON_AddStringToObject(response, "display", display);
    cJSON_AddNumberToObject(response, "canvas_number", canvas_number);
    cJSON_AddBoolToObject(response, "warp_mode", stats.warp_mode ? 1 : 0);
    cJSON_AddBoolToObject(response, "warp_mode_at_start", stats.warp_mode_at_start ? 1 : 0);
    recording_add_incomplete_info(response, &stats);
    if (stats.driver[0] != '\0') {
        cJSON_AddStringToObject(response, "driver", stats.driver);
        cJSON_AddStringToObject(response, "path", stats.filename);
        cJSON_AddNumberToObject(response, "started_unix_s", (double)stats.started_unix_s);
    } else {
        cJSON_AddNullToObject(response, "driver");
        cJSON_AddNullToObject(response, "path");
        cJSON_AddNullToObject(response, "started_unix_s");
    }

    measured = cJSON_CreateObject();
    cJSON_AddNumberToObject(measured, "host_elapsed_s", stats.host_elapsed_s);
    cJSON_AddNumberToObject(measured, "host_elapsed_ticks", (double)stats.host_elapsed_ticks);
    cJSON_AddNumberToObject(measured, "emulated_cycles_start", (double)stats.emulated_cycles_start);
    cJSON_AddNumberToObject(measured, "emulated_cycles_now", (double)stats.emulated_cycles_now);
    cJSON_AddNumberToObject(measured, "emulated_cycles_elapsed", (double)cycles_elapsed);
    cJSON_AddNumberToObject(measured, "emulated_frames", (double)stats.frames_submitted);
    cJSON_AddNumberToObject(measured, "frames_submitted", (double)stats.frames_submitted);
    cJSON_AddNumberToObject(measured, "frames_encoded", (double)stats.frames_recorded);
    cJSON_AddNumberToObject(measured, "frames_skipped_warp", (double)stats.frames_skipped_warp);
    cJSON_AddNumberToObject(measured, "frames_failed", (double)stats.frames_failed);
    cJSON_AddNumberToObject(measured, "warp_transitions", (double)stats.warp_transitions);
    cJSON_AddNumberToObject(measured, "last_video_cycle", (double)stats.last_video_cycle);
    cJSON_AddNumberToObject(measured, "sound_sync_warnings", (double)stats.sync_warnings);
    cJSON_AddNumberToObject(measured, "max_sync_behind_ms", stats.max_sync_behind_ms);

    audio = cJSON_CreateObject();
    cJSON_AddBoolToObject(audio, "active", audio_stats.active ? 1 : 0);
    cJSON_AddNumberToObject(audio, "sample_rate", audio_stats.sample_rate);
    cJSON_AddNumberToObject(audio, "channels", audio_stats.channels);
    cJSON_AddNumberToObject(audio, "samples_submitted", (double)audio_stats.samples_submitted);
    cJSON_AddNumberToObject(audio, "samples_encoded", (double)audio_stats.samples_encoded);
    cJSON_AddNumberToObject(audio, "encode_calls", (double)audio_stats.encode_calls);
    cJSON_AddNumberToObject(audio, "buffer_used_int16_values", audio_stats.buffer_used);
    cJSON_AddNumberToObject(audio, "buffer_size_int16_values", audio_stats.buffer_size);
    cJSON_AddNumberToObject(audio, "last_write_cycle", (double)audio_stats.last_write_cycle);
    cJSON_AddNumberToObject(audio, "last_encode_cycle", (double)audio_stats.last_encode_cycle);
    cJSON_AddStringToObject(audio, "unit",
                            "samples_submitted and samples_encoded are per-channel sample frames");
    cJSON_AddItemToObject(measured, "audio", audio);
    cJSON_AddItemToObject(response, "measured", measured);

    calculated = cJSON_CreateObject();
    cJSON_AddNumberToObject(calculated, "fps", fps);
    cJSON_AddStringToObject(calculated, "fps_basis",
                            "machine cycles_per_second / cycles_per_frame");
    cJSON_AddNumberToObject(calculated, "emulated_duration_s", emulated_duration);
    cJSON_AddStringToObject(calculated, "emulated_duration_basis",
                            "emulated_frames / fps; calculated from measured frame count");
    if (stats.host_elapsed_s > 0.0) {
        cJSON_AddNumberToObject(calculated, "host_to_emulated_ratio",
                                emulated_duration / stats.host_elapsed_s);
    }
    resolution = cJSON_CreateObject();
    cJSON_AddNumberToObject(resolution, "width", width);
    cJSON_AddNumberToObject(resolution, "height", height);
    cJSON_AddItemToObject(calculated, "native_resolution", resolution);
    if (channels > 0) {
        cJSON_AddNumberToObject(calculated, "audio_buffer_pending_samples",
                                (double)audio_stats.buffer_used / (double)channels);
        cJSON_AddNumberToObject(calculated, "audio_buffer_capacity_samples",
                                (double)audio_stats.buffer_size / (double)channels);
        cJSON_AddNumberToObject(calculated, "audio_samples_pending_encode",
                                (double)(audio_stats.samples_submitted - audio_stats.samples_encoded) -
                                    ((double)audio_stats.buffer_used / (double)channels));
    }
    cJSON_AddItemToObject(response, "calculated", calculated);

    estimated = cJSON_CreateObject();
    if (expected_samples > 0) {
        cJSON_AddNumberToObject(estimated, "audio_samples_generated",
                                (double)expected_samples);
    } else {
        cJSON_AddNullToObject(estimated, "audio_samples_generated");
    }
    cJSON_AddStringToObject(estimated, "audio_samples_generated_basis",
        "emulated_cycles_elapsed * sample_rate / cycles_per_second assuming sound emulation ran "
        "at full rate; not valid across warp mode where VICE may disable sound emulation");
    cJSON_AddItemToObject(response, "estimated", estimated);

    unavailable = cJSON_CreateObject();
    cJSON_AddStringToObject(unavailable, "dropped_frames",
        "warp-mode skips are measured (frames_skipped_warp); other frame drops are not exposed by the driver");
    cJSON_AddStringToObject(unavailable, "duplicated_frames",
        "not measured; not exposed by the ZMBV/FFmpeg drivers");
    cJSON_AddStringToObject(unavailable, "audio_underruns",
        "not applicable to the file-based soundmovie writer; no playback device is involved");
    cJSON_AddStringToObject(unavailable, "audio_overruns",
        "not measured; audio buffer pending and encode counts are exposed instead");
    cJSON_AddStringToObject(unavailable, "encoder_backlog",
        "video and audio encoding are synchronous on the emulator thread; no background queue");
    cJSON_AddStringToObject(unavailable, "container_timestamps",
        "encoded timestamps and final container duration must be measured from the output file (ffprobe)");
    cJSON_AddItemToObject(response, "unavailable", unavailable);

    recording_add_machine_info(response);
    recording_add_events(response);
    if (recording_str_ieq(stats.driver, "ZMBV")) {
        recording_add_segments(response);
    }
    return response;
}
