/*
 * hpl_scanner.h — Hola Prompt Language (HPL) content scanner.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/**
 * hpl_scanner.h — Hola Prompt Language (HPL) content scanner.
 *
 * Content preprocessing for the HPL pipeline: language detection,
 * YAML frontmatter stripping, whitespace normalization, comment
 * stripping, and security scanning.
 * See design/prompt-lang.md §5.2 Stage 2.
 */

#ifndef HOLA_HPL_SCANNER_H
#define HOLA_HPL_SCANNER_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HPL_LANG_UNKNOWN = 0,
    HPL_LANG_C,
    HPL_LANG_PYTHON,
    HPL_LANG_SHELL,
    HPL_LANG_ZSH,
    HPL_LANG_MARKDOWN,
    HPL_LANG_JSON,
    HPL_LANG_MAKEFILE,
    HPL_LANG_RUST,
    HPL_LANG_GO,
    HPL_LANG_JAVASCRIPT,
    HPL_LANG_TYPESCRIPT
} hpl_lang_t;

hpl_lang_t hpl_lang_detect(const char *path);

char *hpl_strip_yaml_frontmatter(const char *content);
char *hpl_normalize_whitespace(const char *content);
char *hpl_strip_comments(const char *content, hpl_lang_t lang);
bool hpl_scan_security(const char *content, char *warning, size_t warning_size);
char *hpl_scan_content(const char *content, const char *filename);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HPL_SCANNER_H */