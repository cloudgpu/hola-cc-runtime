/*
 * prompt_builder.h — System prompt assembly with security scanning,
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
 * prompt_builder.h — System prompt assembly with security scanning,
 * context file discovery, and 3-tier caching.
 *
 * Port of agent/prompt_builder.py.
 */

#ifndef HOLA_PROMPT_BUILDER_H
#define HOLA_PROMPT_BUILDER_H

#include <stdbool.h>
#include "agent_config.h"
#include "tool_registry.h"
#include "hpl_compiler.h"  /* hola_prompt_tiers_t defined here */
#include "hpl_provider_adapter.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Security scanner                                                 */
/* ------------------------------------------------------------------ */

/**
 * Scan context file content for prompt injection threats.
 * Returns a newly-allocated string. If threats are found, the content
 * is replaced with a [BLOCKED] warning. Caller frees result.
 */
char *hola_prompt_scan_content(const char *content, const char *filename);

/* ------------------------------------------------------------------ */
/* Context file loaders                                             */
/* ------------------------------------------------------------------ */

/**
 * Load SOUL.md from HOLA_HOME (~/.hola/SOUL.md).
 * Returns allocated string or NULL. Caller frees.
 */
char *hola_prompt_load_soul_md(void);

/**
 * Load USER.md (~/.hola/USER.md): facts about the user, for every project.
 * Returns allocated string or NULL. Caller frees.
 */
char *hola_prompt_load_user_md(void);

/**
 * Build the context tier from project files.
 *
 * Discovers (in priority order, first match wins):
 *   1. .hola.md / HOLA.md  (walk to git root)
 *   2. AGENTS.md / agents.md   (cwd only)
 *   3. CLAUDE.md / claude.md   (cwd only)
 *   4. .cursorrules + .cursor/rules/ *.mdc (cwd only)
 *
 * If skip_soul is true, SOUL.md is not re-included (already loaded
 * as identity in the stable tier).
 *
 * Returns allocated string or NULL. Caller frees.
 */
char *hola_prompt_build_context_files(const char *cwd, bool skip_soul);

/**
 * Build environment hints (OS, user, cwd, backend).
 * Returns allocated string or empty string. Caller frees.
 */
char *hola_prompt_build_environment_hints(void);

/* ------------------------------------------------------------------ */
/* 3-tier assembly                                                  */
/* ------------------------------------------------------------------ */

/* hola_prompt_tiers_t is now defined in hpl_compiler.h */

/**
 * Build the three prompt tiers.
 *
 * Stable and context are cached for the session lifetime.
 * Volatile changes per turn and is NOT cached here.
 */
hola_prompt_tiers_t hola_prompt_build_tiers(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name);

/**
 * Convenience: build and join all tiers into a single system prompt.
 * Returns allocated string. Caller frees.
 */
char *hola_prompt_build_system_prompt(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name);

/**
 * Convenience: compile with the HPL pipeline and return the joined
 * prompt string. Caller frees.
 */
char *hola_prompt_build_hpl(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name,
    hola_knowledge_graph_t *graph);

/**
 * Full HPL compilation: returns the compiled tiers struct.
 * Caller frees with hola_prompt_tiers_free + free.
 */
hola_prompt_tiers_t *hola_prompt_compile_hpl(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name,
    hola_knowledge_graph_t *graph);

/* hola_prompt_tiers_free is declared in hpl_compiler.h */

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PROMPT_BUILDER_H */
