/*
 * file_editor.h — Safe, diff-aware file editing API used by tools.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_FILE_EDITOR_H
#define HOLA_FILE_EDITOR_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hola_file_editor_result {
    bool success;
    char *path;
    char *snapshot_id;
    char *diff;
    char *error;
    size_t bytes_written;
} hola_file_editor_result_t;

/* Read a file safely. If max_bytes is 0, an internal default is used. */
hola_file_editor_result_t *hola_file_editor_read(const char *path, size_t max_bytes);

/* Atomically write a file. A snapshot is taken first; a diff is returned. */
hola_file_editor_result_t *hola_file_editor_write(const char *path,
                                                  const char *content,
                                                  const char *task_id);

/* Replace the first exact occurrence of old_string with new_string. */
hola_file_editor_result_t *hola_file_editor_edit(const char *path,
                                                 const char *old_string,
                                                 const char *new_string,
                                                 const char *task_id);

/* Apply a unified diff patch to path. */
hola_file_editor_result_t *hola_file_editor_apply_patch(const char *path,
                                                        const char *patch_text,
                                                        const char *task_id);

void hola_file_editor_result_free(hola_file_editor_result_t *res);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_FILE_EDITOR_H */
