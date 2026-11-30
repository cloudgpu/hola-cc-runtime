/*
 * tool.c — Tool schema and entry.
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
 * tool.c — Tool schema and entry.
 */

#include "hola/tool.h"
#include <stdlib.h>
#include <string.h>

size_t hola_tool_result_inline_limit(void) {
    const char *v = getenv("HOLA_TOOL_RESULT_INLINE_BYTES");
    if (v && *v) {
        char *end = NULL;
        unsigned long n = strtoul(v, &end, 10);
        if (end != v && *end == '\0' && n >= 1024 && n <= 1024UL * 1024UL)
            return (size_t)n;
    }
    return 12 * 1024;
}

/* Providers validate tool parameter schemas strictly (OpenAI-compatible
 * "Invalid JSON schema: null is not of type \"object\""). Some MCP servers
 * emit JSON null for empty members, e.g. {"type":"object","properties":null}
 * for a no-argument tool. JSON Schema keywords never take null, so drop null
 * members (except where null is a literal value), and make sure the top level
 * is an object schema. */
static bool null_is_literal_value(const char *key) {
    return key && (!strcmp(key, "default") || !strcmp(key, "const") ||
                   !strcmp(key, "enum") || !strcmp(key, "examples"));
}

static void strip_null_members(cJSON *node) {
    if (cJSON_IsObject(node)) {
        cJSON *child = node->child;
        while (child) {
            cJSON *next = child->next;
            if (cJSON_IsNull(child) && !null_is_literal_value(child->string)) {
                cJSON_DeleteItemFromObject(node, child->string);
            } else if (!null_is_literal_value(child->string)) {
                strip_null_members(child);
            }
            child = next;
        }
    } else if (cJSON_IsArray(node)) {
        for (cJSON *child = node->child; child; child = child->next)
            strip_null_members(child);
    }
}

static cJSON *normalized_parameters(const cJSON *parameters) {
    cJSON *out = cJSON_IsObject(parameters) ? cJSON_Duplicate(parameters, 1)
                                            : cJSON_CreateObject();
    if (!out) return NULL;
    strip_null_members(out);
    if (!cJSON_IsString(cJSON_GetObjectItemCaseSensitive(out, "type")))
        cJSON_AddStringToObject(out, "type", "object");
    cJSON *type = cJSON_GetObjectItemCaseSensitive(out, "type");
    if (type && type->valuestring && !strcmp(type->valuestring, "object") &&
        !cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(out, "properties")))
        cJSON_AddItemToObject(out, "properties", cJSON_CreateObject());
    return out;
}

hola_tool_schema_t *hola_tool_schema_new(const char *name,
                                             const char *description,
                                             const cJSON *parameters) {
    hola_tool_schema_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->name = strdup(name);
    s->description = strdup(description ? description : "");
    s->parameters = normalized_parameters(parameters);
    return s;
}

void hola_tool_schema_free(hola_tool_schema_t *schema) {
    if (!schema) return;
    free(schema->name);
    free(schema->description);
    cJSON_Delete(schema->parameters);
    free(schema);
}

cJSON *hola_tool_schema_to_json(const hola_tool_schema_t *schema) {
    if (!schema) return NULL;
    cJSON *func = cJSON_CreateObject();
    cJSON_AddStringToObject(func, "name", schema->name);
    cJSON_AddStringToObject(func, "description", schema->description);
    cJSON_AddItemToObject(func, "parameters",
                          cJSON_Duplicate(schema->parameters, 1));
    cJSON *wrap = cJSON_CreateObject();
    cJSON_AddStringToObject(wrap, "type", "function");
    cJSON_AddItemToObject(wrap, "function", func);
    return wrap;
}

/* ------------------------------------------------------------------ */
/* Tool entry                                                         */
/* ------------------------------------------------------------------ */

hola_tool_entry_t *hola_tool_entry_new(const char *name,
                                           const char *toolset,
                                           const hola_tool_schema_t *schema,
                                           hola_tool_handler_fn handler,
                                           hola_tool_check_fn check_fn) {
    hola_tool_entry_t *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->name = strdup(name);
    e->toolset = strdup(toolset ? toolset : "default");
    e->schema = hola_tool_schema_new(schema->name, schema->description, schema->parameters);
    e->handler = handler;
    e->check_fn = check_fn;
    return e;
}

void hola_tool_entry_free(hola_tool_entry_t *entry) {
    if (!entry) return;
    free(entry->name);
    free(entry->toolset);
    free(entry->emoji);
    hola_tool_schema_free(entry->schema);
    free(entry);
}

bool hola_tool_result_appears_failed(const char *result) {
    if (!result) return true;
    return strncmp(result, "Tool call invalid", 17) == 0 ||
           strncmp(result, "Error:", 6) == 0 ||
           strncmp(result, "MCP error:", 10) == 0 ||
           strncmp(result, "Failed", 6) == 0;
}

hola_tool_result_t *hola_tool_result_new(hola_tool_status_t status,
                                         const char *content,
                                         int error_code) {
    hola_tool_result_t *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->status = status;
    r->error_code = error_code;
    r->content = content ? strdup(content) : NULL;
    return r;
}

hola_tool_result_t *hola_tool_result_new_success(const char *content) {
    return hola_tool_result_new(HOLA_TOOL_STATUS_SUCCESS, content, 0);
}

hola_tool_result_t *hola_tool_result_new_error(const char *content,
                                               int error_code) {
    return hola_tool_result_new(HOLA_TOOL_STATUS_ERROR, content, error_code);
}

void hola_tool_result_free(hola_tool_result_t *result) {
    if (!result) return;
    free(result->content);
    free(result);
}
