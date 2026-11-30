/*
 * tool.h — Tool schema, entry, and dispatch.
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
 * tool.h — Tool schema, entry, and dispatch.
 *
 * Port of tools/registry.py ToolEntry + model_tools.py dispatch.
 */

#ifndef HOLA_TOOL_H
#define HOLA_TOOL_H

#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Tool schema (JSON-Schema subset)                                   */
/* ------------------------------------------------------------------ */

typedef struct hola_tool_schema {
    char *name;
    char *description;
    cJSON *parameters;           /* JSON-Schema object; owned */
} hola_tool_schema_t;

size_t hola_tool_result_inline_limit(void);

hola_tool_schema_t *hola_tool_schema_new(const char *name,
                                             const char *description,
                                             const cJSON *parameters);
void hola_tool_schema_free(hola_tool_schema_t *schema);
cJSON *hola_tool_schema_to_json(const hola_tool_schema_t *schema);

/* ------------------------------------------------------------------ */
/* Tool result                                                        */
/* ------------------------------------------------------------------ */

typedef enum hola_tool_status {
    HOLA_TOOL_STATUS_SUCCESS = 0,
    HOLA_TOOL_STATUS_ERROR,
    HOLA_TOOL_STATUS_REJECTED,
    HOLA_TOOL_STATUS_CANCELLED
} hola_tool_status_t;

typedef struct hola_tool_result {
    hola_tool_status_t status;
    int error_code;          /* optional application-specific code */
    char *content;           /* text returned to the model */
} hola_tool_result_t;

hola_tool_result_t *hola_tool_result_new(hola_tool_status_t status,
                                         const char *content,
                                         int error_code);
hola_tool_result_t *hola_tool_result_new_success(const char *content);
hola_tool_result_t *hola_tool_result_new_error(const char *content,
                                               int error_code);
void hola_tool_result_free(hola_tool_result_t *result);

/* ------------------------------------------------------------------ */
/* Handler signatures                                                 */
/* ------------------------------------------------------------------ */

/**
 * Tool handler receives the tool name, parsed arguments, an opaque
 * task_id, and userdata. Must return an allocated hola_tool_result_t.
 */
typedef hola_tool_result_t *(*hola_tool_handler_fn)(const char *name,
                                                     const cJSON *arguments,
                                                     const char *task_id,
                                                     void *userdata);

typedef bool (*hola_tool_check_fn)(void);

/* ------------------------------------------------------------------ */
/* Tool effect — what kind of side-effect a tool has                  */
/* ------------------------------------------------------------------ */

typedef enum hola_tool_effect {
    HOLA_TOOL_EFFECT_READ = 0,
    HOLA_TOOL_EFFECT_PROJECT_WRITE,
    HOLA_TOOL_EFFECT_SHELL_EXEC,
    HOLA_TOOL_EFFECT_PLAN_WRITE,
    HOLA_TOOL_EFFECT_SKILL_WRITE,
    HOLA_TOOL_EFFECT_MEMORY_WRITE,
    HOLA_TOOL_EFFECT_EXTERNAL_WRITE,
    HOLA_TOOL_EFFECT_SUCCESS_NO_CHANGE,
    HOLA_TOOL_EFFECT_UNKNOWN
} hola_tool_effect_t;

typedef uint32_t hola_tool_effect_mask_t;
#define HOLA_EFFECT_MASK(effect) (1u << (effect))

/* ------------------------------------------------------------------ */
/* Tool risk — how dangerous a tool is                                 */
/* ------------------------------------------------------------------ */

typedef enum hola_tool_risk {
    HOLA_TOOL_RISK_LOW = 0,
    HOLA_TOOL_RISK_MEDIUM,
    HOLA_TOOL_RISK_HIGH,
    HOLA_TOOL_RISK_DANGEROUS
} hola_tool_risk_t;

/* ------------------------------------------------------------------ */
/* Tool metadata — policy fields supplied by the plugin               */
/* ------------------------------------------------------------------ */

typedef struct hola_tool_metadata {
    hola_tool_effect_t effect;
    hola_tool_risk_t risk;
    bool counts_as_progress;
    bool counts_as_completion;
    bool requires_verification;
} hola_tool_metadata_t;

#define HOLA_TOOL_META(effect_, risk_, progress_, completion_, verify_) \
    ((hola_tool_metadata_t){                                            \
        .effect = (effect_),                                             \
        .risk = (risk_),                                                 \
        .counts_as_progress = (progress_),                               \
        .counts_as_completion = (completion_),                           \
        .requires_verification = (verify_)                               \
    })

/* ------------------------------------------------------------------ */
/* Tool entry                                                         */
/* ------------------------------------------------------------------ */

typedef struct hola_tool_entry {
    char *name;
    char *toolset;
    hola_tool_schema_t *schema;
    hola_tool_metadata_t metadata;
    hola_tool_handler_fn handler;
    hola_tool_check_fn check_fn;
    bool requires_env;
    char *emoji;
    size_t max_result_size_chars;
    /* dynamic_schema_overrides: zero-arg callable returning dict */
    cJSON *(*dynamic_schema_overrides)(void);
    struct hola_tool_entry *next;
} hola_tool_entry_t;

hola_tool_entry_t *hola_tool_entry_new(const char *name,
                                           const char *toolset,
                                           const hola_tool_schema_t *schema,
                                           hola_tool_handler_fn handler,
                                           hola_tool_check_fn check_fn);
void hola_tool_entry_free(hola_tool_entry_t *entry);

/**
 * Heuristic: does a plain-text tool result look like a failure?
 * Returns true for results starting with "Tool call invalid", "Error:",
 * "MCP error:", or "Failed".  NULL is treated as failed.
 *
 * This is a stop-gap until all handlers return structured hola_tool_result_t.
 */
bool hola_tool_result_appears_failed(const char *result);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_TOOL_H */
