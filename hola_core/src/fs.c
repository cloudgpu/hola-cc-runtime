/*
 * fs.c — Whole-file reading helpers shared by core and plugins.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/fs.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static char *read_impl(const char *path, size_t max_bytes, bool truncate,
                       size_t *len_out) {
    if (len_out) *len_out = 0;
    if (!path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        fclose(f);
        return NULL;
    }

    size_t size = (size_t)st.st_size;
    if (max_bytes && size > max_bytes) {
        if (!truncate) {
            fclose(f);
            return NULL;
        }
        size = max_bytes;
    }

    char *buf = malloc(size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, size, f);
    fclose(f);
    buf[n] = '\0';
    if (len_out) *len_out = n;
    return buf;
}

char *hola_read_file(const char *path, size_t max_bytes, size_t *len_out) {
    return read_impl(path, max_bytes, false, len_out);
}

char *hola_read_file_prefix(const char *path, size_t max_bytes, size_t *len_out) {
    return read_impl(path, max_bytes, max_bytes != 0, len_out);
}

bool hola_fs_is_file(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool hola_fs_is_dir(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Makes one directory level. An existing directory counts as success. */
static int ensure_dir(const char *path, mode_t mode) {
    if (hola_fs_is_dir(path)) return 0;
    if (mkdir(path, mode) == 0) return 0;
    if (errno == EEXIST && hola_fs_is_dir(path)) return 0;
    return -1;
}

int hola_fs_mkdir_p(const char *path, mode_t mode) {
    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }
    size_t len = strlen(path);
    char stack[PATH_MAX];
    char *tmp = len < sizeof(stack) ? stack : malloc(len + 1);
    if (!tmp) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    int rc = 0;
    for (size_t i = 1; i < len && rc == 0; i++) {
        if (tmp[i] != '/') continue;
        tmp[i] = '\0';
        rc = ensure_dir(tmp, mode);
        tmp[i] = '/';
    }
    if (rc == 0) rc = ensure_dir(tmp, mode);

    int saved = errno;
    if (tmp != stack) free(tmp);
    errno = saved;
    return rc;
}
