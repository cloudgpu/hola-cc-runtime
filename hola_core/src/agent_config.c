/*
 * agent_config.c — Configuration defaults and helpers.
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
 * agent_config.c — Configuration defaults and helpers.
 */

#include "hola/agent_config.h"
#include "hola/retry_engine.h"
#include <stdlib.h>
#include <string.h>
#include "hola/env.h"
#include "hola/str.h"
#include "hola/tool_registry.h"

/* Token-efficient mode is deliberately default-on.  It only changes request
 * shaping defaults; profiles and the explicit environment overrides below
 * still win.  Set HOLA_TOKEN_EFFICIENT=0 to recover the legacy wide-context
 * behaviour while comparing regressions. */
static float env_float_range(const char *name, float fallback,
                             float min_value, float max_value) {
    const char *v = getenv(name);
    if (!v || !*v) return fallback;
    char *end = NULL;
    float n = strtof(v, &end);
    if (end == v || *end != '\0' || n < min_value || n > max_value)
        return fallback;
    return n;
}

hola_agent_config_t *hola_agent_config_default(void) {
    hola_agent_config_t *cfg = calloc(1, sizeof(*cfg));
    if (!cfg) return NULL;

    const bool token_efficient = hola_env_bool("HOLA_TOKEN_EFFICIENT", true);

    cfg->temperature = 0.7f;
    cfg->max_tokens = 8192;
    const char *max_tokens_env = getenv("HOLA_MAX_TOKENS");
    if (max_tokens_env && *max_tokens_env) {
        int val = atoi(max_tokens_env);
        if (val > 0) cfg->max_tokens = (unsigned)val;
    }
    cfg->max_turns = 100;  /* 0 means unlimited */
    cfg->streaming = true;
    cfg->tools_enabled = true;
    cfg->tool_call_parser = HOLA_TOOL_CALL_PARSER_OPENAI;
    cfg->disable_thinking = false;
    cfg->prompt_cache_key = false;

    /* Compress late: a run is only summarised once it nears the model's own
     * window (80%, so the summariser call still fits). The old 12% trigger
     * compacted a 128k model at ~15k tokens and discarded detail the model
     * had room to keep. Request/history budgets scale with the same window. */
    cfg->compression_enabled = true;
    cfg->compression_threshold_percent = token_efficient ? 0.80f : 0.50f;
    cfg->compression_minimum_tokens = token_efficient ? 16000 : 64000;
    cfg->max_compression_attempts = 3;
    cfg->compression_threshold_percent = env_float_range(
        "HOLA_COMPRESSION_THRESHOLD_PERCENT",
        cfg->compression_threshold_percent, 0.01f, 1.0f);
    cfg->compression_minimum_tokens = hola_env_uint_positive(
        "HOLA_COMPRESSION_MINIMUM_TOKENS",
        cfg->compression_minimum_tokens);

    /* Coding agents routinely run frontier requests and tool jobs that take
     * minutes. Keep these as generous safety ceilings, not latency targets.
     * Streaming uses an inactivity timeout, so active responses are unaffected. */
    cfg->api_timeout = hola_env_uint_positive("HOLA_API_TIMEOUT_SECONDS", 1800);
    cfg->stream_read_timeout = hola_env_uint_positive("HOLA_STREAM_READ_TIMEOUT_SECONDS", 300);
    cfg->allow_sudo = false;
    cfg->allow_network = true;
    cfg->require_approval_for_writes = false;
    cfg->require_approval_for_medium_risk = false;
    cfg->require_approval_for_high_risk = false;
    cfg->block_dangerous = true;
    cfg->plan_mode = false;
    cfg->include_active_plan = false;
    cfg->command_timeout_ms = hola_env_uint_positive("HOLA_COMMAND_TIMEOUT_MS", 30u * 60u * 1000u);

    /* Tool output is one of the fastest-growing parts of an agent transcript.
     * Keep enough for useful compiler/test diagnostics while avoiding a single
     * command result injecting ~128 KiB into every following provider call. */
    cfg->command_max_output_bytes = token_efficient ? 48 * 1024 : 128 * 1024;
    cfg->command_max_output_bytes = (size_t)hola_env_uint_positive(
        "HOLA_COMMAND_MAX_OUTPUT_BYTES",
        (unsigned)cfg->command_max_output_bytes);

    cfg->confine_to_project_root = false;
    cfg->acceptable_completion_effects = HOLA_EFFECT_MASK(HOLA_TOOL_EFFECT_PROJECT_WRITE);
    cfg->convergence_policy = hola_convergence_policy_default();

    /* The convergence layer ranks tools and caps how many schemas are sent
     * (a request-size gate). The ranked set is frozen after the first build so
     * the tool list, which sits ahead of the messages, never changes the
     * cached prompt prefix mid-run. */
    if (token_efficient) {
        cfg->convergence_policy.dynamic_tool_filtering = true;
        /* The tool list precedes the messages in every provider request, so a
         * list that changes between turns invalidates the cached prefix of the
         * whole conversation. Freeze it after the first build. */
        cfg->convergence_policy.stable_tool_selection = true;
        cfg->convergence_policy.max_visible_tools = 24;
        cfg->convergence_policy.max_discovery_turns = 2;
        cfg->convergence_policy.allow_all_tools_when_relevant = false;
    }
    cfg->convergence_policy.dynamic_tool_filtering = hola_env_bool(
        "HOLA_DYNAMIC_TOOL_FILTERING",
        cfg->convergence_policy.dynamic_tool_filtering);
    cfg->convergence_policy.stable_tool_selection = hola_env_bool(
        "HOLA_STABLE_TOOL_SELECTION",
        cfg->convergence_policy.stable_tool_selection);
    cfg->convergence_policy.max_visible_tools = hola_env_uint_positive(
        "HOLA_MAX_VISIBLE_TOOLS",
        cfg->convergence_policy.max_visible_tools);
    cfg->convergence_policy.max_discovery_turns = hola_env_uint_positive(
        "HOLA_MAX_DISCOVERY_TURNS",
        cfg->convergence_policy.max_discovery_turns);
    cfg->convergence_policy.allow_all_tools_when_relevant = hola_env_bool(
        "HOLA_ALLOW_ALL_RELEVANT_TOOLS",
        cfg->convergence_policy.allow_all_tools_when_relevant);
    /* Explicit read-only/reporting tasks can opt out of the coding default
     * that insists on a completing write.  The benchmark harness uses this
     * only when the user's task explicitly says not to modify/fix anything. */
    cfg->convergence_policy.require_completing_action = hola_env_bool(
        "HOLA_REQUIRE_COMPLETING_ACTION",
        cfg->convergence_policy.require_completing_action);

    cfg->final_response_sentinel = strdup("FINAL_RESPONSE");
    cfg->final_response_sentinel_preempts_tools = true;
    cfg->base_url = strdup("https://api.openai.com/v1");
    cfg->model = strdup("gpt-4o-mini");
    cfg->system_prompt = strdup(
        "You are Hola, a helpful AI assistant. "
        "Use available tools when they help answer the user's question."
    );
    cfg->db_path = strdup("hola.db");
    cfg->session_source = strdup("cli");
    return cfg;
}

