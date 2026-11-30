/*
 * strbuf.c — Growable string builder shared by core and apps.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/strbuf.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Makes room for extra more bytes plus the terminating NUL. */
static int sb_reserve(hola_sb_t *sb, size_t extra) {
    if (sb->failed) return -1;
    if (extra > SIZE_MAX - sb->len - 1) {
        sb->failed = true;
        return -1;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return 0;
    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    char *p = realloc(sb->data, cap);
    if (!p) {
        sb->failed = true;
        return -1;
    }
    sb->data = p;
    sb->cap = cap;
    return 0;
}

void hola_sb_init(hola_sb_t *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->failed = false;
}

int hola_sb_addn(hola_sb_t *sb, const char *s, size_t n) {
    if (!sb) return -1;
    if (!s || n == 0) return sb->failed ? -1 : 0;
    if (sb_reserve(sb, n) != 0) return -1;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

int hola_sb_add(hola_sb_t *sb, const char *s) {
    if (!sb) return -1;
    if (!s) return sb->failed ? -1 : 0;
    return hola_sb_addn(sb, s, strlen(s));
}

int hola_sb_addf(hola_sb_t *sb, const char *fmt, ...) {
    if (!sb) return -1;
    if (sb->failed) return -1;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (need < 0) {
        va_end(ap);
        return -1;
    }
    if (sb_reserve(sb, (size_t)need) != 0) {
        va_end(ap);
        return -1;
    }
    /* vsnprintf writes need+1 bytes; the extra byte is the NUL that
       sb_reserve already made room for. */
    int n = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n != (size_t)need) {
        sb->failed = true;
        return -1;
    }
    sb->len += (size_t)n;
    return 0;
}

char *hola_sb_take(hola_sb_t *sb) {
    if (!sb) return NULL;
    char *out;
    if (sb->failed) {
        free(sb->data);
        out = NULL;
    } else if (!sb->data) {
        out = strdup("");
    } else {
        out = sb->data;
    }
    hola_sb_init(sb);
    return out;
}

void hola_sb_free(hola_sb_t *sb) {
    if (!sb) return;
    free(sb->data);
    hola_sb_init(sb);
}
