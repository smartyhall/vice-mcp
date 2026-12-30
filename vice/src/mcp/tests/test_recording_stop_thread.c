/*
 * test_recording_stop_thread.c - Recording stop flush thread-context tests
 *
 * The pending-audio flush at recording stop used to call
 * mainlock_yield_begin(), which asserts that its caller is the VICE thread.
 * The GTK UI stop path (ACTION_MEDIA_STOP / the statusbar stop button) runs on
 * the UI thread while holding the mainlock, so that flush aborted an
 * assertion-enabled GTK build.  This test links the real sound.c,
 * soundmovie.c and mainlock.c (with USE_VICE_THREAD from the GTK3 build
 * config) and runs the stop flush:
 *
 *   1. on the UI thread, holding the mainlock, while the VICE thread yields
 *      it periodically (the GTK UI stop context);
 *   2. on the VICE thread, which owns the mainlock.
 *
 * Both must preserve pending samples exactly once, leave the playback buffer
 * untouched, and never disturb unrelated playback state.  The test refuses to
 * compile with NDEBUG so the mainlock assertions are active.
 */

#include "vice.h"

#ifdef NDEBUG
#error "test_recording_stop_thread must be built assertion-enabled (no NDEBUG)"
#endif

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "maincpu.h"
#include "mainlock.h"
#include "resources.h"
#include "sound.h"
#include "sounddrv/soundmovie.h"

/* The implementations are included so the test drives the real stop flush
 * and the real movie audio buffer without a full emulator. */
#include "../../sound.c"
#include "../../arch/shared/sounddrv/soundmovie.c"
#include "../../mainlock.c"

CLOCK maincpu_clk = 0;

log_t log_open(const char *id)
{
    (void)id;
    return 1;
}

int log_message(log_t log, const char *format, ...)
{
    (void)log; (void)format;
    return 0;
}

int log_warning(log_t log, const char *format, ...)
{
    (void)log; (void)format;
    return 0;
}

int log_verbose(log_t log, const char *format, ...)
{
    (void)log; (void)format;
    return 0;
}

int log_error(log_t log, const char *format, ...)
{
    (void)log; (void)format;
    return 0;
}

void tick_sleep(tick_t ticks)
{
    (void)ticks;
    usleep(1000);
}

void archdep_thread_shutdown(void)
{
}

int resources_set_string(const char *name, const char *value)
{
    (void)name; (void)value;
    return 0;
}

int resources_set_int(const char *name, int value)
{
    (void)name; (void)value;
    return 0;
}

/* Unused sound.c entry points still need link-time symbols (MinGW PE keeps
 * them with the sound device table); none of these are called by the test. */
int machine_class = 0;
bool console_mode = false;
bool video_disabled_mode = false;

static int dummy_int(void) { return 0; }
static int dummy_int_int(int a, int b) { (void)a; (void)b; return 0; }
static int dummy_int_str(const char *a, int b) { (void)a; (void)b; return 0; }
static void dummy_void(void) {}
static void dummy_void_int(int a) { (void)a; }
static void dummy_void_voidp(void *p) { (void)p; }

void *lib_malloc(size_t size) { return malloc(size); }
void *lib_realloc(void *ptr, size_t size) { return realloc(ptr, size); }
void lib_free(void *ptr) { free(ptr); }
char *lib_strdup(const char *s) { return (s != NULL) ? strdup(s) : NULL; }
char *lib_msprintf(const char *fmt, ...)
{
    (void)fmt;
    return NULL;
}
char *util_concat(const char *s1, ...)
{
    (void)s1;
    return NULL;
}
int util_strcasecmp(const char *s1, const char *s2)
{
    (void)s1; (void)s2;
    return 0;
}
int util_string_set(char **str, const char *new_value)
{
    (void)str; (void)new_value;
    return 0;
}
int resources_register_string(const resource_string_t *r)
{
    (void)r;
    return 0;
}
int resources_register_int(const resource_int_t *r)
{
    (void)r;
    return 0;
}
int cmdline_register_options(const cmdline_option_t *c)
{
    (void)c;
    return 0;
}
int archdep_is_haiku(void) { return 0; }
bool archdep_is_exiting(void) { return false; }
void archdep_sound_enable_default_device_tracking(void) {}
tick_t tick_per_second(void) { return 1000000; }
long machine_get_cycles_per_second(void) { return 985248; }
long machine_get_cycles_per_frame(void) { return 19656; }
int mon_out(const char *format, ...)
{
    (void)format;
    return 0;
}
char *sound_machine_dump_state(sound_t *psid)
{
    (void)psid;
    return NULL;
}
void sound_machine_enable(int enable) { (void)enable; }
void sound_machine_dump(void) {}
void ui_error(const char *format, ...) { (void)format; }
void ui_display_volume(int vol) { (void)vol; }
void vsync_suspend_speed_eval(void) {}

