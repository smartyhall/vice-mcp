/*
 * test_soundmovie.c - Regression tests for the movie audio buffer
 *
 * soundmovie_write() encodes only full buffers.  At recording stop the
 * remaining partial buffer must be encoded with soundmovie_flush() instead of
 * being dropped, so short recordings and rotated trailing segments keep every
 * generated audio sample.
 */

#include "vice.h"

#include <stdio.h>
#include <string.h>

#include "maincpu.h"
#include "resources.h"
#include "sound.h"

/* Include the implementation directly so the test can drive init/write/flush
 * without a full sound device layer. */
#include "../../arch/shared/sounddrv/soundmovie.c"

CLOCK maincpu_clk = 0;

static int test_sound_enabled;
static int test_record_device_set;

int resources_set_string(const char *name, const char *value)
{
    if (name != NULL && strcmp(name, "SoundRecordDeviceName") == 0) {
        test_record_device_set = (value != NULL && value[0] != '\0') ? 1 : 0;
    }
    return 0;
}

int resources_set_int(const char *name, int value)
{
    if (name != NULL && strcmp(name, "Sound") == 0) {
        test_sound_enabled = value;
    }
    return 0;
}

int sound_register_device(const sound_device_t *pdevice)
{
    (void)pdevice;
    return 0;
}

static int test_checks;
static int test_failures;

#define CHECK(condition) do { \
    test_checks++; \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        test_failures++; \
    } \
} while (0)

#define TEST_BUFFER_SAMPLES 4
static int16_t test_buffer_storage[TEST_BUFFER_SAMPLES];
static soundmovie_buffer_t test_buffer;
static int16_t encoded[256];
static int encoded_used;
static int encode_calls;

static int fake_init(int speed, int channels, soundmovie_buffer_t **audio_in)
{
    (void)speed;
    (void)channels;
    *audio_in = &test_buffer;
    test_buffer.buffer = test_buffer_storage;
    test_buffer.size = TEST_BUFFER_SAMPLES;
    test_buffer.used = 0;
    return 0;
}

static int fake_encode(soundmovie_buffer_t *audio_in)
{
    if (encoded_used + audio_in->used <= (int)(sizeof(encoded) / sizeof(encoded[0]))) {
        memcpy(encoded + encoded_used, audio_in->buffer,
               (size_t)audio_in->used * sizeof(int16_t));
        encoded_used += audio_in->used;
    }
    encode_calls++;
    return 0;
}

static void fake_close(void)
{
}

static soundmovie_funcs_t test_funcs = {
    fake_init,
    fake_encode,
    fake_close
};

static void reset_state(void)
{
    memset(test_buffer_storage, 0, sizeof(test_buffer_storage));
    memset(encoded, 0, sizeof(encoded));
    memset(&test_buffer, 0, sizeof(test_buffer));
    encoded_used = 0;
    encode_calls = 0;
    test_sound_enabled = 0;
    test_record_device_set = 0;
    maincpu_clk = 0;
    memset(&movie_stats, 0, sizeof(movie_stats));
    soundmovie_stop();
    memset(&movie_stats, 0, sizeof(movie_stats));
}

static void test_flush_encodes_partial_buffer_once(void)
{
    int speed = 48000;
    int fragsize = 128;
    int fragnr = 4;
    int channels = 1;
    soundmovie_buffer_t *buffer = NULL;
    int16_t samples[2] = { 11, 22 };

    reset_state();
    CHECK(soundmovie_start(&test_funcs) == 0);
    CHECK(test_record_device_set == 1);
    CHECK(test_sound_enabled == 1);
    CHECK(soundmovie_init("", &speed, &fragsize, &fragnr, &channels) == 0);
    CHECK(buffer == NULL);
    buffer = &test_buffer;
    CHECK(buffer->size == TEST_BUFFER_SAMPLES);

    CHECK(soundmovie_write(samples, 2) == 0);
    CHECK(encode_calls == 0);
    CHECK(buffer->used == 2);
    CHECK(encoded_used == 0);

    soundmovie_flush();
    CHECK(encode_calls == 1);
    CHECK(encoded_used == 2);
    CHECK(encoded[0] == 11);
    CHECK(encoded[1] == 22);
    CHECK(buffer->used == 0);
    CHECK(movie_stats.samples_encoded == 2);
    CHECK(movie_stats.encode_calls == 1);

    /* A second flush must not repeat the encoded samples. */
    soundmovie_flush();
    CHECK(encode_calls == 1);
    CHECK(encoded_used == 2);
    CHECK(buffer->used == 0);
}

