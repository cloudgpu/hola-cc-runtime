/*
 * env.c — Environment-variable flag and number grammar shared by core and plugins.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/env.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

static struct { char *name; char *value; } g_defaults[32];
static size_t g_ndefaults;

void hola_env_set_default(const char *name, const char *value) {
    if (!name) return;
    for (size_t i = 0; i < g_ndefaults; i++) {
        if (strcmp(g_defaults[i].name, name) == 0) {
            if (!value) {
                free(g_defaults[i].name);
                free(g_defaults[i].value);
                g_defaults[i] = g_defaults[--g_ndefaults];
                return;
            }
            char *v = strdup(value);
            if (!v) return;
            free(g_defaults[i].value);
            g_defaults[i].value = v;
            return;
        }
    }
    if (!value || g_ndefaults == sizeof(g_defaults) / sizeof(g_defaults[0])) return;
    char *n = strdup(name), *v = strdup(value);
    if (!n || !v) { free(n); free(v); return; }
    g_defaults[g_ndefaults].name = n;
    g_defaults[g_ndefaults].value = v;
    g_ndefaults++;
}

const char *hola_env_get(const char *name) {
    if (!name) return NULL;
    const char *v = getenv(name);
    if (v && *v) return v;
    for (size_t i = 0; i < g_ndefaults; i++)
        if (strcmp(g_defaults[i].name, name) == 0) return g_defaults[i].value;
    return v;
}

bool hola_env_bool(const char *name, bool fallback) {
    static const char *const truthy[] = { "1", "true", "yes", "y", "on" };
    static const char *const falsy[] = { "0", "false", "no", "n", "off" };
    const char *v = hola_env_get(name);
    if (!v || !*v) return fallback;
    for (size_t i = 0; i < sizeof(truthy) / sizeof(truthy[0]); i++)
        if (strcasecmp(v, truthy[i]) == 0) return true;
    for (size_t i = 0; i < sizeof(falsy) / sizeof(falsy[0]); i++)
        if (strcasecmp(v, falsy[i]) == 0) return false;
    return fallback;
}

/* Parses name as a whole base-10 number; false when unset, empty or not a number. */
static bool env_ulong(const char *name, unsigned long *out) {
    const char *v = hola_env_get(name);
    if (!v || !*v) return false;
    char *end = NULL;
    unsigned long n = strtoul(v, &end, 10);
    if (end == v || *end != '\0') return false;
    *out = n;
    return true;
}

unsigned hola_env_uint_range(const char *name, unsigned fallback,
                             unsigned lo, unsigned hi) {
    unsigned long n = 0;
    if (env_ulong(name, &n) && (n == 0 || (n >= lo && n <= hi)))
        return (unsigned)n;
    return fallback;
}

unsigned hola_env_uint_positive(const char *name, unsigned fallback) {
    unsigned long n = 0;
    if (env_ulong(name, &n) && n > 0 && n <= 0xffffffffUL)
        return (unsigned)n;
    return fallback;
}
