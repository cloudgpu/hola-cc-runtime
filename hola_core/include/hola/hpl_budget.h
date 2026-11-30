/*
 * hpl_budget.h — Hola Prompt Language (HPL) token budget management.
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
 * hpl_budget.h — HPL token budget computation and allocation.
 *
 * Computes the input-token budget across the three HPL tiers and
 * adapts allocations for small-context models.
 * See design/prompt-lang.md §8.
 */

#ifndef HOLA_HPL_BUDGET_H
#define HOLA_HPL_BUDGET_H

#include <stdbool.h>
#include <stddef.h>

#include "hola/hpl_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    unsigned max_context;
    unsigned reserved_output;
    unsigned available_input;
    unsigned tier0_tokens;
    unsigned tier1_tokens;
    unsigned tier1_graph_tokens;
    unsigned tier2_tokens;
    unsigned conversation_tokens;
    unsigned remaining_for_files;
} hpl_budget_t;

typedef struct {
    double tier0_pct;
    double tier1_pct;
    double tier1_graph_pct;
    double tier1_context_pct;
    double tier1_files_pct;
    double tier2_pct;
    double conversation_pct;
} hpl_budget_allocation_t;

void hpl_budget_allocation_default(hpl_budget_allocation_t *a);
void hpl_budget_allocation_small_context(hpl_budget_allocation_t *a);

hpl_budget_t hpl_budget_compute(unsigned context_window,
                                unsigned reserved_output,
                                unsigned conversation_tokens,
                                unsigned tier0_tokens,
                                unsigned tier1_graph_tokens,
                                unsigned tier2_tokens);

unsigned hpl_budget_max_for_files(const hpl_budget_t *budget);
bool hpl_budget_is_small_context(unsigned context_window);
unsigned hpl_budget_estimate_tokens(const char *text);

void hpl_budget_print(const hpl_budget_t *budget, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HPL_BUDGET_H */