/*
 * agent_config.h — Agent configuration and runtime options.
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
 * agent_config.h — Agent configuration and runtime options.
 */

#ifndef HOLA_AGENT_CONFIG_H
#define HOLA_AGENT_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include "tool.h"
#include "retry_engine.h"
#include "skills.h"
#include "convergence.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hola_knowledge_graph hola_knowledge_graph_t;
typedef struct hola_prompt_engines hola_prompt_engines_t;

/* ------------------------------------------------------------------ */
/* Tool-call parser                                                   */
/* ------------------------------------------------------------------ */

/* Providers and local models emit tool calls in several formats.  The
 * OpenAI-compatible path populates response->tools directly, but local
 * models often put the call inside response content as XML or plain JSON.
 * This selector tells the agent loop which extractor to run. */
typedef enum hola_tool_call_parser {
    HOLA_TOOL_CALL_PARSER_OPENAI = 0, /* provider already parsed tool_calls */
    HOLA_TOOL_CALL_PARSER_XML,        /* <tool_call>{"name":...}</tool_call> */
    HOLA_TOOL_CALL_PARSER_JSON,       /* plain {"name":..., "arguments":...} */
    HOLA_TOOL_CALL_PARSER_HERMES,     /* Hermes-style JSON tool calls */
    HOLA_TOOL_CALL_PARSER_QWEN,       /* Qwen native <function=name> XML */
} hola_tool_call_parser_t;

/* ------------------------------------------------------------------ */
/* Agent config                                                       */
/* ------------------------------------------------------------------ */

