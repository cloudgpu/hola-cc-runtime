/*
 * tool_registry.h — Self-registering tool registry.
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
 * tool_registry.h — Self-registering tool registry.
 *
 * Port of tools/registry.py + model_tools.py filtering.
 */

#ifndef HOLA_TOOL_REGISTRY_H
#define HOLA_TOOL_REGISTRY_H

#include "tool.h"
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Registry                                                           */
/* ------------------------------------------------------------------ */

typedef struct hola_tool_registry {
    pthread_rwlock_t lock;
    hola_tool_entry_t *head;
    unsigned generation;
} hola_tool_registry_t;

extern hola_tool_registry_t g_hola_registry;

void hola_tool_registry_init(hola_tool_registry_t *reg);
void hola_tool_registry_destroy(hola_tool_registry_t *reg);

/* Tool names are unique. Registering an existing name succeeds without
 * changing its entry or registry generation (first registration wins).
 * Deregister the name first to explicitly replace a tool. */
int hola_tool_registry_register(hola_tool_registry_t *reg,
                                   const char *name,
                                   const char *toolset,
                                   const hola_tool_schema_t *schema,
                                   const hola_tool_metadata_t *metadata,
                                   hola_tool_handler_fn handler,
                                   hola_tool_check_fn check_fn,
                                   bool requires_env,
                                   const char *emoji,
                                   size_t max_result_size);

void hola_tool_registry_deregister(hola_tool_registry_t *reg,
                                      const char *name);

const hola_tool_entry_t *hola_tool_registry_lookup(
    hola_tool_registry_t *reg, const char *name);

/* Build OpenAI-format tools array. Caller cJSON_Delete(). */
cJSON *hola_tool_registry_build_tools(hola_tool_registry_t *reg);

/* Build filtered by enabled/disabled toolsets. Caller cJSON_Delete(). */
cJSON *hola_tool_registry_build_tools_filtered(
    hola_tool_registry_t *reg,
    const char **enabled_toolsets,
    const char **disabled_toolsets);

bool hola_toolset_allowed(const char *toolset,
                          const char **enabled_toolsets,
                          const char **disabled_toolsets);

size_t hola_tool_registry_count(hola_tool_registry_t *reg);

/* Snapshot entries into a NULL-terminated array. Borrowed pointers. */
hola_tool_entry_t **hola_tool_registry_snapshot(
    hola_tool_registry_t *reg, size_t *out_count);
void hola_tool_registry_snapshot_free(hola_tool_entry_t **snap);

/* Validate tool arguments against the registered schema. Returns an allocated
 * error string if invalid, NULL if valid or no schema to validate against. */
char *hola_tool_registry_validate_args(hola_tool_registry_t *reg,
                                         const char *name,
                                         const cJSON *arguments);

/* Dispatch a tool call. Returns allocated hola_tool_result_t or NULL.
 * Caller must free with hola_tool_result_free(). */
hola_tool_result_t *hola_tool_registry_dispatch(hola_tool_registry_t *reg,
                                                   const char *name,
                                                   const cJSON *arguments,
                                                   const char *task_id,
                                                   void *userdata,
                                                   char **error_msg);

/* Invalidate availability check cache */
void hola_tool_registry_invalidate_check_cache(void);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_TOOL_REGISTRY_H */