int sound_init_aiff_device(void) { return dummy_int(); }
int sound_init_dummy_device(void) { return dummy_int(); }
int sound_init_dump_device(void) { return dummy_int(); }
int sound_init_dx_device(void) { return dummy_int(); }
int sound_init_flac_device(void) { return dummy_int(); }
int sound_init_fs_device(void) { return dummy_int(); }
int sound_init_iff_device(void) { return dummy_int(); }
int sound_init_voc_device(void) { return dummy_int(); }
int sound_init_vorbis_device(void) { return dummy_int(); }
int sound_init_wav_device(void) { return dummy_int(); }
int sound_init_wmm_device(void) { return dummy_int(); }

static int test_checks;
static int test_failures;

#define CHECK(condition) do { \
    test_checks++; \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        test_failures++; \
    } \
} while (0)

#define MOVIE_BUFFER_SAMPLES 8
#define PLAYBACK_PENDING 5

static int16_t movie_buffer_storage[MOVIE_BUFFER_SAMPLES];
static soundmovie_buffer_t movie_buffer;
static int16_t movie_encoded[64];
static int movie_encoded_used;
static int movie_encode_calls;
static int movie_close_calls;

static int test_movie_init(int speed, int channels, soundmovie_buffer_t **audio_in)
{
    (void)speed;
    (void)channels;
    *audio_in = &movie_buffer;
    movie_buffer.buffer = movie_buffer_storage;
    movie_buffer.size = MOVIE_BUFFER_SAMPLES;
    movie_buffer.used = 0;
    return 0;
}

static int test_movie_encode(soundmovie_buffer_t *audio_in)
{
    if (audio_in->used >= 0 &&
        movie_encoded_used + audio_in->used <= (int)(sizeof(movie_encoded) / sizeof(movie_encoded[0]))) {
        memcpy(movie_encoded + movie_encoded_used, audio_in->buffer,
               (size_t)audio_in->used * sizeof(int16_t));
        movie_encoded_used += audio_in->used;
    }
    movie_encode_calls++;
    return 0;
}

static void test_movie_close(void)
{
    movie_close_calls++;
}

static soundmovie_funcs_t test_movie_funcs = {
    test_movie_init,
    test_movie_encode,
    test_movie_close
};

/* Recording device used by the stop flush: counts calls and forwards to the
 * real soundmovie_write() so the encoder buffer state is exercised. */
static int rec_write_calls;
static int play_write_calls;

static int test_rec_write(int16_t *pbuf, size_t nr)
{
    rec_write_calls++;
    return soundmovie_write(pbuf, nr);
}

static int test_play_write(int16_t *pbuf, size_t nr)
{
    (void)pbuf; (void)nr;
    play_write_calls++;
    return 0;
}

static const sound_device_t test_rec_device = {
    "soundmovie-test", NULL, test_rec_write, NULL, NULL, NULL, NULL, NULL, NULL,
    0, 2, false
};

static const sound_device_t test_play_device = {
    "playback-test", NULL, test_play_write, NULL, NULL, NULL, NULL, NULL, NULL,
    0, 2, false
};

static int16_t playback_buffer[16];

static void reset_state(void)
{
    memset(movie_buffer_storage, 0, sizeof(movie_buffer_storage));
    memset(movie_encoded, 0, sizeof(movie_encoded));
    memset(&movie_buffer, 0, sizeof(movie_buffer));
    memset(playback_buffer, 0, sizeof(playback_buffer));
    movie_encoded_used = 0;
    movie_encode_calls = 0;
    movie_close_calls = 0;
    rec_write_calls = 0;
    play_write_calls = 0;
    maincpu_clk = 0;
    soundmovie_stop();
    memset(&movie_stats, 0, sizeof(movie_stats));
}

static void setup_pending_audio(void)
{
    int speed = 48000;
    int fragsize = 128;
    int fragnr = 4;
    int channels = 1;
    int i;

    reset_state();
    for (i = 0; i < PLAYBACK_PENDING; i++) {
        playback_buffer[i] = (int16_t)(1 + i);
    }
    snddata.recdev = &test_rec_device;
    snddata.playdev = &test_play_device;
    snddata.sound_output_channels = 1;
    snddata.buffer = playback_buffer;
    snddata.bufsize = (int)(sizeof(playback_buffer) / sizeof(playback_buffer[0]));
    snddata.bufptr = PLAYBACK_PENDING;
    memset(snddata.lastsample, 0, sizeof(snddata.lastsample));
    snddata.lastsample[0] = 0x5A5A;

    CHECK(soundmovie_start(&test_movie_funcs) == 0);
    CHECK(soundmovie_init("", &speed, &fragsize, &fragnr, &channels) == 0);
    CHECK(movie_buffer.size == MOVIE_BUFFER_SAMPLES);
    CHECK(movie_buffer.used == 0);
}