typedef struct hola_agent_config {
    /* Primary provider */
    char *provider_name;
    char *model;
    char *base_url;
    char *api_key;
    char *api_mode;

    /* Generation */
    char *system_prompt;
    char *system_prompt_append; /* text appended to the end of the persona tier (--append-system-prompt) */
    float temperature;
    unsigned max_tokens;
    unsigned max_turns;          /* safety cap on tool iterations; 0 = unlimited */
    bool streaming;
    bool tools_enabled;

    /* Tool-call parser for models that emit calls inside response content. */
    hola_tool_call_parser_t tool_call_parser;

    /* Prompt-template switch for local Qwen-style reasoning models: when true,
     * inject <|think_off|> into the system prompt so a chat template that knows
     * the token suppresses its <think> block. It changes nothing in the request
     * and has no effect on other models. The API-level control is the profile's
     * reasoning_strength (see hola_reasoning_level_valid in provider.h). */
    bool disable_thinking;

    /* Model context window in tokens; 0 = ask the provider/capability table.
     * Request, history and compression budgets are derived from it. */
    unsigned context_length;
    /* Cap on prompt tokens (messages plus tool schemas) per request; 0 derives
     * it from the context window. HOLA_REQUEST_TOKEN_BUDGET overrides it. */
    unsigned request_token_budget;

    /* Tool control */
    char **enabled_toolsets;     /* NULL-terminated array of strings */
    char **disabled_toolsets;
    char **pinned_toolsets;

    /* Fallback chain */
    hola_failover_node_t *fallback_chain;

    /* Context compression.  Token-efficient defaults trigger around 12% of
     * the provider context with a 12k floor; HOLA_TOKEN_EFFICIENT=0 restores
     * the legacy 50% / 64k behaviour. */
    bool compression_enabled;
    float compression_threshold_percent;
    unsigned compression_minimum_tokens;
    unsigned max_compression_attempts;   /* default 3 */

    /* Session */
    char *session_source;        /* "cli", "api", etc. */
    char *db_path;               /* SQLite path */

    /* Task completion policy: which tool effects can satisfy the request when
     * a tool is marked counts_as_completion.  Coding tasks default to
     * PROJECT_WRITE; applications may widen this for skill/external tasks. */
    hola_tool_effect_mask_t acceptable_completion_effects;

    /* Profile-driven adaptive convergence policy. */
    hola_convergence_policy_t convergence_policy;

    /* Identity / prompt */
    char *soul_md_path;          /* path to SOUL.md, or NULL */
    bool custom_persona;         /* system_prompt is the caller's own persona (--system-prompt,
                                    HOLA_SYSTEM_PROMPT): SOUL.md and the default identity are left out */
    bool skip_context_files;
    bool use_hpl_prompt;         /* opt-in: compile prompts with HPL */

    /* Optional sentinel that forces the agent loop to stop.  Set to NULL to
     * disable.  When preempts_tools is true, a matching assistant message
     * stops even if the response also contains tool_calls. */
    char *final_response_sentinel;
    bool final_response_sentinel_preempts_tools;

    /* Timeouts (seconds) */
    unsigned api_timeout;
    unsigned stream_read_timeout;

    /* Planning */
    bool auto_plan;
    bool plan_mode;             /* CLI --plan: output a plan, do not execute */
    bool include_active_plan;   /* Inject project .hola/tasks active plan into prompt */

    /* Safety policy */
    bool allow_sudo;
    bool allow_network;
    bool require_approval_for_writes;
    bool require_approval_for_medium_risk;
    bool require_approval_for_high_risk;
    bool block_dangerous;
    unsigned command_timeout_ms;
    size_t command_max_output_bytes;

    /* Project confinement */
    char *project_root;
    bool confine_to_project_root;

    /* Active skill collection (freed by hola_agent_config_clear/free) */
    hola_skills_t *skills;

    /* Optional project knowledge graph, rendered into the HPL prompt's
     * graph tier when use_hpl_prompt is set (see hola_prompt_build_hpl).
     * Borrowed: the caller (e.g. hola-coder's main()) owns the graph's
     * lifetime and must outlive every agent created from this config.
     * NOT freed by hola_agent_config_clear/free/dup. */
    hola_knowledge_graph_t *knowledge_graph;

    /* Optional ADK-pluggable prompt-engine registry (image/video/foto-kit
     * engine profiles + task-expansion tool hints), used by
     * hola_prompt_engine_build() for TASK/IMAGE/VIDEO/FOTO_KIT kinds.
     * Borrowed: the caller owns its lifetime and must outlive every agent
     * created from this config. NOT freed by
     * hola_agent_config_clear/free/dup. */
    hola_prompt_engines_t *prompt_engines;

    char *trace_dir;

    /* Master/worker delegation (see hola/subagent.h). All optional: with
     * `workers` NULL the agent behaves exactly as before - no delegate
     * tools, no prompt trailer. */
    char **workers;              /* NULL-terminated worker profile names; [0] is default */
    char *agent_role;            /* "worker" marks a profile meant to be delegated to */
    unsigned delegate_max_turns; /* per-worker turn cap, 0 = worker profile default */
    unsigned delegate_max_tokens;/* per-worker prompt+completion budget, 0 = none */
    char *delegate_default_mode; /* "explore" | "edit" | "test"; NULL = edit */

    /* Send a per-session prompt_cache_key on OpenAI-compatible requests.
     * Off by default; HOLA_PROMPT_CACHE_KEY=0|1 overrides this at run time. */
    bool prompt_cache_key;

    /* JSON object (text) merged into every OpenAI-compatible request body,
     * from the profile's extra_body; its keys win over the ones Hola sets. */
    char *extra_body;

    /* Provider rate control (profile "rate_limit"): at most requests_per_minute
     * model calls per minute across every process using the same endpoint and
     * key (0 = no pacing; HOLA_REQUESTS_PER_MINUTE overrides), and how long a
     * rate-limited (429) call keeps waiting and retrying before the run fails. */
    unsigned requests_per_minute;
    unsigned rate_limit_max_wait_s;    /* 0 = default 300 */
} hola_agent_config_t;

hola_agent_config_t *hola_agent_config_default(void);
void hola_agent_config_free(hola_agent_config_t *cfg);

/* Free contents only (struct itself is caller-managed, e.g. embedded) */
void hola_agent_config_clear(hola_agent_config_t *cfg);

/* Deep copy */
hola_agent_config_t *hola_agent_config_dup(const hola_agent_config_t *cfg);

bool hola_agent_loop_active(void);
void hola_agent_loop_env_defaults(void);
void hola_agent_loop_apply(hola_agent_config_t *cfg);

struct hola_tool_registry;
int hola_agent_config_set_toolset_enabled(hola_agent_config_t *cfg,
                                          struct hola_tool_registry *reg,
                                          const char *toolset, bool enabled);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_AGENT_CONFIG_H */
