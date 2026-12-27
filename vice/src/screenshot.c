/** \file   src/screenshot.c
 * \brief   Screenshot/video recording module
 *
 * screenshot.c - Create a screenshot.
 *
 * Written by
 *  Andreas Boose <viceteam@t-online.de>
 *  Andreas Matthies <andreas.matthies@gmx.net>
 *  Marco van den Heuvel <blackystardust68@yahoo.com>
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

#include "vice.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif

#include "archdep.h"
#include "cmdline.h"
#include "gfxoutput.h"
#include "lib.h"
#include "log.h"
#include "machine.h"
#include "maincpu.h"
#include "palette.h"
#include "resources.h"
#include "screenshot.h"
#include "sound.h"
#include "uiapi.h"
#include "util.h"
#include "video.h"
#include "monitor.h"
#include "ui.h"
#include "vsync.h"

/* #define DEBUG_SCREENSHOT */

#ifdef DEBUG_SCREENSHOT
#define DBG(x) log_printf x
#else
#define DBG(x)
#endif

static log_t screenshot_log = LOG_DEFAULT;
static gfxoutputdrv_t *recording_driver;
static struct video_canvas_s *recording_canvas;

static int reopen = 0;
static char *reopen_recording_drivername;
static struct video_canvas_s *reopen_recording_canvas;
static char *reopen_filename;
static char *autosave_screenshot_format;

/* Recording diagnostics, read by the MCP recording tools. All of these are
 * touched on the emulator thread: the drivers record from screenshot_record()
 * (end of frame) and MCP tool calls also run on the emulator thread. */
static screenshot_recording_stats_t recording_stats;
static screenshot_recording_event_t recording_events[SCREENSHOT_RECORDING_MAX_EVENTS];
static int recording_event_count;
static tick64_t recording_start_tick;
static int recording_session_valid;
static int recording_last_warp_state;
static int recording_warp_known;
/* Cumulative cycles before the current clock epoch: maincpu_clk restarts near
 * 0 on a reset, so complete each epoch at the reset and count elapsed time
 * from the epoch start instead of subtracting clocks from different epochs. */
static uint64_t recording_elapsed_cycles;
static uint64_t recording_epoch_start_clock;
static uint64_t recording_reset_clock;
static int recording_reset_clock_valid;

static uint64_t screenshot_recording_elapsed_cycles(void)
{
    uint64_t now;

    if (!recording_session_valid) {
        return 0;
    }
    now = (uint64_t)maincpu_clk;
    if (now >= recording_epoch_start_clock) {
        return recording_elapsed_cycles + (now - recording_epoch_start_clock);
    }
    return recording_elapsed_cycles;
}

static uint64_t screenshot_recording_clock_now(void)
{
    return recording_stats.emulated_cycles_start + screenshot_recording_elapsed_cycles();
}

uint64_t screenshot_recording_emulated_cycles_now(void)
{
    /* During close the session is already invalidated, but drivers still
     * need the frozen final emulated clock for the last segment endpoint. */
    if (!recording_session_valid) {
        return recording_stats.emulated_cycles_now;
    }
    return screenshot_recording_clock_now();
}

static uint64_t screenshot_recording_host_elapsed_ticks(void)
{
    if (!recording_session_valid) {
        return 0;
    }
    return tick_now_64_delta(recording_start_tick);
}

static double screenshot_recording_host_elapsed(void)
{
    uint64_t ticks;
    tick_t rate;

    if (!recording_session_valid) {
        return 0.0;
    }
    ticks = screenshot_recording_host_elapsed_ticks();
    rate = tick_per_second();
    if (rate == 0) {
        return 0.0;
    }
    return (double)ticks / (double)rate;
}

void screenshot_recording_note_event(const char *name, const char *detail)
{
    screenshot_recording_event_t *event;

    if (!recording_session_valid || name == NULL) {
        return;
    }
    if (recording_event_count >= SCREENSHOT_RECORDING_MAX_EVENTS) {
        memmove(&recording_events[0], &recording_events[1],
                (SCREENSHOT_RECORDING_MAX_EVENTS - 1) * sizeof(recording_events[0]));
        recording_event_count = SCREENSHOT_RECORDING_MAX_EVENTS - 1;
    }
    event = &recording_events[recording_event_count++];
    memset(event, 0, sizeof(*event));
    snprintf(event->name, sizeof(event->name), "%s", name);
    if (detail != NULL) {
        snprintf(event->detail, sizeof(event->detail), "%s", detail);
    }
    event->host_elapsed_ticks = screenshot_recording_host_elapsed_ticks();
    event->host_elapsed_s = screenshot_recording_host_elapsed();
    event->emulated_frames = recording_stats.frames_submitted;
    event->emulated_cycles = screenshot_recording_clock_now();
}

