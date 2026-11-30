/*
 * diff_patch.h — Simple unified-diff generation and application.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_DIFF_PATCH_H
#define HOLA_DIFF_PATCH_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Generate a unified diff of two text strings. Caller frees result. */
char *hola_diff_text(const char *old_text, const char *new_text,
                     const char *old_label, const char *new_label);

/* Apply a unified diff to old_text. Returns allocated new text, or NULL on failure.
   If out_failure_line is provided, it receives the patch line number where application failed. */
char *hola_patch_apply(const char *old_text, const char *diff_text,
                       size_t *out_failure_line);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_DIFF_PATCH_H */