static void test_flush_keeps_samples_after_full_chunks(void)
{
    int speed = 48000;
    int fragsize = 128;
    int fragnr = 4;
    int channels = 1;
    soundmovie_buffer_t *buffer = NULL;
    int16_t samples[6] = { 1, 2, 3, 4, 5, 6 };
    int i;

    reset_state();
    CHECK(soundmovie_start(&test_funcs) == 0);
    CHECK(soundmovie_init("", &speed, &fragsize, &fragnr, &channels) == 0);
    buffer = &test_buffer;

    /* Six samples into a four-sample buffer: one full encode (1..4), then a
     * partial buffer holding 5 and 6. */
    CHECK(soundmovie_write(samples, 6) == 0);
    CHECK(encode_calls == 1);
    CHECK(encoded_used == 4);
    CHECK(buffer->used == 2);

    soundmovie_flush();
    CHECK(encode_calls == 2);
    CHECK(encoded_used == 6);
    for (i = 0; i < 6; i++) {
        CHECK(encoded[i] == i + 1);
    }
    CHECK(movie_stats.samples_encoded == 6);
    CHECK(movie_stats.encode_calls == 2);
    CHECK(buffer->used == 0);

    /* An empty buffer flush is a no-op. */
    soundmovie_flush();
    CHECK(encode_calls == 2);
    CHECK(encoded_used == 6);
    soundmovie_stop();
    CHECK(test_record_device_set == 0);
}

static void test_flush_before_init_is_safe(void)
{
    reset_state();
    soundmovie_flush();
    CHECK(encode_calls == 0);
    CHECK(encoded_used == 0);
}

/* A rotated segment flushes its partial encoder buffer before the AVI is
 * closed; the next segment receives later samples and finalization flushes
 * the remaining tail.  Every sample must be encoded exactly once, in order,
 * and a repeated flush at finalization must not duplicate anything. */
static void test_rotation_and_finalization_flush_samples_once(void)
{
    int speed = 48000;
    int fragsize = 128;
    int fragnr = 4;
    int channels = 1;
    soundmovie_buffer_t *buffer = NULL;
    int16_t first[3] = { 10, 11, 12 };
    int16_t second[2] = { 20, 21 };

    reset_state();
    CHECK(soundmovie_start(&test_funcs) == 0);
    CHECK(soundmovie_init("", &speed, &fragsize, &fragnr, &channels) == 0);
    buffer = &test_buffer;

    /* Partial buffer at segment rotation. */
    CHECK(soundmovie_write(first, 3) == 0);
    CHECK(encode_calls == 0);
    soundmovie_flush();
    CHECK(encode_calls == 1);
    CHECK(encoded_used == 3);
    CHECK(buffer->used == 0);

    /* New segment collects the next partial buffer up to stop. */
    CHECK(soundmovie_write(second, 2) == 0);
    CHECK(encode_calls == 1);
    CHECK(buffer->used == 2);
    soundmovie_flush();
    CHECK(encode_calls == 2);
    CHECK(encoded_used == 5);
    CHECK(encoded[0] == 10);
    CHECK(encoded[1] == 11);
    CHECK(encoded[2] == 12);
    CHECK(encoded[3] == 20);
    CHECK(encoded[4] == 21);
    CHECK(movie_stats.samples_encoded == 5);
    CHECK(buffer->used == 0);

    /* Any repeated finalization flush is a no-op: no duplicated samples. */
    soundmovie_flush();
    CHECK(encode_calls == 2);
    CHECK(encoded_used == 5);
    CHECK(movie_stats.samples_encoded == 5);
}


int main(void)
{
    printf("=== Soundmovie Audio Buffer Tests ===\n");
    test_flush_encodes_partial_buffer_once();
    test_flush_keeps_samples_after_full_chunks();
    test_flush_before_init_is_safe();
    test_rotation_and_finalization_flush_samples_once();
    printf("Checks: %d, Failures: %d\n", test_checks, test_failures);
    if (test_failures != 0) {
        printf("FAILURE\n");
        return 1;
    }
    printf("SUCCESS\n");
    return 0;
}
