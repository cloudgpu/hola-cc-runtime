/*
 * hpl_types.c — Hola Prompt Language (HPL) core types.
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

#include "hola/hpl_types.h"
#include <stdlib.h>
#include <string.h>

const hpl_section_meta_t hpl_sections[HPL_SECTION_COUNT] = {
    {HPL_SECTION_HEADER,   "header",   0},
    {HPL_SECTION_IDENTITY, "identity",  0},
    {HPL_SECTION_ENV,     "env",      0},
    {HPL_SECTION_DICT,    "dict",     0},
    {HPL_SECTION_TOOLS,   "tools",    0},
    {HPL_SECTION_GRAPH,   "graph",    1},
    {HPL_SECTION_CONTEXT, "context",  1},
    {HPL_SECTION_FILES,   "files",    1},
    {HPL_SECTION_MEMORY,  "memory",   2},
    {HPL_SECTION_PLAN,    "plan",     2},
    {HPL_SECTION_SESSION, "session",  2},
    {HPL_SECTION_TASK,    "task",     2},
};

const char *hpl_section_name(hpl_section_t s) {
    if (s < 0 || s >= HPL_SECTION_COUNT) return NULL;
    return hpl_sections[s].name;
}

int hpl_section_tier(hpl_section_t s) {
    if (s < 0 || s >= HPL_SECTION_COUNT) return -1;
    return hpl_sections[s].tier;
}

hpl_section_t hpl_section_from_name(const char *name) {
    if (!name) return HPL_SECTION_COUNT;
    for (int i = 0; i < HPL_SECTION_COUNT; i++) {
        if (strcmp(hpl_sections[i].name, name) == 0)
            return hpl_sections[i].id;
    }
    return HPL_SECTION_COUNT;
}

void hpl_file_ref_init(hpl_file_ref_t *f) {
    if (!f) return;
    f->path = NULL;
    f->content = NULL;
    f->start_line = 0;
    f->end_line = 0;
}

void hpl_file_ref_free(hpl_file_ref_t *f) {
    if (!f) return;
    free(f->path);
    free(f->content);
    f->path = NULL;
    f->content = NULL;
    f->start_line = 0;
    f->end_line = 0;
}

hpl_file_ref_t *hpl_file_ref_new(const char *path, const char *content,
                                 int start_line, int end_line) {
    hpl_file_ref_t *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    if (path) f->path = strdup(path);
    if (content) f->content = strdup(content);
    f->start_line = start_line;
    f->end_line = end_line;
    return f;
}

void hpl_input_init(hpl_input_t *in) {
    if (!in) return;
    memset(in, 0, sizeof(*in));
    in->provider = HPL_PROVIDER_OPENAI;
}

void hpl_input_free(hpl_input_t *in) {
    if (!in) return;
    for (size_t i = 0; i < in->file_count; i++) {
        hpl_file_ref_free(&in->files[i]);
    }
    free(in->files);
    in->files = NULL;
    in->file_count = 0;
}

void hpl_tiers_init(hpl_tiers_t *t) {
    if (!t) return;
    memset(t, 0, sizeof(*t));
}

void hpl_tiers_free(hpl_tiers_t *t) {
    if (!t) return;
    free(t->tier0);
    free(t->tier1);
    free(t->tier2);
    free(t->tier0_hash);
    free(t->tier1_hash);
    t->tier0 = NULL;
    t->tier1 = NULL;
    t->tier2 = NULL;
    t->tier0_hash = NULL;
    t->tier1_hash = NULL;
}