void screenshot_recording_note_incomplete(const char *reason)
{
    /* Drivers may report this from their close callback, after the session
     * was invalidated, so persist it in the frozen recording statistics. */
    if (reason == NULL || reason[0] == '\0') {
        return;
    }
    recording_stats.incomplete = 1;
    snprintf(recording_stats.incomplete_reason,
             sizeof(recording_stats.incomplete_reason), "%s", reason);
}

void screenshot_recording_note_reset(const char *event_name)
{
    if (!recording_session_valid) {
        return;
    }
    /* Timestamp the reset with the cycle counter before it restarts.  The
     * clock epoch is closed in screenshot_recording_clock_reset() when the
     * CPU actually resets, so repeated reset requests do not double count. */
    screenshot_recording_note_event(event_name, NULL);
    recording_reset_clock = (uint64_t)maincpu_clk;
    recording_reset_clock_valid = 1;
}

void screenshot_recording_clock_reset(void)
{
    uint64_t old_clock;

    if (!recording_session_valid) {
        return;
    }
    if (recording_reset_clock_valid) {
        old_clock = recording_reset_clock;
    } else {
        old_clock = (uint64_t)maincpu_clk;
    }
    if (old_clock > recording_epoch_start_clock) {
        recording_elapsed_cycles += old_clock - recording_epoch_start_clock;
    }
    recording_epoch_start_clock = (uint64_t)maincpu_clk;
    recording_reset_clock_valid = 0;
    recording_reset_clock = 0;
}

void screenshot_recording_note_sync_warning(double behind_ms)
{
    char detail[64];

    if (recording_driver == NULL) {
        return;
    }
    recording_stats.sync_warnings++;
    if (behind_ms > recording_stats.max_sync_behind_ms) {
        recording_stats.max_sync_behind_ms = behind_ms;
    }
    snprintf(detail, sizeof(detail), "%.3f ms behind", behind_ms);
    screenshot_recording_note_event("sound_sync_warning", detail);
}

void screenshot_recording_get_stats(screenshot_recording_stats_t *stats)
{
    if (stats == NULL) {
        return;
    }
    *stats = recording_stats;
    stats->active = (recording_driver != NULL);
    stats->warp_mode = vsync_get_warp_mode() ? 1 : 0;
    if (stats->active) {
        stats->host_elapsed_ticks = screenshot_recording_host_elapsed_ticks();
        stats->host_elapsed_s = screenshot_recording_host_elapsed();
        stats->emulated_cycles_now = screenshot_recording_clock_now();
    }
}

int screenshot_recording_event_count(void)
{
    return recording_event_count;
}

int screenshot_recording_event_get(int index, screenshot_recording_event_t *event)
{
    if (event == NULL || index < 0 || index >= recording_event_count) {
        return -1;
    }
    *event = recording_events[index];
    return 0;
}


/** \brief  Initialize module
 *
 * \return  0 on success (always)
 */
int screenshot_init(void)
{
    /* Setup logging system.  */
    screenshot_log = log_open("Screenshot");
    recording_driver = NULL;
    recording_canvas = NULL;

    reopen_recording_drivername = NULL;
    reopen_filename = NULL;
    return 0;
}


/** \brief  Clean up memory resources used by the module
 */
void screenshot_shutdown(void)
{
    if (recording_driver != NULL) {
        log_message(screenshot_log, "Finalizing active recording at shutdown.");
        screenshot_stop_recording();
    }
    lib_free(reopen_recording_drivername);
    lib_free(reopen_filename);
    lib_free(autosave_screenshot_format);
    reopen_recording_drivername = NULL;
    reopen_filename = NULL;
    autosave_screenshot_format = NULL;
}



/*-----------------------------------------------------------------------*/

