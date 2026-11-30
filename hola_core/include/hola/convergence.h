/*
 * convergence.h — Profile-driven adaptive convergence for the agent loop.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_CONVERGENCE_H
#define HOLA_CONVERGENCE_H

#include "tool_registry.h"
#include "provider.h"
#include "agent_callbacks.h"
#include <stdbool.h>

/* agent_config.h includes this header, so forward-declare instead of including. */
typedef struct hola_agent_config hola_agent_config_t;

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Convergence mode and nudge style                                   */
/* ------------------------------------------------------------------ */

typedef enum hola_convergence_mode {
    HOLA_CONVERGENCE_OFF = 0,
    HOLA_CONVERGENCE_LIGHT,
    HOLA_CONVERGENCE_BALANCED,
    HOLA_CONVERGENCE_STRICT
} hola_convergence_mode_t;


/* ------------------------------------------------------------------ */
/* Agent phase                                                        */
/* ------------------------------------------------------------------ */

typedef enum hola_agent_phase {
    HOLA_AGENT_PHASE_DISCOVER = 0,
    HOLA_AGENT_PHASE_ACT,
    HOLA_AGENT_PHASE_VERIFY,
    HOLA_AGENT_PHASE_FINAL
} hola_agent_phase_t;

/* ------------------------------------------------------------------ */
/* Convergence policy                                                 */
/* ------------------------------------------------------------------ */

typedef struct hola_convergence_policy {
    hola_convergence_mode_t mode;

    unsigned max_visible_tools;              /* 0 = unlimited */
    unsigned max_discovery_turns;            /* 0 = unlimited */
    unsigned max_consecutive_readonly_turns; /* 0 = use current default (8) */
    unsigned max_convergence_nudges;         /* 0 = use current default (3) */
    unsigned max_schema_repair_attempts;     /* 0 = off */
    unsigned max_unrelated_paths;            /* 0 = off */

    bool phase_enforcement;
    bool dynamic_tool_filtering;
    bool stable_tool_selection; /* freeze first bounded selection for KV-cache reuse */
    bool defer_mcp_tools;       /* hold MCP schemas back until tool_search loads them */
    bool auto_schema_repair;
    bool project_grounding;
    bool include_project_manifest;
    bool restrict_unrelated_paths;
    bool prefer_task_effect_tools;
    bool allow_all_tools_when_relevant;

    /* Stop-budget switch. When the loop-guard nudges are exhausted and the
     * model still has not made a completing or project/external-write tool
     * call, the run stops as a limit stop (end_reason "stopped"). Set false
     * for a task that legitimately does nothing on some cycles (a monitor:
     * "I checked prices, nothing needs restocking"): such a run is not held
     * to that limit. It never gates a final text reply; a text reply always
     * ends the run. Default true. */
    bool require_completing_action;

} hola_convergence_policy_t;

/* Default light policy. */
hola_convergence_policy_t hola_convergence_policy_default(void);

/* Parse a convergence policy from a cJSON object. */
bool hola_convergence_policy_from_json(cJSON *obj,
                                       hola_convergence_policy_t *out);

/* ------------------------------------------------------------------ */
/* Per-run convergence engine                                         */
/* ------------------------------------------------------------------ */

typedef struct hola_convergence_run hola_convergence_run_t;

/* Start a new convergence run.  task_text may be NULL. */
hola_convergence_run_t *hola_convergence_run_start(
    const hola_convergence_policy_t *policy,
    const hola_agent_config_t *cfg,
    const char *task_text);

void hola_convergence_run_free(hola_convergence_run_t *run);

/* True when MCP schemas are held back for tool_search to load per task
 * (HOLA_TOOL_SEARCH=1, or defer_mcp_tools / HOLA_MCP_DEFER). Otherwise every
 * schema goes out as one fixed, cached array. */
bool hola_convergence_mcp_deferred(const hola_convergence_policy_t *policy);

/* MCP tool schemas a run had loaded (seeds, then searched or called tools), as a
 * NULL-terminated array the caller frees with hola_str_array_free(); NULL when
 * MCP schemas were not deferred. The agent hands it to the next run with
 * hola_convergence_adopt_mcp_window() so the tools array only grows within a
 * session and the provider's cached prompt prefix survives new turns. */
char **hola_convergence_mcp_window(const hola_convergence_run_t *run);
void hola_convergence_adopt_mcp_window(hola_convergence_run_t *run,
                                       const char *const *names);

