/* profile.h — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
#ifndef HOLA_PROFILE_H
#define HOLA_PROFILE_H

#include "hola/agent_config.h"
#include <stdbool.h>

typedef struct {
    char *name;
    char *model;
    char *provider_name;
    char *base_url;
    char *api_key;
    char *api_mode;
    unsigned max_tokens;
    bool has_max_tokens;
    float temperature;
    bool has_temperature;
    unsigned stream_read_timeout;
    bool has_stream_read_timeout;
    bool use_hpl_prompt;
    bool has_use_hpl_prompt;
    char **enabled_toolsets;
    char **disabled_toolsets;
    bool disable_thinking;        /* template switch (<|think_off|> in the prompt), Qwen-style local models only */
    bool has_disable_thinking;
    unsigned request_token_budget; /* cap on prompt tokens per request; 0 = derive from the context window */
    unsigned context_length;      /* model context window in tokens; 0 = unset */
    bool skip_context_files;
    bool has_skip_context_files;
    char *reasoning_direct;   /* level used when the decision model says no deep thinking is needed (default minimal) */
    char *loop;
    char *tool_router;
    char *reasoning_strength; /* OpenAI-compatible: minimal, low, medium, high, xhigh, none (none only where reasoning can be disabled) */
    bool cache_control;       /* OpenAI-compatible: send explicit cache_control breakpoints */
    bool has_cache_control;
    bool prompt_cache_key;    /* OpenAI-compatible: send a per-session prompt_cache_key (opt-in) */
    bool has_prompt_cache_key;
    char *extra_body;         /* OpenAI-compatible: JSON object merged into each request body */
    unsigned requests_per_minute;   /* rate_limit.requests_per_minute; 0 = unset */
    unsigned rate_limit_max_wait_s; /* rate_limit.max_wait_seconds; 0 = unset */
    bool local16g;            /* load the local16g plugin tools (l16_checkpoint, l16_outline, ...) even for a remote provider */
    bool has_local16g;
    hola_convergence_policy_t convergence_policy;
    bool has_convergence_policy; /* only override config when profile declares convergence */
    hola_tool_call_parser_t tool_call_parser;

    /* Master/worker delegation. `workers` lists profiles this profile may
     * delegate to ([0] is the default); `role` = "worker" marks a profile
     * intended to be delegated to. Optional; see hola/subagent.h. */
    char **workers;
    char *role;
    unsigned delegate_max_turns;
    unsigned delegate_max_tokens;
    char *delegate_default_mode;
} hola_profile_t;

/* Load a profile by name from ~/.hola/profiles.json (or project_root/.hola/profiles.json).
 * If name is NULL, uses the "default" profile specified in the file.
 * Returns 0 on success, -1 if not found or file unreadable, -2 if the file
 * exists but is not valid JSON (the location is printed to stderr). */
int hola_profile_load(const char *name, const char *project_root, hola_profile_t *out);

/* Apply a loaded profile to an agent config.  Env vars are set for fields that
 * the provider setup logic also reads, so the profile takes precedence. */
void hola_profile_apply_to_config(const hola_profile_t *p, hola_agent_config_t *cfg);

/* Same, but `export_env` false skips the setenv() side effects, so a
 * secondary (worker) config can be built without re-pointing the process
 * environment the primary provider was created from. */
void hola_profile_apply_to_config_ex(const hola_profile_t *p, hola_agent_config_t *cfg,
                                     bool export_env);

void hola_profile_free(hola_profile_t *p);

/* List the profile names defined in profiles.json (project file first, then
 * ~/.hola), in file order. Returns a NULL-terminated array the caller frees
 * with hola_profile_list_free(), or NULL if no file is readable. If
 * `default_name` is non-NULL it receives the file's "default" entry (owned
 * by the returned array's lifetime; may be NULL). */
char **hola_profile_list(const char *project_root, const char **default_name);
void hola_profile_list_free(char **names);

/* The profile the remote decider uses: HOLA_DECISION_PROFILE, else the top-level
 * "decision" key of profiles.json (project, else user), else "qwen-decision".
 * Caller frees. */
char *hola_profile_decision_name(const char *project_root);

#endif
