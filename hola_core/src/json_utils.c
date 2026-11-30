/*
 * json_utils.c — Small JSON helpers.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 */

#include "hola/json_utils.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

char *hola_json_string_dup(const struct cJSON *obj, const char *key) {
    if (!obj || !key) return NULL;
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(item) && item->valuestring ? strdup(item->valuestring) : NULL;
}

char *hola_json_repair(const char *raw) {
    if (!raw) return NULL;
    size_t len = strlen(raw);
    if (len == 0) return NULL;

    /* Trim trailing whitespace once; we operate on a copy. */
    char *out = malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, raw, len + 1);

    /* Remove trailing commas before } or ] */
    for (size_t i = 0; out[i]; i++) {
        if (out[i] == ',' && (out[i + 1] == '}' || out[i + 1] == ']')) {
            memmove(out + i, out + i + 1, strlen(out + i + 1) + 1);
            i--;
        }
    }

    /* Remove leading/trailing whitespace */
    size_t start = 0;
    while (out[start] && isspace((unsigned char)out[start])) start++;
    if (start > 0) memmove(out, out + start, strlen(out + start) + 1);

    size_t end = strlen(out);
    while (end > 0 && isspace((unsigned char)out[end - 1])) out[--end] = '\0';

    /* If nothing changed, return NULL so the caller knows no repair happened. */
    if (strcmp(out, raw) == 0) {
        free(out);
        return NULL;
    }

    return out;
}

/* Bytes at p that belong to one UTF-8 character (RFC 3629, table 3-7).
 * Sets *ok when they form a whole well-formed character; otherwise the count
 * is the maximal valid prefix (at least 1), which becomes one U+FFFD. */
static size_t utf8_scan(const unsigned char *p, int *ok) {
    unsigned char c = p[0];
    size_t need;
    unsigned char lo = 0x80, hi = 0xBF;
    *ok = 0;
    if (c < 0x80) { *ok = 1; return 1; }
    if (c >= 0xC2 && c <= 0xDF) need = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        need = 3;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;     /* surrogates */
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 4;
        if (c == 0xF0) lo = 0x90;
        if (c == 0xF4) hi = 0x8F;     /* above U+10FFFF */
    } else return 1;
    if (p[1] < lo || p[1] > hi) return 1;
    for (size_t i = 2; i < need; i++)
        if ((p[i] & 0xC0) != 0x80) return i;
    *ok = 1;
    return need;
}

char *hola_utf8_valid_dup(const char *s) {
    if (!s) return NULL;
    const unsigned char *p = (const unsigned char *)s;
    size_t len = strlen(s), bad = 0;
    for (size_t i = 0; i < len;) {
        int ok;
        size_t n = utf8_scan(p + i, &ok);
        if (!ok) bad++;
        i += n;
    }
    char *out = malloc(len + bad * 2 + 1);   /* U+FFFD is 3 bytes, replaces >= 1 */
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len;) {
        int ok;
        size_t n = utf8_scan(p + i, &ok);
        if (ok) {
            memcpy(out + o, p + i, n);
            o += n;
        } else {
            memcpy(out + o, "\xEF\xBF\xBD", 3);
            o += 3;
        }
        i += n;
    }
    out[o] = '\0';
    return out;
}

size_t hola_utf8_sanitize(const char *s, size_t len, size_t pos, hola_utf_edge_t edge) {
    if (!s || pos >= len) return pos > len ? len : pos;
    while (pos > 0 && pos < len && ((unsigned char)s[pos] & 0xC0) == 0x80)
        pos += (edge == HOLA_UTF_CEIL) ? 1 : (size_t)-1;
    return pos;
}
