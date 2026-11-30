/*
 * str.c — Small string and string-array helpers shared by core and plugins.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/str.h"
#include <stdlib.h>
#include <string.h>

char **hola_str_array_dup(const char *const *src) {
    if (!src) return NULL;
    size_t n = 0;
    while (src[n]) n++;
    char **out = calloc(n + 1, sizeof(char *));
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        out[i] = strdup(src[i]);
        if (!out[i]) {
            hola_str_array_free(out);
            return NULL;
        }
    }
    out[n] = NULL;
    return out;
}

void hola_str_array_free(char **arr) {
    if (!arr) return;
    for (size_t i = 0; arr[i]; i++) free(arr[i]);
    free(arr);
}

int hola_str_array_contains(const char *const *arr, const char *s) {
    if (!arr || !s) return 0;
    for (size_t i = 0; arr[i]; i++)
        if (strcmp(arr[i], s) == 0) return 1;
    return 0;
}

int hola_str_array_add(char ***arr, const char *s) {
    if (!arr || !s) return -1;
    if (hola_str_array_contains((const char *const *)*arr, s)) return 0;
    size_t n = 0;
    while (*arr && (*arr)[n]) n++;
    char *copy = strdup(s);
    if (!copy) return -1;
    char **grown = realloc(*arr, (n + 2) * sizeof(*grown));
    if (!grown) { free(copy); return -1; }
    grown[n] = copy;
    grown[n + 1] = NULL;
    *arr = grown;
    return 0;
}

void hola_str_array_remove(char **arr, const char *s) {
    if (!arr || !s) return;
    size_t j = 0;
    for (size_t i = 0; arr[i]; i++) {
        if (strcmp(arr[i], s) == 0) free(arr[i]);
        else arr[j++] = arr[i];
    }
    arr[j] = NULL;
}

char *hola_str_trim(char *s) {
    if (!s) return NULL;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    char *end = s + strlen(s);
    while (end > s &&
           (end[-1] == ' ' || end[-1] == '\t' ||
            end[-1] == '\n' || end[-1] == '\r')) {
        end--;
    }
    *end = '\0';
    return s;
}
