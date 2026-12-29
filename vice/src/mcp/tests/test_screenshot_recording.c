/*
 * test_screenshot_recording.c - Unit tests for screenshot.c recording core
 *
 * Regression tests for the native recording state in vice/src/screenshot.c:
 * - screenshot_try_reopen() passes saved globals to screenshot_save(), which
 *   must not free its own arguments before duplicating them
 * - a SID snapshot's "prepare reopen" must not reopen and truncate the master
 * - cumulative emulated cycle accounting across repeated machine resets
 */

#include "vice.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../screenshot.c"

/* -------------------------------------------------------------------------
 * Minimal VICE stubs; allocations are poisoned on free so a use-after-free
 * of the saved reopen names is detected deterministically.
 * ------------------------------------------------------------------------- */

CLOCK maincpu_clk = 0;

typedef struct {
    size_t size;
    unsigned long long magic;
} test_alloc_header_t;

#define TEST_ALLOC_MAGIC 0x5C0FFEE123456789ULL

static void *test_alloc(size_t size)
{
    test_alloc_header_t *header = malloc(sizeof(*header) + size + 1);
    if (header == NULL) {
        return NULL;
    }
    header->size = size;
    header->magic = TEST_ALLOC_MAGIC;
    return header + 1;
}

static test_alloc_header_t *test_header(void *ptr)
{
    test_alloc_header_t *header = ((test_alloc_header_t *)ptr) - 1;
    if (header->magic != TEST_ALLOC_MAGIC) {
        fprintf(stderr, "bad allocation header in test\n");
        abort();
    }
    return header;
}

void *lib_calloc(size_t nmemb, size_t size)
{
    size_t total = nmemb * size;
    void *ptr = test_alloc(total);
    if (ptr != NULL) {
        memset(ptr, 0, total + 1);
    }
    return ptr;
}

void lib_free(void *ptr)
{
    test_alloc_header_t *header;
    if (ptr == NULL) {
        return;
    }
    header = test_header(ptr);
    /* Leave a short valid, wrong string behind instead of the freed value. */
    memset(ptr, 0, header->size + 1);
    ((char *)ptr)[0] = 'X';
    header->magic = 0;
    free(header);
}

char *lib_strdup(const char *str)
{
    size_t len;
    char *copy;
    if (str == NULL) {
        return NULL;
    }
    len = strlen(str) + 1;
    copy = test_alloc(len);
    if (copy != NULL) {
        memcpy(copy, str, len);
    }
    return copy;
}

char *lib_msprintf(const char *fmt, ...)
{
    va_list ap, copy;
    int len;
    char *result;

    va_start(ap, fmt);
    va_copy(copy, ap);
    len = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (len < 0) {
        va_end(ap);
        return NULL;
    }
    result = test_alloc((size_t)len + 1);
    if (result != NULL) {
        vsnprintf(result, (size_t)len + 1, fmt, ap);
    }
    va_end(ap);
    return result;
}

log_t log_open(const char *id)
{
    (void)id;
    return 1;
}

int log_message(log_t log, const char *format, ...)
{
    (void)log;
    (void)format;
    return 0;
}

int log_warning(log_t log, const char *format, ...)
{
    (void)log;
    (void)format;
    return 0;
}

int log_error(log_t log, const char *format, ...)
{
    (void)log;
    (void)format;
    return 0;
}

static int test_warp_mode = 0;

int vsync_get_warp_mode(void)
{
    return test_warp_mode;
}

void vsync_on_vsync_do(vsync_callback_func_t callback_func, void *callback_param)
{
    (void)callback_func;
    (void)callback_param;
}

static int test_recording_density_lock = 0;
static int test_recording_playback_suppression = 0;
static int test_sound_flush_calls = 0;
static int test_order_counter = 0;
static int test_sound_flush_order = 0;
static int test_driver_close_order = 0;

void sound_set_recording_density_lock(int enable)
{
    test_recording_density_lock = enable ? 1 : 0;
}

void sound_recording_flush_pending(void)
{
    test_sound_flush_calls++;
    test_sound_flush_order = ++test_order_counter;
}

void sound_set_recording_playback_suppression(int enable)
{
    test_recording_playback_suppression = enable ? 1 : 0;
}

int sound_get_recording_playback_suppression(void)
{
    return test_recording_playback_suppression;
}

int sound_is_recording_playback_suppressed(void)
{
    return test_recording_playback_suppression;
}

int resources_get_string(const char *name, const char **value_return)
{
    (void)name;
    if (value_return != NULL) {
        *value_return = NULL;
    }
    return -1;
}

int resources_set_string(const char *name, const char *value)
{
    (void)name;
    (void)value;
    return 0;
}

int resources_register_string(const resource_string_t *r)
{
    (void)r;
    return 0;
}