void hola_agent_config_clear(hola_agent_config_t *cfg) {
    if (!cfg) return;
    free(cfg->provider_name);     cfg->provider_name = NULL;
    free(cfg->model);             cfg->model = NULL;
    free(cfg->base_url);          cfg->base_url = NULL;
    free(cfg->api_key);           cfg->api_key = NULL;
    free(cfg->extra_body);        cfg->extra_body = NULL;
    free(cfg->api_mode);          cfg->api_mode = NULL;
    free(cfg->system_prompt);     cfg->system_prompt = NULL;
    free(cfg->system_prompt_append); cfg->system_prompt_append = NULL;
    free(cfg->session_source);    cfg->session_source = NULL;
    free(cfg->db_path);           cfg->db_path = NULL;
    free(cfg->soul_md_path);      cfg->soul_md_path = NULL;
    free(cfg->project_root);      cfg->project_root = NULL;
    free(cfg->final_response_sentinel); cfg->final_response_sentinel = NULL;
    if (cfg->enabled_toolsets) {
        for (char **p = cfg->enabled_toolsets; *p; p++) free(*p);
        free(cfg->enabled_toolsets);
        cfg->enabled_toolsets = NULL;
    }
    if (cfg->disabled_toolsets) {
        for (char **p = cfg->disabled_toolsets; *p; p++) free(*p);
        free(cfg->disabled_toolsets);
        cfg->disabled_toolsets = NULL;
    }
    hola_str_array_free(cfg->pinned_toolsets);
    cfg->pinned_toolsets = NULL;
    hola_failover_chain_free(cfg->fallback_chain);
    cfg->fallback_chain = NULL;
    hola_skills_free(cfg->skills);
    cfg->skills = NULL;
    free(cfg->trace_dir);
    cfg->trace_dir = NULL;
    if (cfg->workers) {
        for (char **p = cfg->workers; *p; p++) free(*p);
        free(cfg->workers);
        cfg->workers = NULL;
    }
    free(cfg->agent_role);           cfg->agent_role = NULL;
    free(cfg->delegate_default_mode); cfg->delegate_default_mode = NULL;
}