static void screenshot_line_data(screenshot_t *screenshot, uint8_t *data,
                                 unsigned int line, unsigned int mode)
{
    unsigned int i;
    uint8_t *line_base;
    uint8_t color;

    if (line > screenshot->height) {
        log_error(screenshot_log, "Invalild line `%u' request.", line);
        return;
    }

#define BUFFER_LINE_START(i, n) ((i)->draw_buffer + (n) * (i)->draw_buffer_line_size)

    line_base = BUFFER_LINE_START(screenshot,
                                  (line + screenshot->y_offset)
                                  * screenshot->size_height);

    switch (mode) {
        case SCREENSHOT_MODE_PALETTE:
            for (i = 0; i < screenshot->width; i++) {
                data[i] = screenshot->color_map[line_base[i * screenshot->size_width + screenshot->x_offset]];
            }
            break;
        case SCREENSHOT_MODE_RGB32:
            for (i = 0; i < screenshot->width; i++) {
                color = screenshot->color_map[line_base[i * screenshot->size_width + screenshot->x_offset]];
                data[i * 4] = screenshot->palette->entries[color].red;
                data[i * 4 + 1] = screenshot->palette->entries[color].green;
                data[i * 4 + 2] = screenshot->palette->entries[color].blue;
                data[i * 4 + 3] = 0;
            }
            break;
        case SCREENSHOT_MODE_RGB24:
            for (i = 0; i < screenshot->width; i++) {
                color = screenshot->color_map[line_base[i * screenshot->size_width + screenshot->x_offset]];
                data[i * 3] = screenshot->palette->entries[color].red;
                data[i * 3 + 1] = screenshot->palette->entries[color].green;
                data[i * 3 + 2] = screenshot->palette->entries[color].blue;
            }
            break;
        default:
            log_error(screenshot_log, "Invalid mode %u.", mode);
    }
}

/*-----------------------------------------------------------------------*/
static int screenshot_save_core(screenshot_t *screenshot, gfxoutputdrv_t *drv,
                                const char *filename)
{
    unsigned int i;

    screenshot->width = screenshot->max_width & ~3;
    screenshot->height = screenshot->last_displayed_line - screenshot->first_displayed_line + 1;
    screenshot->y_offset = screenshot->first_displayed_line;

    screenshot->color_map = lib_calloc(1, 256);

    for (i = 0; i < screenshot->palette->num_entries; i++) {
        screenshot->color_map[i] = i;
    }

    screenshot->convert_line = screenshot_line_data;

    if (drv != NULL) {
        if (drv->save_native != NULL) {
            /* It's a native screenshot. */
            if ((drv->save_native)(screenshot, filename) < 0) {
                log_error(screenshot_log, "Saving failed...");
                lib_free(screenshot->color_map);
                return -1;
            }
        } else {
            /* It's a usual screenshot. */
            if ((drv->save)(screenshot, filename) < 0) {
                log_error(screenshot_log, "Saving failed...");
                lib_free(screenshot->color_map);
                return -1;
            }
        }
    } else {
        /* We're recording a movie */
        if (vsync_get_warp_mode() == 0) {
            /* skip recording when warpmode is active, this doesn't really work -
               and unless we significantly change what warpmode does can not work */
            if ((recording_driver->record)(screenshot) < 0) {
                recording_stats.frames_failed++;
                log_error(screenshot_log, "Recording failed...");
                lib_free(screenshot->color_map);
                return -1;
            }
            recording_stats.frames_recorded++;
        } else {
            recording_stats.frames_skipped_warp++;
        }
    }

    lib_free(screenshot->color_map);
    return 0;
}

/*-----------------------------------------------------------------------*/

int screenshot_save(const char *drvname, const char *filename,
                    struct video_canvas_s *canvas)
{
    screenshot_t screenshot;
    gfxoutputdrv_t *drv;
    const char *saved_filename = filename;
    int result;

    DBG(("screenshot_save(%s, %s, ...)", drvname, filename));

    if ((drv = gfxoutput_get_driver(drvname)) == NULL) {
        return -1;
    }

    if (drv->record != NULL && recording_driver != NULL) {
        log_error(screenshot_log, "Recording already active (%s).", recording_stats.driver);
        return -1;
    }
    if (recording_driver == drv) {
        ui_error("Sorry. Multiple recording is not supported.");
        return -1;
    }

    if (machine_screenshot(&screenshot, canvas) < 0) {
        log_error(screenshot_log, "Retrieving screen geometry failed.");
        return -1;
    }

