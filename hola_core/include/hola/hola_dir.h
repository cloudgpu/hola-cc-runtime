/*
 * hola_dir.h — Project workspace detection and .hola/ directory management.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_HOLA_DIR_H
#define HOLA_HOLA_DIR_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return the current user's home directory: $HOME if set (Linux/macOS/
   FreeBSD/Termux/MSYS2 shells), else %USERPROFILE% (plain Windows, where
   HOME is generally unset). Returns NULL if neither is set. Do not free
   the result — it points at the process environment. Use this instead of
   a raw getenv("HOME") anywhere ~/.hola or similar paths are built, so
   they resolve on Windows too. */
const char *hola_home_dir(void);

/* Find project root by walking up from start_dir looking for .hola/, .git/ or AGENTS.md.
   If start_dir is NULL the current working directory is used.
   Returns an allocated absolute path or NULL. */
char *hola_dir_find_project_root(const char *start_dir);

/* True for shared scratch directories (/tmp, /var/tmp, /dev/shm and their
 * macOS /private forms). A stray .hola there from some earlier run must not
 * make every new directory under it a "project" that inherits its plans. */
bool hola_dir_is_scratch(const char *path);

/* Ensure .hola/ and standard subdirectories exist under root.
   Returns 0 on success, -1 on failure. */
int hola_dir_ensure(const char *root);

/* Return paths relative to the project root. Only valid after hola_dir_ensure(). */
const char *hola_dir_get_snapshots_path(void);
const char *hola_dir_get_tasks_path(void);
const char *hola_dir_get_config_path(void);
const char *hola_dir_get_project_md_path(void);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HOLA_DIR_H */
