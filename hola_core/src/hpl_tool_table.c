/*
 * hpl_tool_table.c — Hola Prompt Language (HPL) tool symbol table.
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

#include "hola/hpl_tool_table.h"
#include "hola/token_estimator.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOOL_TAG_OPEN  "\x3C\x74\x6F\x6F\x6C\x5F\x63\x61\x6C\x6C\x3E"
#define TOOL_TAG_CLOSE "\x3C\x2F\x74\x6F\x6F\x6C\x5F\x63\x61\x6C\x6C\x3E"

#define TOOL_TABLE_GUIDANCE_XML \
    "When you call a tool, output EXACTLY one XML block like this and nothing else " \
    "outside the block:\n" \
    TOOL_TAG_OPEN "\n" \
    "{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n" \
    TOOL_TAG_CLOSE "\n" \
    "Replace TOOL_NAME with the exact tool name from the tool list. " \
    "Do not add prose, markdown, or explanations before or after the tool call."

#define TOOL_TABLE_GUIDANCE_JSON \
    "When you call a tool, output EXACTLY a single JSON object and nothing else:\n" \
    "{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n" \
    "Replace TOOL_NAME with the exact tool name from the tool list. " \
    "Do not add prose, markdown, or explanations before or after the JSON object."

#define TOOL_TABLE_GUIDANCE_QWEN \
    "When you call a tool, output EXACTLY one XML function block like this and nothing else " \
    "outside the block:\n" \
    TOOL_TAG_OPEN "\n" \
    "<function=TOOL_NAME>\n" \
    "<parameter=arg1>\n" \
    "value1\n" \
    "</parameter>\n" \
    "</function>\n" \
    TOOL_TAG_CLOSE "\n" \
    "Replace TOOL_NAME with the exact tool name from the tool list. " \
    "Do not add prose, markdown, or explanations before or after the block."

#define TOOL_TABLE_GUIDANCE_HERMES \
    "When you call a tool, output EXACTLY one XML block like this and nothing else " \
    "outside the block:\n" \
    TOOL_TAG_OPEN "\n" \
    "{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n" \
    TOOL_TAG_CLOSE "\n" \
    "Replace TOOL_NAME with the exact tool name from the tool list. " \
    "Do not add prose, markdown, or explanations before or after the block."

typedef struct {
    char buf[8];
    size_t len;
} abbrev_buf_t;

static void abbrev_buf_push(abbrev_buf_t *b, char c) {
    if (b->len + 1 >= sizeof(b->buf)) return;
    b->buf[b->len++] = c;
    b->buf[b->len] = '\0';
}

static void tool_table_make_abbrev(const char *name, abbrev_buf_t *out) {
    size_t len;
    size_t i;
    int words = 0;

    out->buf[0] = '\0';
    out->len = 0;
    if (!name) return;
    len = strlen(name);

    for (i = 0; i < len && words < 3; i++) {
        if (i == 0 || name[i - 1] == '_') {
            abbrev_buf_push(out, (char)toupper((unsigned char)name[i]));
            words++;
        }
    }
    if (out->len >= 2) return;

    for (i = 0; i < len && out->len < 2; i++) {
        if (isalpha((unsigned char)name[i])) {
            abbrev_buf_push(out, (char)toupper((unsigned char)name[i]));
        }
    }
    for (i = 0; i < len && out->len < 2; i++) {
        if (isalnum((unsigned char)name[i])) {
            abbrev_buf_push(out, (char)toupper((unsigned char)name[i]));
        }
    }
}

static int tool_table_abbrev_taken(const hpl_tool_table_t *tbl, size_t upto,
                                   const char *abbrev) {
    for (size_t i = 0; i < upto; i++) {
        if (strcmp(tbl->rows[i].abbrev, abbrev) == 0) return 1;
    }
    return 0;
}

static void tool_table_assign_abbrev(hpl_tool_table_t *tbl, size_t idx) {
    abbrev_buf_t ab;
    char fallback[16];
    size_t n = 1;

    tool_table_make_abbrev(tbl->rows[idx].name, &ab);
    if (ab.len >= 2 && !tool_table_abbrev_taken(tbl, idx, ab.buf)) {
        free(tbl->rows[idx].abbrev);
        tbl->rows[idx].abbrev = strdup(ab.buf);
        return;
    }

    while (n < 1000000) {
        snprintf(fallback, sizeof(fallback), "T%zu", n);
        if (!tool_table_abbrev_taken(tbl, idx, fallback)) {
            free(tbl->rows[idx].abbrev);
            tbl->rows[idx].abbrev = strdup(fallback);
            return;
        }
        n++;
    }
}

static char tool_table_json_type_char(const cJSON *schema_node) {
    const cJSON *t;
    if (!schema_node) return '\0';
    t = cJSON_GetObjectItemCaseSensitive(schema_node, "type");
    if (!t || !cJSON_IsString(t) || !t->valuestring) return '\0';
    switch (t->valuestring[0]) {
        case 's': return 's';
        case 'i':
        case 'n': return 'i';
        case 'f': return 'f';
        case 'b': return 'b';
        case 'a': return 'a';
        case 'o': return 'o';
        default: return '\0';
    }
}

static char *tool_table_build_params(const cJSON *parameters) {
    const cJSON *props;
    const cJSON *req;
    const cJSON *prop;
    char *out = NULL;
    size_t cap = 0;
    size_t len = 0;
    int first = 1;

    if (!parameters) return strdup("");
    props = cJSON_GetObjectItemCaseSensitive(parameters, "properties");
    if (!props) return strdup("");

    out = malloc(16);
    if (!out) return NULL;
    cap = 16;
    out[0] = '\0';

    req = cJSON_GetObjectItemCaseSensitive(parameters, "required");

    cJSON_ArrayForEach(prop, props) {
        char type_char = tool_table_json_type_char(prop);
        int required = 0;
        const cJSON *r;

        cJSON_ArrayForEach(r, req) {
            if (cJSON_IsString(r) && r->valuestring &&
                strcmp(r->valuestring, prop->string) == 0) {
                required = 1;
                break;
            }
        }

        if (!first) {
            if (len + 2 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[len++] = ' ';
        }
        first = 0;

        {
            const char *p = prop->string;
            while (p && *p) {
                if (len + 2 >= cap) {
                    char *n = realloc(out, cap * 2);
                    if (!n) { free(out); return NULL; }
                    out = n;
                    cap *= 2;
                }
                out[len++] = *p++;
            }
            if (len + 2 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[len++] = required ? '*' : '?';
            if (type_char) {
                if (len + 2 >= cap) {
                    char *n = realloc(out, cap * 2);
                    if (!n) { free(out); return NULL; }
                    out = n;
                    cap *= 2;
                }
                out[len++] = type_char;
            }
        }
    }
    out[len] = '\0';
    return out;
}

static const char *tool_table_guidance_for_parser(const char *parser) {
    if (!parser) return NULL;
    if (strcmp(parser, "xml") == 0) return TOOL_TABLE_GUIDANCE_XML;
    if (strcmp(parser, "json") == 0) return TOOL_TABLE_GUIDANCE_JSON;
    if (strcmp(parser, "hermes") == 0) return TOOL_TABLE_GUIDANCE_HERMES;
    if (strcmp(parser, "qwen") == 0) return TOOL_TABLE_GUIDANCE_QWEN;
    return NULL;
}

void hpl_tool_table_init(hpl_tool_table_t *tbl) {
    if (!tbl) return;
    memset(tbl, 0, sizeof(*tbl));
}

void hpl_tool_table_free(hpl_tool_table_t *tbl) {
    if (!tbl) return;
    for (size_t i = 0; i < tbl->count; i++) {
        free(tbl->rows[i].name);
        free(tbl->rows[i].abbrev);
        free(tbl->rows[i].description);
        free(tbl->rows[i].params);
    }
    free(tbl->rows);
    free(tbl->format_guidance);
    memset(tbl, 0, sizeof(*tbl));
}

int hpl_tool_table_build(hpl_tool_table_t *tbl,
                         const hola_tool_registry_t *registry,
                         hpl_provider_t provider,
                         const char *tool_parser_name) {
    hola_tool_entry_t **snap = NULL;
    size_t snap_count = 0;
    const char *guidance;
    int rc = 0;

    if (!tbl) return -1;
    hpl_tool_table_free(tbl);
    if (!registry) return 0;

    snap = hola_tool_registry_snapshot((hola_tool_registry_t *)registry,
                                       &snap_count);
    if (!snap) return 0;

    if (snap_count > 0) {
        tbl->rows = calloc(snap_count, sizeof(hpl_tool_row_t));
        if (!tbl->rows) { rc = -1; goto out; }
    }

    for (size_t i = 0; i < snap_count; i++) {
        const hola_tool_entry_t *e = snap[i];
        tbl->rows[i].name = e->name ? strdup(e->name) : strdup("");
        tbl->rows[i].abbrev = strdup("");
        tbl->rows[i].description =
            (e->schema && e->schema->description) ? strdup(e->schema->description)
                                                  : strdup("");
        if (!tbl->rows[i].name || !tbl->rows[i].abbrev ||
            !tbl->rows[i].description) {
            rc = -1;
            goto out;
        }
        tbl->rows[i].params =
            tool_table_build_params(e->schema ? e->schema->parameters : NULL);
        if (!tbl->rows[i].params) { rc = -1; goto out; }
        tbl->count = i + 1;
    }

    for (size_t i = 0; i < tbl->count; i++) {
        tool_table_assign_abbrev(tbl, i);
    }

    guidance = tool_table_guidance_for_parser(tool_parser_name);
    if (guidance) {
        tbl->format_guidance = strdup(guidance);
        if (!tbl->format_guidance) { rc = -1; goto out; }
    }

    (void)provider;

out:
    hola_tool_registry_snapshot_free(snap);
    if (rc != 0) hpl_tool_table_free(tbl);
    return rc;
}

char *hpl_tool_table_emit(const hpl_tool_table_t *tbl) {
    size_t cap = 64;
    size_t len = 0;
    char *out;

    if (!tbl) return NULL;

    out = malloc(cap);
    if (!out) return NULL;

    {
        char header[64];
        int n = snprintf(header, sizeof(header), "\xC2\xA7tools: count=%zu\n",
                         tbl->count);
        if (n < 0) { free(out); return NULL; }
        while ((size_t)n >= cap - len) {
            char *r = realloc(out, cap * 2);
            if (!r) { free(out); return NULL; }
            out = r;
            cap *= 2;
        }
        memcpy(out + len, header, (size_t)n);
        len += (size_t)n;
    }

    for (size_t i = 0; i < tbl->count; i++) {
        const char *fields[4];
        fields[0] = tbl->rows[i].name;
        fields[1] = tbl->rows[i].abbrev;
        fields[2] = tbl->rows[i].description;
        fields[3] = tbl->rows[i].params;

        for (int f = 0; f < 4; f++) {
            const char *p = fields[f];
            if (f > 0) {
                if (len + 4 >= cap) {
                    char *r = realloc(out, cap * 2);
                    if (!r) { free(out); return NULL; }
                    out = r;
                    cap *= 2;
                }
                out[len++] = ' ';
                out[len++] = '|';
                out[len++] = ' ';
            }
            while (p && *p) {
                if (len + 2 >= cap) {
                    char *r = realloc(out, cap * 2);
                    if (!r) { free(out); return NULL; }
                    out = r;
                    cap *= 2;
                }
                out[len++] = *p++;
            }
        }
        if (len + 2 >= cap) {
            char *r = realloc(out, cap * 2);
            if (!r) { free(out); return NULL; }
            out = r;
            cap *= 2;
        }
        out[len++] = '\n';
    }

    if (tbl->format_guidance) {
        const char *g = tbl->format_guidance;
        while (*g) {
            if (len + 2 >= cap) {
                char *r = realloc(out, cap * 2);
                if (!r) { free(out); return NULL; }
                out = r;
                cap *= 2;
            }
            out[len++] = *g++;
        }
        if (len + 2 >= cap) {
            char *r = realloc(out, cap * 2);
            if (!r) { free(out); return NULL; }
            out = r;
            cap *= 2;
        }
        out[len++] = '\n';
    }

    out[len] = '\0';
    return out;
}

size_t hpl_tool_table_estimate_tokens(const hpl_tool_table_t *tbl) {
    size_t total = 0;
    if (!tbl) return 0;
    for (size_t i = 0; i < tbl->count; i++) {
        if (tbl->rows[i].name) total += hola_estimate_tokens(tbl->rows[i].name);
        if (tbl->rows[i].description)
            total += hola_estimate_tokens(tbl->rows[i].description);
        if (tbl->rows[i].params) total += hola_estimate_tokens(tbl->rows[i].params);
    }
    if (tbl->format_guidance)
        total += hola_estimate_tokens(tbl->format_guidance);
    return total;
}