    if (drv->record != NULL) {
        char *new_reopen_drivername;
        char *new_reopen_filename;

        /* Duplicate the incoming names before freeing the saved copies: when
         * screenshot_try_reopen() calls us, drvname and filename are the saved
         * copies themselves. */
        new_reopen_drivername = lib_strdup(drvname);
        new_reopen_filename = lib_strdup(filename);
        if (new_reopen_drivername == NULL || new_reopen_filename == NULL) {
            lib_free(new_reopen_drivername);
            lib_free(new_reopen_filename);
            log_error(screenshot_log, "Out of memory while starting recording.");
            return -1;
        }

        memset(&recording_stats, 0, sizeof(recording_stats));
        recording_event_count = 0;
        recording_session_valid = 1;
        recording_start_tick = tick_now_64();
        recording_elapsed_cycles = 0;
        recording_epoch_start_clock = (uint64_t)maincpu_clk;
        recording_reset_clock = 0;
        recording_reset_clock_valid = 0;
        recording_stats.started_unix_s = (int64_t)time(NULL);
        recording_stats.emulated_cycles_start = recording_epoch_start_clock;
        recording_stats.emulated_cycles_now = recording_stats.emulated_cycles_start;
        recording_stats.warp_mode_at_start = vsync_get_warp_mode() ? 1 : 0;
        recording_last_warp_state = recording_stats.warp_mode_at_start;
        recording_warp_known = 1;
        snprintf(recording_stats.driver, sizeof(recording_stats.driver), "%s", drv->name);
        snprintf(recording_stats.filename, sizeof(recording_stats.filename), "%s", new_reopen_filename);
        saved_filename = new_reopen_filename;

        recording_driver = drv;
        recording_canvas = canvas;

        lib_free(reopen_recording_drivername);
        lib_free(reopen_filename);
        reopen_recording_drivername = new_reopen_drivername;
        reopen_recording_canvas = canvas;
        reopen_filename = new_reopen_filename;
    }

    result = screenshot_save_core(&screenshot, drv, saved_filename);
    DBG(("screenshot_save_core result:%d", result));
    if (result < 0) {
        recording_driver = NULL;
        recording_canvas = NULL;
        if (drv->record != NULL) {
            recording_stats.active = 0;
            recording_session_valid = 0;
            recording_event_count = 0;
        }
    } else if (drv->record != NULL) {
        char detail[SCREENSHOT_RECORDING_EVENT_DETAIL_LEN];
        /* Keep recorded audio at the normal emulated timeline density while
         * -speed > 100 accelerates host wall time. */
        sound_set_recording_density_lock(1);
        snprintf(detail, sizeof(detail), "driver=%s path=%s", drv->name, saved_filename);
        screenshot_recording_note_event("recording_start", detail);
        if (recording_stats.warp_mode_at_start) {
            screenshot_recording_note_event("warp_active_at_start",
                "warp mode is on; movie frames are skipped while warp is active");
        }
    }

    return result;
}

#ifdef FEATURE_CPUMEMHISTORY
int memmap_screenshot_save(const char *drvname, const char *filename, int x_size, int y_size, uint8_t *gfx, uint8_t *palette)
{
    gfxoutputdrv_t *drv;

    if ((drv = gfxoutput_get_driver(drvname)) == NULL) {
        return -1;
    }

    if ((drv->savememmap)(filename, x_size, y_size, gfx, palette) < 0) {
        log_error(screenshot_log, "Saving failed...");
        return -1;
    }
    return 0;
}
#endif

/* called for each frame */
int screenshot_record(void)
{
    screenshot_t screenshot;
    int result;

    if (recording_driver == NULL) {
        return 0;
    }

    recording_stats.frames_submitted++;
    recording_stats.emulated_cycles_now = screenshot_recording_clock_now();
    recording_stats.last_video_cycle = recording_stats.emulated_cycles_now;
    {
        int warp_now = vsync_get_warp_mode() ? 1 : 0;
        if (recording_warp_known && warp_now != recording_last_warp_state) {
            recording_stats.warp_transitions++;
            screenshot_recording_note_event(warp_now ? "warp_enter" : "warp_exit",
                warp_now ? "movie frames are skipped while warp is active" : NULL);
            recording_last_warp_state = warp_now;
        }
    }

    /* DBG(("screenshot_record")); */

    /* Retrive framebuffer and screen geometry.  */
    if (recording_canvas != NULL) {
        if (machine_screenshot(&screenshot, recording_canvas) < 0) {
            log_error(screenshot_log, "Retrieving screen geometry failed.");
            return -1;
        }
    } else {
        /* should not happen */
        log_error(screenshot_log, "Canvas is unknown.");
        return -1;
    }

    result = screenshot_save_core(&screenshot, NULL, NULL);
    DBG(("screenshot_record result:%d", result));
    if (result < 0) {
        /*log_error(screenshot_log, "Video recording failed, stopping...");*/
        screenshot_stop_recording();
        ui_display_recording(UI_RECORDING_STATUS_NONE);
    }

    return result;
}

