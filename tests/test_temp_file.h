/* SPDX-License-Identifier: MIT */
#ifndef CADB_TEST_TEMP_FILE_H
#define CADB_TEST_TEMP_FILE_H

#include <assert.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

static inline unsigned long cadb_test_process_id(void)
{
#if defined(_WIN32)
    return (unsigned long)GetCurrentProcessId();
#else
    return (unsigned long)getpid();
#endif
}

static inline FILE *cadb_test_create_temp_file(char *path, size_t capacity,
                                        const char *prefix)
{
    static unsigned int counter = 0u;
    unsigned int attempt;

    for (attempt = 0u; attempt < 1000u; ++attempt) {
        FILE *file;
        int written = snprintf(path, capacity, "%s-%lu-%u.tmp", prefix,
                               cadb_test_process_id(), counter++);
        assert(written > 0 && (size_t)written < capacity);
        file = fopen(path, "wbx");
        if (file != NULL) {
            return file;
        }
    }
    assert(0 && "could not create a unique temporary file");
    return NULL;
}

static inline void cadb_test_make_temp_path(char *path, size_t capacity,
                                     const char *prefix)
{
    FILE *file = cadb_test_create_temp_file(path, capacity, prefix);

    assert(fclose(file) == 0);
    assert(remove(path) == 0);
}

static inline int cadb_test_file_exists(const char *path)
{
    FILE *file = fopen(path, "rb");

    if (file == NULL) {
        return 0;
    }
    assert(fclose(file) == 0);
    return 1;
}

#endif /* CADB_TEST_TEMP_FILE_H */