int cmdline_register_options(const cmdline_option_t *c)
{
    (void)c;
    return 0;
}

int util_string_set(char **str, const char *new_value)
{
    (void)str;
    (void)new_value;
    return 0;
}

static tick_t test_tick = 1000000;
typedef uint64_t tick64_t;
static tick64_t test_tick64 = 1000000000ULL;

tick_t tick_now(void)
{
    return test_tick;
}

tick_t tick_now_delta(tick_t previous_tick)
{
    return test_tick - previous_tick;
}

tick64_t tick_now_64(void)
{
    return test_tick64;
}

tick64_t tick_now_64_delta(tick64_t previous_tick)
{
    return test_tick64 >= previous_tick ? test_tick64 - previous_tick : 0;
}

tick_t tick_per_second(void)
{
    return 1000000;
}

void ui_error(const char *format, ...)
{
    (void)format;
}

void ui_display_recording(int recording_status)
{
    (void)recording_status;
}

bool monitor_is_inside_monitor(void)
{
    return false;
}

video_canvas_t *ui_get_active_canvas(void)
{
    return NULL;
}

static int test_canvas_storage;
static palette_t test_palette;

int machine_screenshot(struct screenshot_s *screenshot, struct video_canvas_s *canvas)
{
    (void)canvas;
    memset(screenshot, 0, sizeof(*screenshot));
    screenshot->palette = &test_palette;
    return 0;
}

/* Fake recording driver.  Its save() truncates like ZMBV and its close()
 * appends a marker so a replacement/truncation of the master is visible. */
static int fake_save_calls;
static int fake_close_calls;
static int fake_record_calls;
static uint64_t fake_close_cycles;
static char fake_current_path[512];
static char fake_save_filename[512];

static int fake_save(struct screenshot_s *screenshot, const char *filename)
{
    FILE *f;
    (void)screenshot;
    fake_save_calls++;
    snprintf(fake_current_path, sizeof(fake_current_path), "%s", filename);
    snprintf(fake_save_filename, sizeof(fake_save_filename), "%s", filename);
    f = fopen(filename, "wb");
    if (f != NULL) {
        fputs("BEGIN", f);
        fclose(f);
    }
    return 0;
}

static int fake_close(struct screenshot_s *screenshot)
{
    FILE *f;
    (void)screenshot;
    fake_close_calls++;
    test_driver_close_order = ++test_order_counter;
    fake_close_cycles = screenshot_recording_emulated_cycles_now();
    f = fopen(fake_current_path, "ab");
    if (f != NULL) {
        fputs("END", f);
        fclose(f);
    }
    return 0;
}

static int fake_record(struct screenshot_s *screenshot)
{
    (void)screenshot;
    fake_record_calls++;
    return 0;
}

static gfxoutputdrv_t fake_driver = {
    GFXOUTPUTDRV_TYPE_VIDEO,
    "ZMBV",
    "ZMBV",
    "avi",
    NULL,
    NULL,
    fake_close,
    NULL,
    fake_save,
    NULL,
    fake_record,
    NULL,
    NULL,
    NULL
#ifdef FEATURE_CPUMEMHISTORY
    , NULL
#endif
};

gfxoutputdrv_t *gfxoutput_get_driver(const char *drvname)
{
    if (drvname != NULL && strcmp(drvname, "ZMBV") == 0) {
        return &fake_driver;
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Test helpers and tests
 * ------------------------------------------------------------------------- */

static int test_failures = 0;
static int test_checks = 0;

#define CHECK(condition) do { \
    test_checks++; \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        test_failures++; \
    } \
} while (0)

static const char *test_master = "./vice_mcp_core_master.avi";

static void reset_state(void)
{
    if (screenshot_is_recording()) {
        screenshot_stop_recording();
    }
    screenshot_shutdown();
    memset(&recording_stats, 0, sizeof(recording_stats));
    recording_event_count = 0;
    recording_session_valid = 0;
    recording_driver = NULL;
    recording_canvas = NULL;
    recording_elapsed_cycles = 0;
    recording_epoch_start_clock = 0;
    recording_reset_clock = 0;
    recording_reset_clock_valid = 0;
    reopen = 0;
    reopen_recording_canvas = NULL;
    fake_save_calls = 0;
    fake_close_calls = 0;
    fake_record_calls = 0;
    fake_close_cycles = 0;
    fake_current_path[0] = '\0';
    fake_save_filename[0] = '\0';
    test_warp_mode = 0;
    test_recording_playback_suppression = 0;
    test_sound_flush_calls = 0;
    test_order_counter = 0;
    test_sound_flush_order = 0;
    test_driver_close_order = 0;
    test_tick = 1000000;
    test_tick64 = 1000000000ULL;
    maincpu_clk = 0;
    remove(test_master);
    screenshot_init();
}