void hola_convergence_route(hola_convergence_run_t *run, hola_tool_registry_t *registry,
                            const char *const *window, const char *const *picks);
bool hola_convergence_routed(const hola_convergence_run_t *run);
char **hola_convergence_route_window(const hola_convergence_run_t *run);
unsigned hola_convergence_route_misses(const hola_convergence_run_t *run);

/* Current phase. */
hola_agent_phase_t hola_convergence_phase(const hola_convergence_run_t *run);

/* After each provider response.  Returns an allocated nudge message or NULL. */
char *hola_convergence_after_response(hola_convergence_run_t *run,
                                      const hola_response_t *resp);

/* After each successful tool dispatch. */
void hola_convergence_after_tool(hola_convergence_run_t *run,
                                 const hola_tool_entry_t *entry,
                                 const hola_tool_result_t *result,
                                 const cJSON *arguments);

/* Build the tool list for the next provider call. */
cJSON *hola_convergence_build_tools(hola_convergence_run_t *run,
                                    hola_tool_registry_t *registry,
                                    const char **enabled_toolsets,
                                    const char **disabled_toolsets);

/* Deferred discovery for large tool registries. */
bool hola_convergence_tool_search_enabled(const hola_convergence_run_t *run);
bool hola_convergence_tool_is_loaded(const hola_convergence_run_t *run,
                                     const char *tool_name);
/* Load one exact deferred tool after the model has already requested it.
 * This is the recovery path for a valid call whose schema was not in the
 * current bounded catalog. Returns false only if the lease cannot be added. */
bool hola_convergence_tool_load_exact(hola_convergence_run_t *run,
                                      const char *tool_name);
char *hola_convergence_tool_search(hola_convergence_run_t *run,
                                   hola_tool_registry_t *registry,
                                   const char **enabled_toolsets,
                                   const char **disabled_toolsets,
                                   const cJSON *arguments);
/* Up to limit (at most 5) names of the tools that best match a name the model
 * got wrong, comma separated, ranked like tool_search. Only MCP tools are
 * candidates while MCP tools are deferred. Read-only: it changes no lease.
 * Caller frees the result. NULL if nothing matches. */
char *hola_convergence_tool_suggest(hola_convergence_run_t *run,
                                    hola_tool_registry_t *registry,
                                    const char **enabled_toolsets,
                                    const char **disabled_toolsets,
                                    const char *bad_name,
                                    unsigned limit);

/* Decide whether to nudge and what text to use.  Caller frees result. */
char *hola_convergence_decide_nudge(hola_convergence_run_t *run,
                                    const char *missing_param_hint);

/* Should the run stop?  If true, *out_reason points to a static string. */
bool hola_convergence_should_stop(hola_convergence_run_t *run,
                                  const char **out_reason);

/* Run summary accessors. */
bool hola_convergence_run_made_progress(const hola_convergence_run_t *run);
/* The agent reports whether every task of the active plan is done. */
void hola_convergence_set_plan_complete(hola_convergence_run_t *run, bool complete);
bool hola_convergence_run_completed_action(const hola_convergence_run_t *run);
bool hola_convergence_run_project_changed(const hola_convergence_run_t *run);
bool hola_convergence_run_external_changed(const hola_convergence_run_t *run);
bool hola_convergence_run_verification_required(const hola_convergence_run_t *run);
/* Keep a reported browser/runtime failure in VERIFY until a browser test
 * actually passes. Call when the active request concerns that failure. */
void hola_convergence_require_runtime_verification(hola_convergence_run_t *run);
bool hola_convergence_run_runtime_verified(const hola_convergence_run_t *run);
bool hola_convergence_requires_completing_action(const hola_convergence_run_t *run);
bool hola_convergence_task_is_explicit_read_only(const char *task_text);
/* Phase transition helper for app-level verification. */
void hola_convergence_enter_phase(hola_convergence_run_t *run,
                                  hola_agent_phase_t phase);

/* ------------------------------------------------------------------ */
/* Utility helpers                                                    */
/* ------------------------------------------------------------------ */

/* Guess an initial phase from the task text and completion mask. */
hola_agent_phase_t hola_convergence_guess_initial_phase(
    const char *task_text,
    hola_tool_effect_mask_t acceptable_completion_effects);

const char *hola_convergence_phase_name(hola_agent_phase_t phase);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_CONVERGENCE_H */
