/*
 * hpl_dict.h — Hola Prompt Language (HPL) abbreviation dictionary.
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
 * hpl_dict.h — Hola Prompt Language (HPL) abbreviation dictionary.
 *
 * Builds an abbreviation dictionary from repeated substrings, assigns
 * short codes, and applies/resolves them against text.
 * See design/prompt-lang.md §4.5.
 */

#ifndef HOLA_HPL_DICT_H
#define HOLA_HPL_DICT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HPL_DICT_MAX_ENTRIES 64
#define HPL_DICT_MIN_LEN 6
#define HPL_DICT_MIN_FREQ 3

typedef struct {
    char abbrev[4];
    char *full;
    unsigned frequency;
    size_t savings;
} hpl_dict_entry_t;

typedef struct {
    hpl_dict_entry_t entries[HPL_DICT_MAX_ENTRIES];
    size_t count;
} hpl_dict_t;

void hpl_dict_init(hpl_dict_t *dict);
void hpl_dict_free(hpl_dict_t *dict);

int hpl_dict_build(hpl_dict_t *dict, const char *const *texts, size_t text_count);
char *hpl_dict_emit(const hpl_dict_t *dict);
char *hpl_dict_apply(const hpl_dict_t *dict, const char *text);
char *hpl_dict_resolve(const hpl_dict_t *dict, const char *text);
const hpl_dict_entry_t *hpl_dict_lookup(const hpl_dict_t *dict, const char *abbrev);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HPL_DICT_H */