void hola_agent_config_free(hola_agent_config_t *cfg) {
    hola_agent_config_clear(cfg);
    free(cfg);
}

hola_agent_config_t *hola_agent_config_dup(const hola_agent_config_t *src) {
    if (!src) return NULL;
    hola_agent_config_t *cfg = hola_agent_config_default();
#define DUPF(f) if (src->f) { free(cfg->f); cfg->f = strdup(src->f); }
    DUPF(provider_name); DUPF(model); DUPF(base_url); DUPF(api_key);
    DUPF(api_mode); DUPF(system_prompt); DUPF(system_prompt_append); DUPF(session_source); DUPF(db_path);
    DUPF(soul_md_path);
#undef DUPF
    cfg->temperature = src->temperature;
    cfg->max_tokens = src->max_tokens;
    cfg->max_turns = src->max_turns;
    cfg->streaming = src->streaming;
    cfg->tools_enabled = src->tools_enabled;
    cfg->tool_call_parser = src->tool_call_parser;
    cfg->disable_thinking = src->disable_thinking;
    cfg->prompt_cache_key = src->prompt_cache_key;
    cfg->custom_persona = src->custom_persona;
    cfg->extra_body = src->extra_body ? strdup(src->extra_body) : NULL;
    cfg->requests_per_minute = src->requests_per_minute;
    cfg->rate_limit_max_wait_s = src->rate_limit_max_wait_s;
    cfg->context_length = src->context_length;
    cfg->request_token_budget = src->request_token_budget;
    cfg->compression_enabled = src->compression_enabled;
    cfg->use_hpl_prompt = src->use_hpl_prompt;
    cfg->compression_threshold_percent = src->compression_threshold_percent;
    cfg->compression_minimum_tokens = src->compression_minimum_tokens;
    cfg->max_compression_attempts = src->max_compression_attempts;
    cfg->api_timeout = src->api_timeout;
    cfg->stream_read_timeout = src->stream_read_timeout;
    cfg->allow_sudo = src->allow_sudo;
    cfg->allow_network = src->allow_network;
    cfg->require_approval_for_writes = src->require_approval_for_writes;
    cfg->require_approval_for_medium_risk = src->require_approval_for_medium_risk;
    cfg->require_approval_for_high_risk = src->require_approval_for_high_risk;
    cfg->block_dangerous = src->block_dangerous;
    cfg->plan_mode = src->plan_mode;
    cfg->include_active_plan = src->include_active_plan;
    cfg->command_timeout_ms = src->command_timeout_ms;
    cfg->command_max_output_bytes = src->command_max_output_bytes;
    cfg->enabled_toolsets = hola_str_array_dup((const char *const *)src->enabled_toolsets);
    cfg->disabled_toolsets = hola_str_array_dup((const char *const *)src->disabled_toolsets);
    cfg->pinned_toolsets = hola_str_array_dup((const char *const *)src->pinned_toolsets);
    cfg->skills = hola_skills_ref(src->skills);
    cfg->knowledge_graph = src->knowledge_graph; /* borrowed, not owned */
    cfg->prompt_engines = src->prompt_engines; /* borrowed, not owned */
    cfg->project_root = src->project_root ? strdup(src->project_root) : NULL;
    cfg->confine_to_project_root = src->confine_to_project_root;
    cfg->skip_context_files = src->skip_context_files;
    cfg->acceptable_completion_effects = src->acceptable_completion_effects;
    cfg->convergence_policy = src->convergence_policy;
    if (src->final_response_sentinel) {
        free(cfg->final_response_sentinel);
        cfg->final_response_sentinel = strdup(src->final_response_sentinel);
    }
    cfg->final_response_sentinel_preempts_tools = src->final_response_sentinel_preempts_tools;
    if (src->trace_dir) {
        free(cfg->trace_dir);
        cfg->trace_dir = strdup(src->trace_dir);
    }
    cfg->workers = hola_str_array_dup((const char *const *)src->workers);
    cfg->agent_role = src->agent_role ? strdup(src->agent_role) : NULL;
    cfg->delegate_max_turns = src->delegate_max_turns;
    cfg->delegate_max_tokens = src->delegate_max_tokens;
    cfg->delegate_default_mode = src->delegate_default_mode ? strdup(src->delegate_default_mode) : NULL;
    return cfg;
}