static int file_equals(const char *path, const char *expected)
{
    char buffer[128];
    FILE *f = fopen(path, "rb");
    size_t got;
    if (f == NULL) {
        return 0;
    }
    got = fread(buffer, 1, sizeof(buffer) - 1, f);
    fclose(f);
    buffer[got] = '\0';
    return strcmp(buffer, expected) == 0;
}

static void test_reopen_uses_stable_arguments(void)
{
    reset_state();
    maincpu_clk = 1000;
    CHECK(test_recording_density_lock == 0);
    CHECK(test_recording_playback_suppression == 0);
    sound_set_recording_playback_suppression(1);
    CHECK(screenshot_save("ZMBV", test_master, (struct video_canvas_s *)&test_canvas_storage) == 0);
    CHECK(screenshot_is_recording() == 1);
    CHECK(test_recording_density_lock == 1);
    CHECK(fake_save_calls == 1);
    screenshot_stop_recording();
    CHECK(screenshot_is_recording() == 0);
    CHECK(test_recording_density_lock == 0);
    CHECK(test_recording_playback_suppression == 0);

    /* Exercise screenshot_try_reopen() with its aliased saved names. */
    reopen = 1;
    screenshot_try_reopen();

    CHECK(fake_save_calls == 2);
    CHECK(strcmp(fake_save_filename, test_master) == 0);
    CHECK(reopen_recording_drivername != NULL);
    CHECK(strcmp(reopen_recording_drivername, "ZMBV") == 0);
    CHECK(reopen_filename != NULL);
    CHECK(strcmp(reopen_filename, test_master) == 0);
    CHECK(strcmp(recording_stats.filename, test_master) == 0);
    CHECK(screenshot_is_recording() == 1);

    screenshot_stop_recording();
    reset_state();
}

static void test_stop_flushes_audio_before_driver_close(void)
{
    reset_state();
    maincpu_clk = 1000;
    CHECK(screenshot_save("ZMBV", test_master, (struct video_canvas_s *)&test_canvas_storage) == 0);
    CHECK(test_sound_flush_calls == 0);
    test_order_counter = 0;
    screenshot_stop_recording();
    /* The partial audio buffer must be flushed into the active segment before
     * the driver finalizes it, and only once for the stop. */
    CHECK(test_sound_flush_calls == 1);
    CHECK(fake_close_calls == 1);
    CHECK(test_sound_flush_order == 1);
    CHECK(test_driver_close_order == 2);
    CHECK(test_recording_density_lock == 0);
    /* A repeated stop must not flush or finalize the recording a second time. */
    screenshot_stop_recording();
    CHECK(test_sound_flush_calls == 1);
    CHECK(fake_close_calls == 1);
    reset_state();
}

static void test_prepare_reopen_keeps_master(void)
{
    int i;
    int saw_blocked_event = 0;

    reset_state();
    maincpu_clk = 1000;
    CHECK(screenshot_save("ZMBV", test_master, (struct video_canvas_s *)&test_canvas_storage) == 0);
    CHECK(screenshot_is_recording() == 1);

    screenshot_prepare_reopen();
    CHECK(reopen == 0);
    for (i = 0; i < screenshot_recording_event_count(); i++) {
        screenshot_recording_event_t event;
        if (screenshot_recording_event_get(i, &event) == 0 &&
            strcmp(event.name, "snapshot_reopen_blocked") == 0) {
            saw_blocked_event = 1;
        }
    }
    CHECK(saw_blocked_event);

    /* sound_close() reaches zmbv_soundmovie_close(), which stops recording. */
    screenshot_stop_recording();
    CHECK(screenshot_is_recording() == 0);
    CHECK(fake_close_calls == 1);
    CHECK(file_equals(test_master, "BEGINEND"));

    /* A later reopen must not truncate the finalized master. */
    screenshot_try_reopen();
    CHECK(fake_save_calls == 1);
    CHECK(file_equals(test_master, "BEGINEND"));

    reset_state();
}

