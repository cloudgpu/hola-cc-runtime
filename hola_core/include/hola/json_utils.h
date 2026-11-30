/*
 * json_utils.h — Small JSON helpers.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 */

#ifndef HOLA_JSON_UTILS_H
#define HOLA_JSON_UTILS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Which way to move a byte offset that may fall inside a UTF-8 sequence. */
typedef enum {
    HOLA_UTF_FLOOR,   /* back up to the start of the character (end of a head cut) */
    HOLA_UTF_CEIL     /* forward to the next character start (start of a tail cut) */
} hola_utf_edge_t;

/* Adjust `pos` (0..len) in `s` so a cut there never splits a multibyte
 * character: FLOOR for where a kept head ends, CEIL for where a kept tail
 * begins. Returns the adjusted offset. */
size_t hola_utf8_sanitize(const char *s, size_t len, size_t pos, hola_utf_edge_t edge);

/* Copy of the NUL-terminated s as well-formed UTF-8 (RFC 3629): each
 * ill-formed sequence (stray continuation byte, truncated or overlong
 * sequence, UTF-16 surrogate, code point above U+10FFFF) becomes one U+FFFD,
 * replacing its maximal valid prefix as Unicode recommends. Valid input is
 * copied unchanged. NULL for NULL or on allocation failure. Caller frees. */
char *hola_utf8_valid_dup(const char *s);

/* Copy of obj[key] when it is a JSON string (key matched case-sensitively),
 * else NULL. An empty string is returned as "", not NULL. Caller frees. obj
 * is a cJSON object (struct cJSON from the vendored cJSON.h). */
struct cJSON;
char *hola_json_string_dup(const struct cJSON *obj, const char *key);

/* Attempt to repair common JSON syntax errors from LLM tool-call output.
 * Returns a newly allocated string that the caller must free, or NULL if
 * no repair was applied. */
char *hola_json_repair(const char *raw);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_JSON_UTILS_H */
