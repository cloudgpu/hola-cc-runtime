/*
 * rag_optimizer.h — Token-budgeted RAG context selection.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
/**
 * rag_optimizer.h — Select, deduplicate and pack RAG results into a
 * small query-focused context block without an additional LLM call.
 *
 * The emitted text is intended to be volatile per-request context (for
 * example an HPL retrieval section), not persistent conversation history.
 */

#ifndef HOLA_RAG_OPTIMIZER_H
#define HOLA_RAG_OPTIMIZER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hola/rag.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    size_t candidate_limit;           /**< Query candidates before packing. */
    size_t max_results;               /**< Maximum excerpts to emit. */
    unsigned token_budget;            /**< Hard budget for complete output. */
    unsigned per_result_token_budget; /**< Maximum tokens per excerpt. */
    double min_score;                 /**< Drop results below this score. */
    double max_overlap;               /**< Drop result if token overlap exceeds this ratio. */
    bool include_ids;                 /**< Include compact source IDs in output. */
} hola_rag_optimize_options_t;

typedef struct {
    size_t candidates;
    size_t selected;
    unsigned raw_tokens;    /**< Full text tokens of eligible candidates. */
    unsigned output_tokens; /**< Tokens in the packed retrieval block. */
    unsigned saved_tokens;  /**< raw_tokens - output_tokens, clamped at zero. */
} hola_rag_optimize_stats_t;

/** Return conservative defaults for normal interactive agent use. */
hola_rag_optimize_options_t hola_rag_optimize_options_default(void);

/**
 * Query an index and emit a compact, query-focused retrieval section.
 *
 * Output is an allocated UTF-8 string owned by the caller. It is empty when
 * nothing meets the relevance/budget constraints. The function never uses an
 * LLM: selection, excerpting and deduplication are deterministic and local.
 */
hola_rag_status_t hola_rag_query_compact(
    const hola_rag_index_t *index,
    const char *query,
    const hola_rag_optimize_options_t *options,
    char **out_context,
    hola_rag_optimize_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_RAG_OPTIMIZER_H */
