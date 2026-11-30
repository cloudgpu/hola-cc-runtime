/*
 * str.h — Small string and string-array helpers shared by core and plugins.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_STR_H
#define HOLA_STR_H

#ifdef __cplusplus
extern "C" {
#endif

/* Deep copy of a NULL-terminated string array. NULL in gives NULL out; an
   empty array gives a one-element array holding only NULL. Returns NULL on
   allocation failure. Caller frees with hola_str_array_free(). */
char **hola_str_array_dup(const char *const *src);

/* Frees a NULL-terminated array made by hola_str_array_dup() (or any array
   of malloc'd strings). NULL is accepted. */
void hola_str_array_free(char **arr);

int hola_str_array_contains(const char *const *arr, const char *s);
int hola_str_array_add(char ***arr, const char *s);
void hola_str_array_remove(char **arr, const char *s);

/* Trims ' ', '\t', '\n' and '\r' from both ends of s in place. Returns the
   first non-space character inside s (which may be later in the buffer than
   s was) and NUL-terminates the trimmed text there. NULL in gives NULL. */
char *hola_str_trim(char *s);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_STR_H */