void screenshot_stop_recording(void)
{
    gfxoutputdrv_t *drv = recording_driver;

    if (drv == NULL) {
        return;
    }

    recording_stats.emulated_cycles_now = screenshot_recording_clock_now();
    recording_stats.host_elapsed_ticks = screenshot_recording_host_elapsed_ticks();
    recording_stats.host_elapsed_s = screenshot_recording_host_elapsed();
    /* Flush partial audio buffers into the active segment before the driver
     * finalizes it.  Otherwise the legitimate tail samples are dropped and a
     * trailing segment can be finalized without any audio stream. */
    sound_recording_flush_pending();
    {
        char detail[SCREENSHOT_RECORDING_EVENT_DETAIL_LEN];
        snprintf(detail, sizeof(detail), "recorded=%llu skipped_warp=%llu failed=%llu",
                 (unsigned long long)recording_stats.frames_recorded,
                 (unsigned long long)recording_stats.frames_skipped_warp,
                 (unsigned long long)recording_stats.frames_failed);
        screenshot_recording_note_event("recording_stop", detail);
    }

    /* Clear the state before closing so a driver close that re-enters
     * screenshot_stop_recording() returns immediately. */
    recording_driver = NULL;
    recording_canvas = NULL;
    recording_stats.active = 0;
    recording_session_valid = 0;
    if (drv->close != NULL) {
        drv->close(NULL);
    }
    sound_set_recording_density_lock(0);
    sound_set_recording_playback_suppression(0);
}

int screenshot_is_recording(void)
{
    return (recording_driver == NULL ? 0 : 1);
}

void screenshot_prepare_reopen(void)
{
    /* Reopening the driver would open the existing master with truncation.
     * A SID snapshot load closes sound first, which finalizes the recording,
     * so block the reopen and keep the recorded material instead of replacing
     * it with a new, empty file. */
    reopen = 0;
    if (screenshot_is_recording()) {
        log_warning(screenshot_log,
                    "A recording is active; not reopening its output file after a sound reset.");
        screenshot_recording_note_event("snapshot_reopen_blocked",
            "recording output was not reopened; the existing master is preserved");
    }
}

void screenshot_try_reopen(void)
{
    if (reopen == 1) {
        screenshot_save(reopen_recording_drivername,
                        reopen_filename,
                        reopen_recording_canvas);
    }
    reopen = 0;
}

const char *screenshot_get_fext_for_format(const char *format)
{
    gfxoutputdrv_t *driver = gfxoutput_get_driver(format);
    return driver != NULL ? driver->default_extension : NULL;
}

const char *screenshot_get_quickscreenshot_format(void)
{
    const char *format;

    if (resources_get_string("QuicksaveScreenshotFormat", &format) ||
        format == NULL) {
        log_error(LOG_DEFAULT, "Quicksave screenshot format resource not set in configuration?");
        return NULL;
    }
    return format;
}

/* Create a string in the format 'yyyymmddHHMMssff' of the current time
 * Returns pointer to string if successful, NULL if an error occured.
 */
char *screenshot_create_datetime_string(void)
{
    time_t stamp = time(NULL);
    struct tm *stamp_tm = localtime(&stamp);
#ifdef HAVE_GETTIMEOFDAY
    struct timeval tv;
#else
    static unsigned int count = 0;
#endif
    char *result, buf[40];

    if (stamp_tm == NULL ||
        strftime(buf, sizeof(buf), "%Y%m%d%H%M%S", stamp_tm) == 0) {
        log_error(LOG_DEFAULT, "Could not generate autosave screenshot timestamp!");
        return NULL;
    }

#ifdef HAVE_GETTIMEOFDAY
    if (gettimeofday(&tv, NULL) < 0 ||
        (result = lib_msprintf("%s%02ld", buf, (tv.tv_usec / 10000))) == NULL) {
        log_error(LOG_DEFAULT, "Could not generate autosave screenshot microsecond timestamp!");
        return NULL;
    }
#else
    /* TODO: add support for time functions? */
    if ((result = lib_msprintf("%s-%u", buf, count)) == NULL) {
        log_error(LOG_DEFAULT, "Could not generate autosave screenshot file name!");
        return NULL;
    }
    count++;
#endif
    return result;
}