static int expand_disabled_family(hola_agent_config_t *cfg, hola_tool_registry_t *reg,
                                  const char *family, const char *keep_on) {
    hola_str_array_remove(cfg->disabled_toolsets, family);
    if (!reg) return 0;
    size_t n = 0;
    hola_tool_entry_t **snap = hola_tool_registry_snapshot(reg, &n);
    int rc = 0;
    for (size_t i = 0; snap && i < n && rc == 0; i++) {
        const char *ts = snap[i]->toolset;
        if (!ts || strcmp(ts, keep_on) == 0 ||
            hola_toolset_allowed(ts, NULL, (const char *[]){ family, NULL })) continue;
        rc = hola_str_array_add(&cfg->disabled_toolsets, ts);
    }
    hola_tool_registry_snapshot_free(snap);
    return rc;
}

int hola_agent_config_set_toolset_enabled(hola_agent_config_t *cfg, hola_tool_registry_t *reg,
                                          const char *toolset, bool enabled) {
    if (!cfg || !toolset || !*toolset) return -1;
    if (!enabled) {
        hola_str_array_remove(cfg->pinned_toolsets, toolset);
        return hola_str_array_add(&cfg->disabled_toolsets, toolset);
    }
    hola_str_array_remove(cfg->disabled_toolsets, toolset);
    for (size_t i = 0; cfg->disabled_toolsets && cfg->disabled_toolsets[i]; ) {
        if (!hola_toolset_allowed(toolset, NULL, (const char *[]){ cfg->disabled_toolsets[i], NULL })) {
            char *family = strdup(cfg->disabled_toolsets[i]);
            if (!family) return -1;
            int rc = expand_disabled_family(cfg, reg, family, toolset);
            free(family);
            if (rc != 0) return rc;
            i = 0;
            continue;
        }
        i++;
    }
    if (cfg->enabled_toolsets &&
        !hola_toolset_allowed(toolset, (const char **)cfg->enabled_toolsets, NULL) &&
        hola_str_array_add(&cfg->enabled_toolsets, toolset) != 0)
        return -1;
    return hola_str_array_add(&cfg->pinned_toolsets, toolset);
}

bool hola_agent_loop_active(void) {
    const char *v = hola_env_get("HOLA_LOOP");
    return v && strcmp(v, "agent") == 0;
}

void hola_agent_loop_env_defaults(void) {
    static const char *const defaults[][2] = {
        { "HOLA_TOKEN_EFFICIENT", "0" },
        { "HOLA_HPL_FRAME", "0" },
        { "HOLA_REPEAT_STUBS", "0" },
        { "HOLA_READ_DELTA", "0" },
        { "HOLA_ADAPTIVE_TOOLS", "0" },
        { "HOLA_ADAPTIVE_REASONING", "0" },
        { "HOLA_AUTO_PLAN", "0" },
        { "HOLA_CONTEXT_SEARCH", "0" },
        { "HOLA_LOCAL16G_DISABLE", "1" },
    };
    if (!hola_agent_loop_active()) return;
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
        hola_env_set_default(defaults[i][0], defaults[i][1]);
}

void hola_agent_loop_apply(hola_agent_config_t *cfg) {
    if (!cfg || !hola_agent_loop_active()) return;
    cfg->convergence_policy.mode = HOLA_CONVERGENCE_OFF;
}
