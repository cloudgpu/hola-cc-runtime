/*
 * strbuf.h — Growable string builder shared by core and apps.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_STRBUF_H
#define HOLA_STRBUF_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Growable NUL-terminated buffer. Zero-initialise, or call hola_sb_init().
   Once an allocation fails, failed is set and every later add is a no-op
   that returns -1, so callers may check only the final result. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool failed;
} hola_sb_t;

/* Sets sb to empty. No allocation is made until the first add. */
void hola_sb_init(hola_sb_t *sb);

/* Appends a NUL-terminated string. NULL is treated as "" (no-op, returns 0).
   Returns 0 on success, -1 on allocation failure. */
int hola_sb_add(hola_sb_t *sb, const char *s);

/* Appends the first n bytes of s (s may contain NULs only if n says so).
   Returns 0 on success, -1 on allocation failure. */
int hola_sb_addn(hola_sb_t *sb, const char *s, size_t n);

/* Appends printf-style formatted text. Returns 0 on success, -1 on
   allocation failure or formatting error. */
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
int hola_sb_addf(hola_sb_t *sb, const char *fmt, ...);

/* Returns the accumulated text (never NULL when not failed; "" if empty) and
   resets sb to empty, so the caller owns the result and frees it with free().
   Returns NULL if the buffer failed at any point; the buffer is still reset. */
char *hola_sb_take(hola_sb_t *sb);

/* Frees the storage and resets sb to empty. Safe on an already-taken buffer. */
void hola_sb_free(hola_sb_t *sb);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_STRBUF_H */
