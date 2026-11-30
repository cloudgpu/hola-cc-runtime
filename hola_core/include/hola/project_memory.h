/*
 * project_memory.h — Project-level config and memory loaded from .hola/.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_PROJECT_MEMORY_H
#define HOLA_PROJECT_MEMORY_H

#include "agent_config.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hola_project_memory {
    char *root;                  /* project root path */
    char *config_path;           /* .hola/config/agent.json */
    char *project_md_path;       /* .hola/project.md */

    /* Parsed from agent.json (NULL / NULL-terminated arrays if not set) */
    char *model;
    float temperature;
    bool temperature_set;
    char **enabled_toolsets;
    char **disabled_toolsets;
    bool auto_plan;
    bool allow_sudo;
    bool allow_network;
    bool require_approval_for_writes;
    bool require_approval_for_medium_risk;
    bool require_approval_for_high_risk;
    bool block_dangerous;

    /* Verification command to run after edits */
    char *verify_command;

    /* Free-form project notes */
    char *project_md;
} hola_project_memory_t;

/* Load .hola/config/agent.json and .hola/project.md if they exist.
   Returns 0 on success, -1 if root is missing, positive if only some files loaded. */
int hola_project_memory_load(const char *project_root,
                             hola_project_memory_t *out);

/* Merge loaded overrides into an agent config. Does not override non-NULL env-provided values. */
void hola_project_memory_apply_to_config(const hola_project_memory_t *mem,
                                         hola_agent_config_t *cfg);

/* Load the current plan and format it for injection into the volatile tier.
   Returns allocated string or NULL. Caller frees. */
char *hola_project_memory_active_plan_text(const char *project_root,
                                             const char *session_id);

void hola_project_memory_free(hola_project_memory_t *mem);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PROJECT_MEMORY_H */
