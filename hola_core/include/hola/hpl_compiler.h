/*
 * hpl_compiler.h — Hola Prompt Language (HPL) compiler.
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
 * hpl_compiler.h — Hola Prompt Language (HPL) compiler.
 *
 * Compiles user prompt + codebase context + tool registry into a
 * deterministic, cache-friendly text blob using the HPL section format
 * described in design/prompt-lang.md.
 *
 * Pipeline: COLLECT -> SCAN -> BUILD GRAPH -> DEDUPLICATE ->
 *           BUILD DICTIONARY -> COMPRESS -> HASH -> EMIT
 */

#ifndef HOLA_HPL_COMPILER_H
#define HOLA_HPL_COMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include "agent_config.h"
#include "tool_registry.h"
#include "knowledge_graph.h"
#include "project_memory.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Version                                                            */
/* ------------------------------------------------------------------ */

#define HOLA_HPL_VERSION "1.0.0"
#define HOLA_HPL_COMPILER_NAME "hola-prompt/1.0.0"

/* ------------------------------------------------------------------ */
/* Input                                                              */
/* ------------------------------------------------------------------ */

/**
 * A referenced file — one the user mentioned or the agent read via tools.
 */
typedef struct hola_prompt_file {
    const char *path;      /* file path (relative to project root preferred) */
    const char *content;   /* file content; may be NULL (read from disk)     */
    int start_line;        /* 0 = full file                                  */
    int end_line;          /* 0 = full file                                  */
} hola_prompt_file_t;

/**
 * All inputs to the HPL compiler.
 */
typedef struct hola_prompt_input {
    /* User input — the raw request text */
    const char *user_prompt;

    /* Agent config — identity, model, provider, tools, budget */
    const hola_agent_config_t *config;

    /* Tool registry — for building the tools section */
    const hola_tool_registry_t *registry;

    /* Referenced files — files read by tools or mentioned by user */
    const hola_prompt_file_t *files;
    size_t file_count;

    /* Session info */
    const char *session_id;
    const char *model;
    const char *provider_name;

    /* Memory */
    const hola_project_memory_t *memory;

    /* Active plan text (may be NULL) */
    const char *plan_text;

    /* Knowledge graph — may be NULL on first turn, built incrementally */
    const hola_knowledge_graph_t *graph;
    unsigned graph_max_nodes;   /* 0 = default (512) */

    /* Budget directives */
    unsigned max_tokens;        /* 0 = no limit                          */
    bool strip_comments;        /* lossy: strip code comments             */
    bool minimal_mode;          /* emit only header+tools+task           */
} hola_prompt_input_t;

/* ------------------------------------------------------------------ */
/* Budget                                                             */
/* ------------------------------------------------------------------ */

typedef struct hola_prompt_budget {
    unsigned max_context;          /* model max context window              */
    unsigned reserved_output;      /* tokens reserved for completion        */
    unsigned available_input;     /* max_context - reserved_output         */
    unsigned tier0_tokens;        /* measured after compilation            */
    unsigned tier1_tokens;
    unsigned tier1_graph_tokens;  /* graph portion of tier1                */
    unsigned tier2_tokens;
    unsigned conversation_tokens;  /* prior turns in the session            */
    unsigned remaining_for_files; /* available - tier0 - tier2 - conv       */
} hola_prompt_budget_t;

/* ------------------------------------------------------------------ */
/* Tier assembly output                                               */
/* ------------------------------------------------------------------ */

typedef struct hola_prompt_tiers {
    char *tier0;   /* header + identity + env + dict + tools          */
    char *tier1;   /* graph + context + files                         */
    char *tier2;   /* memory + plan + session + task                  */
    char *full;    /* concatenation of all tiers in canonical order    */
    char tier0_hash[65];  /* SHA256 hex string (64 chars + NUL)        */
    char tier1_hash[65];
    hola_prompt_budget_t budget;
} hola_prompt_tiers_t;

/* ------------------------------------------------------------------ */
/* Provider adapter                                                   */
/* ------------------------------------------------------------------ */

typedef struct hola_prompt_adapter {
    const char *name;   /* "openai", "anthropic", "ollama", etc. */

    /* Convert HPL sections into provider message array. Caller cJSON_Delete(). */
    cJSON *(*build_messages)(const char *hpl_prompt,
                             const hola_prompt_tiers_t *tiers,
                             const cJSON *tools_json);

    /* Convert tool symbol table to provider tool schema. Caller cJSON_Delete(). */
    cJSON *(*build_tools)(const char *hpl_tools_section);

    /* Apply provider-specific cache breakpoints. */
    void (*apply_cache)(cJSON *messages, const hola_prompt_tiers_t *tiers);
} hola_prompt_adapter_t;

/* ------------------------------------------------------------------ */
/* Compiler API                                                       */
/* ------------------------------------------------------------------ */

/**
 * Compile a prompt from the given input using the HPL pipeline.
 *
 * Returns an allocated hola_prompt_tiers_t.  Caller must free with
 * hola_prompt_tiers_free().  Returns NULL on error (with error_msg set).
 *
 * @param input   Compiler inputs (borrows, does not own).
 * @param error_msg  Out: allocated error string on failure. Caller frees.
 *                   Set to NULL on success.
 * @return  Compiled tiers, or NULL on error.
 */
hola_prompt_tiers_t *hola_hpl_compile(const hola_prompt_input_t *input,
                                       char **error_msg);

/**
 * Free all strings and the struct itself.
 */
void hola_prompt_tiers_free(hola_prompt_tiers_t *tiers);

/**
 * Compute a SHA256 hex hash of the given text.
 * Writes 64 hex chars + NUL into out_hash (must be at least 65 bytes).
 */
void hola_hpl_sha256_hex(const char *text, char *out_hash);

/**
 * Estimate tokens for a text blob (uses hola_estimate_tokens internally).
 */
unsigned hola_hpl_estimate_tokens(const char *text);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HPL_COMPILER_H */