char *screenshot_create_quickscreenshot_filename(const char *format)
{
    char *date, *result;
    const char *fext;

    if ((fext = screenshot_get_fext_for_format(format)) == NULL) {
        log_error(LOG_DEFAULT, "Invalid or unsupported autosave screenshot format '%s'!", format);
        return NULL;
    }
    if ((date = screenshot_create_datetime_string()) == NULL) {
        return NULL;
    }
    result = lib_msprintf("vice-screen-%s.%s", date, fext);
    lib_free(date);

    return result;
}


static int set_autosave_screenshot_format(const char *val, void *param)
{
    if (!val || val[0] == '\0' ||
        screenshot_get_fext_for_format(val) == NULL) {
        log_error(LOG_DEFAULT, "Invalid or unset autosave screenshot format, defaulting to %s",
            SCREENSHOT_DEFAULT_QUICKSCREENSHOT_FORMAT);
        util_string_set(&autosave_screenshot_format, SCREENSHOT_DEFAULT_QUICKSCREENSHOT_FORMAT);
    } else {
        util_string_set(&autosave_screenshot_format, val);
    }
    return 0;
}


static resource_string_t resources_string[] = {
    { "QuicksaveScreenshotFormat", SCREENSHOT_DEFAULT_QUICKSCREENSHOT_FORMAT, RES_EVENT_NO, NULL,
      &autosave_screenshot_format, set_autosave_screenshot_format, NULL },
    RESOURCE_STRING_LIST_END
};

static int quicksave_set_func(const char *value, void *extra_param)
{
    char *s;
    int i = 0;;
    if (value == NULL) {
        return -1;
    }
    s = lib_strdup(value);
    while(s[i] != 0) {
        s[i] = toupper((unsigned char)s[i]);
        i++;
    }
    i = resources_set_string("QuicksaveScreenshotFormat", s);
    lib_free(s);
    return i;
}

static cmdline_option_t cmdline_options[] =
{
    { "-quicksaveformat", CALL_FUNCTION, CMDLINE_ATTRIB_NEED_ARGS,
      quicksave_set_func, NULL, "QuicksaveScreenshotFormat", NULL,
      "<Format>",
    /* KLUDGES: this should really be generated at runtime */
    "Specify format of quicksave screenshots ("
#ifdef HAVE_PNG
    "png, "
#endif
#ifdef HAVE_GIF
    "gif ,"
#endif
    "bmp, iff, pcx, ppm, 4bt, artstudio, koala, minipaint)"
    },
    CMDLINE_LIST_END
};

int screenshot_resources_init(void)
{
    return resources_register_string(resources_string);
}

int screenshot_cmdline_options_init(void)
{
    return cmdline_register_options(cmdline_options);
}


/** \brief  Callback for vsync_on_vsync_do()
 *
 * Create a screenshot on vsync to avoid tearing.
 *
 * This function is called on the VICE thread, so the canvas is retrieved in
 * ui_media_auto_screenshot() on the UI thread and passed via \a param.
 *
 * \param[in]   param   video canvas
 */
static void screenshot_auto_screenshot_vsync_callback(void *param)
{
    struct video_canvas_s *canvas = param;
    const char *format;
    char *filename;

    format = screenshot_get_quickscreenshot_format();
    if (format == NULL) {
        log_error(LOG_DEFAULT, "Failed to autosave screenshot.");
        return;
    }

    filename = screenshot_create_quickscreenshot_filename(format);
    if (filename == NULL || screenshot_save(format, filename, canvas) < 0) {
        log_error(LOG_DEFAULT, "Failed to autosave screenshot.");
    } else {
        log_message(LOG_DEFAULT, "Autosaved %s screenshot to %s", format, filename);
    }
    lib_free(filename);
}


/** \brief  Create screenshot with autogenerated filename
 *
 * Creates a screenshot with an autogenerated filename with an ISO-8601-ish
 * timestamp. See screenshot.c screenshot_get_quickscreenshot_filename().
 */
void screenshot_ui_auto_screenshot(void)
{
    if (monitor_is_inside_monitor()) {
        /* screenshot immediately if monitor is open */
        screenshot_auto_screenshot_vsync_callback((void *)ui_get_active_canvas());
    } else {
        /* queue screenshot grab on vsync to avoid tearing */
        vsync_on_vsync_do(screenshot_auto_screenshot_vsync_callback, (void *)ui_get_active_canvas());
    }
}
