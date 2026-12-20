/*
 * test_zmbv_avi.c - Regression tests for the ZMBV AVI container writer
 *
 * Covers:
 * - zmbv_avi_stop() reports success instead of always returning -1
 * - audio stream size accumulates every chunk instead of keeping only the last
 * - writes that would exceed the 32-bit RIFF/index limit fail instead of
 *   silently wrapping and corrupting the container
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../lib/libzmbv/zmbv_avi.h"

static int checks;
static int failures;

#define CHECK(condition) do { \
    checks++; \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        failures++; \
    } \
} while (0)

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(void)
{
    const char *path = "./vice_mcp_zmbv_avi_test.avi";
    unsigned char video[64];
    int16_t audio[200];
    unsigned char file[4096];
    FILE *f;
    size_t size;
    int i;
    uint32_t pos;
    int found_audio = 0;
    int stop_rc;

    memset(video, 0x5A, sizeof(video));
    video[0] = 0x01;
    for (i = 0; i < 200; i++) {
        audio[i] = (int16_t)i;
    }

    remove(path);
    zmbv_avi_t avi = zmbv_avi_start(path, 64, 64, 50.0, 48000, 1);
    CHECK(avi != NULL);
    CHECK(zmbv_avi_write_chunk_video(avi, video, sizeof(video)) == 0);
    CHECK(zmbv_avi_write_chunk_audio(avi, audio, 400) == 0);
    CHECK(zmbv_avi_write_chunk_audio(avi, audio, 400) == 0);
    CHECK(zmbv_avi_frames(avi) == 1);
    CHECK(zmbv_avi_audio_bytes(avi) == 800);
    CHECK(zmbv_avi_size(avi) > 500);
    stop_rc = zmbv_avi_stop(avi);
    CHECK(stop_rc == 0);

    f = fopen(path, "rb");
    CHECK(f != NULL);
    size = f ? fread(file, 1, sizeof(file), f) : 0;
    if (f) {
        fclose(f);
    }
    CHECK(size > 64);
    CHECK(size >= 12 && memcmp(file, "RIFF", 4) == 0 && memcmp(file + 8, "AVI ", 4) == 0);
    CHECK(le32(file + 4) == (uint32_t)(size - 8));
    for (pos = 12; pos + 12 < size; pos++) {
        if (memcmp(file + pos, "strh", 4) == 0 &&
            pos + 8 + 56 <= size &&
            memcmp(file + pos + 8, "auds", 4) == 0) {
            /* strh payload: +0 fccType, +4 handler, +8 flags, +12 priority/
             * language, +16 initialframes, +20 scale, +24 rate, +28 start,
             * +32 length.  Length is in units of Scale=4 bytes. */
            uint32_t length = le32(file + pos + 8 + 32);
            CHECK(length == 200);
            found_audio = 1;
        }
    }
    CHECK(found_audio);

    /* A single chunk whose size would exceed the RIFF limit must be refused
     * before any bytes are written or wrapped. */
    remove(path);
    avi = zmbv_avi_start(path, 64, 64, 50.0, 48000, 1);
    CHECK(avi != NULL);
    {
        uint64_t before = zmbv_avi_size(avi);
        int rc = zmbv_avi_write_chunk(avi, "00dc", 0xFFF00000u, video, 0);
        CHECK(rc < 0);
        CHECK(zmbv_avi_size(avi) == before);
        CHECK(zmbv_avi_size_limit_reached(avi) == 1);
        CHECK(zmbv_avi_file_error(avi) == 0);
        CHECK(zmbv_avi_write_chunk_video(avi, video, sizeof(video)) < 0);
    }
    CHECK(zmbv_avi_stop(avi) == 0);
    {
        FILE *prefix = fopen(path, "rb");
        size_t prefix_size = prefix ? fread(file, 1, sizeof(file), prefix) : 0;
        if (prefix) {
            fclose(prefix);
        }
        CHECK(prefix_size > 64);
        /* Header/index are finalized for the valid prefix (zero frames for
         * this bounds-only refusal), and the RIFF size matches the file. */
        CHECK(prefix_size >= 12 && memcmp(file, "RIFF", 4) == 0 &&
              memcmp(file + 8, "AVI ", 4) == 0);
        CHECK(le32(file + 4) == (uint32_t)(prefix_size - 8));
        CHECK(prefix_size >= 52 && le32(file + 48) == 0);
    }
    remove(path);

    /* A bounds refusal after valid frames still finalizes the valid prefix and
     * reports the limit separately from a real file error. */
    avi = zmbv_avi_start(path, 64, 64, 50.0, 48000, 1);
    CHECK(avi != NULL);
    CHECK(zmbv_avi_write_chunk_video(avi, video, sizeof(video)) == 0);
    {
        uint64_t before = zmbv_avi_size(avi);
        CHECK(zmbv_avi_write_chunk(avi, "01wb", 0xFFF00000u, audio, 0) < 0);
        CHECK(zmbv_avi_size(avi) == before);
        CHECK(zmbv_avi_size_limit_reached(avi) == 1);
        CHECK(zmbv_avi_file_error(avi) == 0);
        CHECK(zmbv_avi_frames(avi) == 1);
    }
    CHECK(zmbv_avi_stop(avi) == 0);
    {
        FILE *prefix = fopen(path, "rb");
        size_t prefix_size = prefix ? fread(file, 1, sizeof(file), prefix) : 0;
        int saw_index = 0;
        if (prefix) {
            fclose(prefix);
        }
        CHECK(prefix_size > 64);
        CHECK(memcmp(file, "RIFF", 4) == 0 && memcmp(file + 8, "AVI ", 4) == 0);
        CHECK(le32(file + 4) == (uint32_t)(prefix_size - 8));
        CHECK(le32(file + 48) == 1);
        for (i = 0; i + 12 < (int)prefix_size; i++) {
            if (memcmp(file + i, "idx1", 4) == 0) {
                saw_index = 1;
            }
        }
        CHECK(saw_index);
        CHECK(prefix_size > 64 + sizeof(video));
    }
    remove(path);

    /* Without overwrite permission an existing destination is refused and is
     * never truncated or modified. */
    {
        FILE *existing = fopen(path, "wb");
        CHECK(existing != NULL);
        if (existing) {
            fputs("KEEP-ME", existing);
            fclose(existing);
        }
        avi = zmbv_avi_start(path, 64, 64, 50.0, 48000, 0);
        CHECK(avi == NULL);
        f = fopen(path, "rb");
        CHECK(f != NULL);
        size = f ? fread(file, 1, sizeof(file), f) : 0;
        if (f) {
            fclose(f);
        }
        CHECK(size == 7 && memcmp(file, "KEEP-ME", 7) == 0);

        avi = zmbv_avi_start(path, 64, 64, 50.0, 48000, 1);
        CHECK(avi != NULL);
        CHECK(zmbv_avi_stop(avi) == 0);
        f = fopen(path, "rb");
        size = f ? fread(file, 1, sizeof(file), f) : 0;
        if (f) {
            fclose(f);
        }
        CHECK(size > 64 && memcmp(file, "RIFF", 4) == 0);
    }
    remove(path);

    printf("Checks: %d, Failures: %d\n", checks, failures);
    return failures ? 1 : 0;
}