static void check_flush_result(void)
{
    int i;

    /* Pending samples reached the movie encoder exactly once, in order. */
    CHECK(rec_write_calls == 1);
    CHECK(movie_encode_calls == 1);
    CHECK(movie_encoded_used == PLAYBACK_PENDING);
    for (i = 0; i < PLAYBACK_PENDING; i++) {
        CHECK(movie_encoded[i] == (int16_t)(1 + i));
    }
    CHECK(movie_buffer.used == 0);
    CHECK(movie_stats.samples_submitted == PLAYBACK_PENDING);
    CHECK(movie_stats.samples_encoded == PLAYBACK_PENDING);

    /* Unrelated playback state is untouched: pending samples remain in the
     * playback buffer for the next playback flush, last sample and playback
     * device are unchanged, and the playback device was never written. */
    CHECK(snddata.bufptr == PLAYBACK_PENDING);
    for (i = 0; i < PLAYBACK_PENDING; i++) {
        CHECK(snddata.buffer[i] == (int16_t)(1 + i));
    }
    CHECK(snddata.lastsample[0] == 0x5A5A);
    CHECK(play_write_calls == 0);
    CHECK(snddata.playdev == &test_play_device);
    CHECK(snddata.recdev == &test_rec_device);

    /* A repeated flush at finalization must not encode the samples again. */
    soundmovie_flush();
    CHECK(movie_encode_calls == 1);
    CHECK(movie_encoded_used == PLAYBACK_PENDING);
}

/* VICE-thread stand-in: owns the mainlock and yields it periodically, like
 * the emulator thread's raster-line yields. */
static volatile int vice_stop;
static volatile int vice_flush_done;
static int vice_thread_mode;   /* 0: yield loop; 1: flush then exit */

static void *vice_thread_main(void *arg)
{
    (void)arg;
    mainlock_set_vice_thread();
    if (vice_thread_mode == 1) {
        CHECK(mainlock_is_vice_thread());
        CHECK(mainlock_is_locked());
        sound_recording_flush_pending();
        vice_flush_done = 1;
    } else {
        while (!vice_stop) {
            mainlock_yield_begin();
            tick_sleep(1000);
            mainlock_yield_end();
        }
    }
    mainlock_initiate_shutdown();
    return NULL;
}

/* A different UI/MCP thread probing ownership while the first UI thread
 * holds the mainlock. */
static volatile int owner_probe_checked;
static volatile int owner_probe_saw_unlocked;
static volatile int owner_probe_acquired;

static void *owner_probe_thread(void *arg)
{
    (void)arg;

    /* Not the owner: the shared depth belongs to the holding thread. */
    owner_probe_saw_unlocked = !mainlock_is_locked();
    owner_probe_checked = 1;
    mainlock_obtain();          /* must wait for the current owner */
    CHECK(mainlock_is_locked());
    owner_probe_acquired = 1;
    mainlock_release();
    return NULL;
}

static void test_ui_thread_stop_flush_with_pending_audio(void)
{
    pthread_t thread, probe;
    int i;

    setup_pending_audio();
    vice_thread_mode = 0;
    vice_stop = 0;
    vice_flush_done = 0;
    CHECK(pthread_create(&thread, NULL, vice_thread_main, NULL) == 0);

    /* Before obtaining the mainlock the UI thread does not own it. */
    CHECK(!mainlock_is_locked());

    /* GTK UI stop context: the UI thread holds the mainlock obtained through
     * mainlock_obtain() and the VICE thread has yielded to it.  With the old
     * mainlock_yield_begin() call in the flush this asserts (NDEBUG is not
     * defined in this test build). */
    mainlock_obtain();
    CHECK(!mainlock_is_vice_thread());
    CHECK(mainlock_is_locked());
    sound_recording_flush_pending();
    check_flush_result();

    /* Ownership contract: another thread must not observe the mainlock as
     * held by itself while the UI owner has it, and its mainlock_obtain()
     * must wait until the owner releases. */
    owner_probe_checked = 0;
    owner_probe_saw_unlocked = 0;
    owner_probe_acquired = 0;
    CHECK(pthread_create(&probe, NULL, owner_probe_thread, NULL) == 0);
    for (i = 0; i < 5000 && !owner_probe_checked; i++) {
        tick_sleep(1000);
    }
    CHECK(owner_probe_checked == 1);
    CHECK(owner_probe_saw_unlocked == 1);
    CHECK(owner_probe_acquired == 0);
    mainlock_release();
    CHECK(pthread_join(probe, NULL) == 0);
    CHECK(owner_probe_acquired == 1);
    CHECK(!mainlock_is_locked());

    vice_stop = 1;
    CHECK(pthread_join(thread, NULL) == 0);
}

static void test_vice_thread_stop_flush_with_pending_audio(void)
{
    pthread_t thread;

    setup_pending_audio();
    vice_thread_mode = 1;
    vice_flush_done = 0;
    CHECK(pthread_create(&thread, NULL, vice_thread_main, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(vice_flush_done == 1);
    check_flush_result();
}

int main(void)
{
    mainlock_init();
    printf("=== Recording Stop Flush Thread-Context Tests ===\n");
    test_ui_thread_stop_flush_with_pending_audio();
    test_vice_thread_stop_flush_with_pending_audio();
    printf("Checks: %d, Failures: %d\n", test_checks, test_failures);
    if (test_failures != 0) {
        printf("FAILURE\n");
        return 1;
    }
    printf("SUCCESS\n");
    return 0;
}
