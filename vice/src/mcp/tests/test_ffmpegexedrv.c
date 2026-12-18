/*
 * test_ffmpegexedrv.c - Regression tests for the FFMPEG executable movie driver
 *
 * Covers the review findings on the FFmpeg executable backend:
 * - the ffmpeg version probe must not block on an unread stdout/stderr pipe
 * - recording must write a unique temporary output and replace the requested
 *   destination only after successful encoder finalization
 * - a failed startup or finalization must leave a pre-existing destination
 *   file untouched
 */

#include "vice.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef WINDOWS_COMPILE
#include <direct.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../../gfxoutputdrv/ffmpegexedrv.c"

/* -------------------------------------------------------------------------
 * Minimal VICE stubs
 * ------------------------------------------------------------------------- */

void *lib_malloc(size_t size)
{
    return malloc(size);
}

void *lib_realloc(void *ptr, size_t size)
{
    return realloc(ptr, size);
}

void lib_free(void *ptr)
{
    free(ptr);
}

char *lib_strdup(const char *str)
{
    size_t len;
    char *copy;
    if (str == NULL) {
        return NULL;
    }
    len = strlen(str) + 1;
    copy = malloc(len);
    if (copy != NULL) {
        memcpy(copy, str, len);
    }
    return copy;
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

int log_debug(log_t log, const char *format, ...)
{
    (void)log;
    (void)format;
    return 0;
}

int log_verbose(log_t log, const char *format, ...)
{
    (void)log;
    (void)format;
    return 0;
}

int resources_register_int(const resource_int_t *r)
{
    (void)r;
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

int gfxoutput_register(gfxoutputdrv_t *drv)
{
    (void)drv;
    return 0;
}

void ui_error(const char *format, ...)
{
    (void)format;
}

long machine_get_cycles_per_frame(void)
{
    return 19656;
}

long machine_get_cycles_per_second(void)
{
    return 985248;
}

int screenshot_is_recording(void)
{
    return 0;
}

void screenshot_stop_recording(void)
{
}

int soundmovie_start(soundmovie_funcs_t *funcs)
{
    (void)funcs;
    return 0;
}

int soundmovie_stop(void)
{
    return 0;
}

void archdep_sleep(unsigned int seconds)
{
    (void)seconds;
}

void archdep_usleep(uint64_t usec)
{
    (void)usec;
}

void archdep_vice_exit(int code)
{
    exit(code);
}

int archdep_stat(const char *filename, size_t *len, unsigned int *isdir)
{
    FILE *f = fopen(filename, "rb");
    long size;

    if (f == NULL) {
        if (len != NULL) {
            *len = (size_t)-1;
        }
        if (isdir != NULL) {
            *isdir = 0;
        }
        return -1;
    }
    if (fseek(f, 0, SEEK_END) == 0) {
        size = ftell(f);
    } else {
        size = -1;
    }
    fclose(f);
    if (size < 0) {
        return -1;
    }
    if (len != NULL) {
        *len = (size_t)size;
    }
    if (isdir != NULL) {
        *isdir = 0;
    }
    return 0;
}

vice_network_socket_address_t *vice_network_address_generate(const char *address,
                                                             unsigned short port)
{
    (void)address;
    (void)port;
    return (vice_network_socket_address_t *)1;
}

vice_network_socket_t *vice_network_client(const vice_network_socket_address_t *server_address)
{
    (void)server_address;
    return NULL;
}

int vice_network_socket_close(vice_network_socket_t *sockfd)
{
    (void)sockfd;
    return 0;
}

ssize_t vice_network_send(vice_network_socket_t *sockfd, const void *buffer,
                          size_t buffer_length, int flags)
{
    (void)sockfd;
    (void)buffer;
    (void)flags;
    return (ssize_t)buffer_length;
}

/* -------------------------------------------------------------------------
 * Test helpers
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

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return 0;
    }
    fputs(text, f);
    fclose(f);
    return 1;
}

static int file_text_equals(const char *path, const char *expected)
{
    char buffer[256];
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

static int file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return 0;
    }
    fclose(f);
    return 1;
}

static void reset_driver_state(void)
{
    if (outfilename != NULL) {
        lib_free(outfilename);
        outfilename = NULL;
    }
    if (tempfilename != NULL) {
        lib_free(tempfilename);
        tempfilename = NULL;
    }
    tempfilename_sequence = 0;
    if (ffmpeg_video_socket != NULL) {
        vice_network_socket_close(ffmpeg_video_socket);
        ffmpeg_video_socket = NULL;
    }
    if (ffmpeg_audio_socket != NULL) {
        vice_network_socket_close(ffmpeg_audio_socket);
        ffmpeg_audio_socket = NULL;
    }
    ffmpeg_stdin = -1;
    ffmpeg_stdout = -1;
    ffmpeg_pid = 0;
    file_init_done = 0;
}

/* -------------------------------------------------------------------------
 * Tests
 * ------------------------------------------------------------------------- */

static void test_temp_name_is_unique_and_discard_preserves_destination(void)
{
    const char *destination = "./vice_ffmpeg_existing_destination.mkv";
    char *part1;
    char *part2;

    reset_driver_state();
    remove(destination);
    CHECK(write_text(destination, "KNOWN-DESTINATION-DATA"));

    outfilename = lib_strdup(destination);
    tempfilename = make_temp_output_filename(outfilename);
    CHECK(outfilename != NULL);
    CHECK(tempfilename != NULL);
    CHECK(strcmp(tempfilename, destination) != 0);
    part1 = lib_strdup(tempfilename);
    CHECK(part1 != NULL);
    CHECK(write_text(tempfilename, "PARTIAL"));

    /* Startup failure cleanup removes only this attempt's temporary file. */
    discard_temp_output();
    CHECK(!file_exists(part1));
    CHECK(file_text_equals(destination, "KNOWN-DESTINATION-DATA"));

    lib_free(tempfilename);
    tempfilename = make_temp_output_filename(outfilename);
    part2 = lib_strdup(tempfilename);
    CHECK(part2 != NULL);
    CHECK(strcmp(part2, part1) != 0);
    lib_free(part1);

    lib_free(tempfilename);
    tempfilename = NULL;
    lib_free(outfilename);
    outfilename = NULL;
    remove(part2);
    lib_free((void *)part2);
    remove(destination);
}

static void test_finalization_replaces_destination_only_when_temp_is_valid(void)
{
    const char *destination = "./vice_ffmpeg_final_destination.mkv";
    const char *part;

    reset_driver_state();
    remove(destination);
    CHECK(write_text(destination, "OLD-RECORDING"));

    /* A successful finalization validates the temp file, then replaces the
       destination. */
    outfilename = lib_strdup(destination);
    tempfilename = make_temp_output_filename(outfilename);
    part = lib_strdup(tempfilename);
    CHECK(part != NULL);
    CHECK(write_text(tempfilename, "FINAL-RECORDING"));
    file_init_done = 1;
    ffmpeg_pid = 0;
    CHECK(ffmpegexedrv_close(NULL) == 0);
    CHECK(file_text_equals(destination, "FINAL-RECORDING"));
    CHECK(!file_exists(part));
    lib_free((void *)part);
    CHECK(outfilename == NULL);
    CHECK(tempfilename == NULL);

    /* A missing or empty temp file fails finalization and leaves the
       pre-existing destination untouched. */
    outfilename = lib_strdup(destination);
    tempfilename = make_temp_output_filename(outfilename);
    part = lib_strdup(tempfilename);
    file_init_done = 1;
    ffmpeg_pid = 0;
    CHECK(ffmpegexedrv_close(NULL) == -1);
    CHECK(file_text_equals(destination, "FINAL-RECORDING"));
    lib_free((void *)part);

    remove(destination);
}

static int set_fake_ffmpeg_path(const char *dir, char **saved_path)
{
    const char *old = getenv("PATH");
    char *new_path;
    size_t size;
    char cwd[1024];

#ifdef WINDOWS_COMPILE
    if (_getcwd(cwd, sizeof(cwd)) == NULL) {
        return 0;
    }
#else
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        return 0;
    }
#endif
    size = strlen(cwd) + strlen(dir) + (old != NULL ? strlen(old) : 0) + 8;
    new_path = malloc(size);
    if (new_path == NULL) {
        return 0;
    }
#ifdef WINDOWS_COMPILE
    snprintf(new_path, size, "%s\\%s;%s", cwd, dir, old != NULL ? old : "");
    *saved_path = old != NULL ? lib_strdup(old) : NULL;
    _putenv_s("PATH", new_path);
#else
    snprintf(new_path, size, "%s/%s:%s", cwd, dir, old != NULL ? old : "");
    *saved_path = old != NULL ? lib_strdup(old) : NULL;
    setenv("PATH", new_path, 1);
#endif
    free(new_path);
    return 1;
}

static void restore_path(char *saved_path)
{
#ifdef WINDOWS_COMPILE
    _putenv_s("PATH", saved_path != NULL ? saved_path : "");
#else
    if (saved_path != NULL) {
        setenv("PATH", saved_path, 1);
    }
#endif
    lib_free(saved_path);
}

static void test_version_probe_handles_large_output(void)
{
    const char *dir = "./vice_ffmpeg_fake_bin";
    char *saved_path = NULL;
    FILE *f;

#ifdef WINDOWS_COMPILE
    _mkdir(dir);
    f = fopen("./vice_ffmpeg_fake_bin/ffmpeg.cmd", "wb");
    if (f != NULL) {
        fputs("@echo off\r\n"
              "if \"%~1\"==\"-version\" (\r\n"
              "  for /L %%i in (1,1,500) do @echo xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\r\n"
              "  exit /b 0\r\n"
              ")\r\n"
              "exit /b 1\r\n", f);
        fclose(f);
    }
#else
    mkdir(dir, 0700);
    f = fopen("./vice_ffmpeg_fake_bin/ffmpeg", "wb");
    if (f != NULL) {
        fputs("#!/bin/sh\n"
              "if [ \"$1\" = \"-version\" ]; then\n"
              "  i=0\n"
              "  while [ $i -lt 2000 ]; do\n"
              "    echo \"ffmpeg configuration line padding padding padding padding padding padding\"\n"
              "    i=$((i + 1))\n"
              "  done\n"
              "  exit 0\n"
              "fi\n"
              "exit 1\n", f);
        fclose(f);
    }
    chmod("./vice_ffmpeg_fake_bin/ffmpeg", 0755);
#endif
    if (set_fake_ffmpeg_path(dir, &saved_path)) {
        CHECK(test_ffmpeg_executable() == 0);
        restore_path(saved_path);
    } else {
        CHECK(0);
    }
#ifdef WINDOWS_COMPILE
    remove("./vice_ffmpeg_fake_bin/ffmpeg.cmd");
    _rmdir(dir);
#else
    remove("./vice_ffmpeg_fake_bin/ffmpeg");
    rmdir(dir);
#endif
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== FFmpeg Executable Driver Tests ===\n");
    test_temp_name_is_unique_and_discard_preserves_destination();
    test_finalization_replaces_destination_only_when_temp_is_valid();
    test_version_probe_handles_large_output();

    printf("Checks: %d, Failures: %d\n", test_checks, test_failures);
    if (test_failures != 0) {
        printf("FAILURE\n");
        return 1;
    }
    printf("SUCCESS\n");
    return 0;
}
