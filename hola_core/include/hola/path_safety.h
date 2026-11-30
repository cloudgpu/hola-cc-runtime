/*
 * path_safety.h — Project-root confinement and safe file path helpers.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_PATH_SAFETY_H
#define HOLA_PATH_SAFETY_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Find project root by walking up from start_path looking for .git, .hola, or AGENTS.md.
   Returns 0 and writes absolute path to out on success, -1 on failure. */
int hola_path_find_project_root(const char *start_path, char *out, size_t out_size);

/* Normalize a path (collapse . and .., but does NOT resolve symlinks).
   Returns 0 on success, -1 on failure. */
int hola_path_normalize(const char *path, char *out, size_t out_size);

/* Check that normalized path is inside root. */
bool hola_path_within_root(const char *path, const char *root);

/* Check whether a file looks binary by reading first bytes for NUL. */
bool hola_path_is_binary(const char *path);

/* Combined safety check. Returns true if path is acceptable.
   err is filled with a message if false. */
bool hola_path_is_safe(const char *path, const char *root,
                       char *err, size_t err_size);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PATH_SAFETY_H */
