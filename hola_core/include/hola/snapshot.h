/*
 * snapshot.h — Reversible file snapshots for agent edits.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_SNAPSHOT_H
#define HOLA_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hola_snapshot_options {
    const char *project_root;   /* root of the project; .hola/ created here */
    const char *task_id;        /* optional task id to associate */
    const char *action;         /* short action label, e.g. "search_replace" */
    const char *diff;           /* optional unified diff text */
    size_t max_file_bytes;      /* skip files larger than this; 0 = default 1MiB */
    bool skip_binary;           /* skip binary files; default true */
} hola_snapshot_options_t;

/* Take a snapshot of the given files. Returns allocated snapshot id or NULL. */
char *hola_snapshot_take(const hola_snapshot_options_t *opt,
                         const char *const *files,
                         size_t file_count);

/* Roll back a snapshot. Returns an allocated message or NULL on failure. */
char *hola_snapshot_rollback(const char *project_root, const char *snapshot_id);

/* List snapshots under .hola/snapshots/. Returns allocated text or NULL. */
char *hola_snapshot_list(const char *project_root);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_SNAPSHOT_H */