static void test_clock_accounting_across_repeated_resets(void)
{
    screenshot_recording_stats_t stats;

    reset_state();
    maincpu_clk = 1000;
    CHECK(screenshot_save("ZMBV", test_master, (struct video_canvas_s *)&test_canvas_storage) == 0);
    screenshot_recording_get_stats(&stats);
    CHECK(stats.emulated_cycles_start == 1000);
    CHECK(stats.emulated_cycles_now == 1000);

    /* First reset at virtual cycle 5000. */
    maincpu_clk = 5000;
    screenshot_recording_note_reset("machine_reset_hard");
    maincpu_clk = 6;
    screenshot_recording_clock_reset();
    screenshot_recording_get_stats(&stats);
    CHECK(stats.emulated_cycles_start == 1000);
    CHECK(stats.emulated_cycles_now == 5000);
    CHECK(screenshot_recording_event_get(1, &(screenshot_recording_event_t){0}) == 0);

    /* Second reset after 3000-6 cycles in the new epoch. */
    maincpu_clk = 3000;
    screenshot_recording_note_reset("machine_reset_soft");
    maincpu_clk = 6;
    screenshot_recording_clock_reset();
    screenshot_recording_get_stats(&stats);
    CHECK(stats.emulated_cycles_now == 1000 + (5000 - 1000) + (3000 - 6));

    /* Two reset requests before one actual reset must count the epoch once. */
    maincpu_clk = 1234;
    screenshot_recording_note_reset("machine_reset_hard");
    screenshot_recording_note_reset("machine_reset_soft");
    maincpu_clk = 6;
    screenshot_recording_clock_reset();
    screenshot_recording_get_stats(&stats);
    CHECK(stats.emulated_cycles_now == 1000 + (5000 - 1000) + (3000 - 6) + (1234 - 6));

    /* Frames still advance and record as usual after the resets. */
    maincpu_clk = 2000;
    CHECK(screenshot_record() == 0);
    screenshot_recording_get_stats(&stats);
    CHECK(stats.frames_submitted == 1);
    CHECK(stats.frames_recorded == 1);
    CHECK(stats.frames_failed == 0);
    CHECK(stats.last_video_cycle == 1000 + (5000 - 1000) + (3000 - 6) + (1234 - 6) + (2000 - 6));

    screenshot_stop_recording();
    reset_state();
}

static void test_final_emulated_clock_survives_session_close(void)
{
    screenshot_recording_stats_t stats;

    reset_state();
    maincpu_clk = 1000;
    CHECK(screenshot_save("ZMBV", test_master, (struct video_canvas_s *)&test_canvas_storage) == 0);
    CHECK(screenshot_record() == 0);
    maincpu_clk = 5000;
    screenshot_stop_recording();
    /* The driver close callback must see the frozen final clock, not the
     * session start, so the last segment endpoint is correct. */
    CHECK(fake_close_cycles == 5000);
    screenshot_recording_get_stats(&stats);
    CHECK(stats.emulated_cycles_now == 5000);
    CHECK(screenshot_recording_emulated_cycles_now() == 5000);

    /* Driver-reported incompleteness survives stop for status queries. */
    screenshot_recording_note_incomplete("avi_size_limit_reached");
    screenshot_recording_get_stats(&stats);
    CHECK(stats.incomplete == 1);
    CHECK(strcmp(stats.incomplete_reason, "avi_size_limit_reached") == 0);
    reset_state();
}

static void test_host_clock_crosses_32bit_boundary_monotonic(void)
{
    screenshot_recording_stats_t stats;
    screenshot_recording_event_t event;
    const uint64_t hour_ticks = 3600ULL * 1000000ULL;

    reset_state();
    /* Start 5 s before the old 32-bit microsecond tick boundary (2^32 ticks =
     * 4294.967296 s). Advancing 90 minutes crosses the old wrap point but
     * finishes well below any 64-bit boundary. */
    test_tick64 = 0x100000000ULL - 5ULL * 1000000ULL;
    maincpu_clk = 1000;
    CHECK(screenshot_save("ZMBV", test_master, (struct video_canvas_s *)&test_canvas_storage) == 0);

    test_tick64 += 5ULL * 1000000ULL + hour_ticks;
    screenshot_recording_get_stats(&stats);
    CHECK(stats.host_elapsed_ticks == 5ULL * 1000000ULL + hour_ticks);
    CHECK(stats.host_elapsed_s > 3604.99 && stats.host_elapsed_s < 3605.01);

    screenshot_recording_note_event("after_wrap", "crossed 2^32 ticks");
    CHECK(screenshot_recording_event_get(screenshot_recording_event_count() - 1, &event) == 0);
    CHECK(event.host_elapsed_ticks == stats.host_elapsed_ticks);

    screenshot_stop_recording();
    screenshot_recording_get_stats(&stats);
    CHECK(stats.host_elapsed_ticks == 5ULL * 1000000ULL + hour_ticks);
    CHECK(stats.host_elapsed_s > 3604.99 && stats.host_elapsed_s < 3605.01);

    reset_state();
}

int main(void)
{
    printf("=== Screenshot Recording Core Tests ===\n");
    test_reopen_uses_stable_arguments();
    test_stop_flushes_audio_before_driver_close();
    test_prepare_reopen_keeps_master();
    test_clock_accounting_across_repeated_resets();
    test_final_emulated_clock_survives_session_close();
    test_host_clock_crosses_32bit_boundary_monotonic();

    printf("Checks: %d, Failures: %d\n", test_checks, test_failures);
    if (test_failures != 0) {
        printf("FAILURE\n");
        return 1;
    }
    printf("SUCCESS\n");
    return 0;
}
