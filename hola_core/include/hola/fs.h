/*
 * fs.h — Whole-file reading helpers shared by core and plugins.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_FS_H
#define HOLA_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read a regular file into a malloc'd, NUL-terminated buffer.
   max_bytes == 0 means no cap; otherwise a file larger than max_bytes
   yields NULL. Non-regular files (directories, FIFOs) yield NULL.
   An empty file yields "" (not NULL). If len_out is non-NULL it receives
   the number of bytes read (the NUL is not counted). Caller frees. */
char *hola_read_file(const char *path, size_t max_bytes, size_t *len_out);

/* Like hola_read_file(), but a file larger than max_bytes is cut to its
   first max_bytes bytes instead of rejected. max_bytes must be non-zero. */
char *hola_read_file_prefix(const char *path, size_t max_bytes, size_t *len_out);

/* Creates path and any missing parents, each with the given mode (the umask
   still applies). Trailing slashes are ignored and paths of any length are
   accepted. Returns 0 when path is a directory afterwards, including when it
   already existed. Returns -1 with errno set on failure (for example EEXIST
   or ENOTDIR when a component is a non-directory). NULL or "" give -1 with
   errno EINVAL. */
int hola_fs_mkdir_p(const char *path, mode_t mode);

/* stat()-based checks that follow symlinks. NULL gives false. */
bool hola_fs_is_file(const char *path);
bool hola_fs_is_dir(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_FS_H */
