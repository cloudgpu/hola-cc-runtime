/*
 * hpl_budget.c — Hola Prompt Language (HPL) token budget management.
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
#include "hola/hpl_budget.h"
#include "hola/token_estimator.h"
#include <stdio.h>
#include <string.h>

#define HPL_BUDGET_SMALL_CONTEXT_MAX 8192

void hpl_budget_allocation_default(hpl_budget_allocation_t *a) {
    if (!a) return;
    a->tier0_pct = 0.15;
    a->tier1_pct = 0.45;
    a->tier1_graph_pct = 0.10;
    a->tier1_context_pct = 0.15;
    a->tier1_files_pct = 0.20;
    a->tier2_pct = 0.10;
    a->conversation_pct = 0.30;
}

void hpl_budget_allocation_small_context(hpl_budget_allocation_t *a) {
    if (!a) return;
    a->tier0_pct = 0.20;
    a->tier1_pct = 0.20;
    a->tier1_graph_pct = 0.05;
    a->tier1_context_pct = 0.05;
    a->tier1_files_pct = 0.10;
    a->tier2_pct = 0.10;
    a->conversation_pct = 0.50;
}

hpl_budget_t hpl_budget_compute(unsigned context_window,
                                unsigned reserved_output,
                                unsigned conversation_tokens,
                                unsigned tier0_tokens,
                                unsigned tier1_graph_tokens,
                                unsigned tier2_tokens) {
    hpl_budget_t b;
    memset(&b, 0, sizeof(b));

    b.max_context = context_window;
    b.reserved_output = reserved_output;
    b.tier0_tokens = tier0_tokens;
    b.tier1_graph_tokens = tier1_graph_tokens;
    b.tier2_tokens = tier2_tokens;
    b.conversation_tokens = conversation_tokens;

    if (context_window > reserved_output)
        b.available_input = context_window - reserved_output;
    else
        b.available_input = 0;

    unsigned used = b.available_input;
    unsigned sub[] = { tier0_tokens, tier1_graph_tokens,
                       tier2_tokens, conversation_tokens };
    for (size_t i = 0; i < sizeof(sub) / sizeof(sub[0]); i++) {
        if (sub[i] >= used) { used = 0; break; }
        used -= sub[i];
    }
    b.remaining_for_files = used;
    return b;
}

unsigned hpl_budget_max_for_files(const hpl_budget_t *budget) {
    if (!budget) return 0;
    return budget->remaining_for_files;
}

bool hpl_budget_is_small_context(unsigned context_window) {
    return context_window <= HPL_BUDGET_SMALL_CONTEXT_MAX;
}

unsigned hpl_budget_estimate_tokens(const char *text) {
    return hola_estimate_tokens(text);
}

void hpl_budget_print(const hpl_budget_t *budget, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    if (!budget) { snprintf(out, out_size, "(null budget)"); return; }
    snprintf(out, out_size,
             "max_context=%u reserved_output=%u available_input=%u "
             "tier0=%u tier1=%u tier1_graph=%u tier2=%u "
             "conversation=%u remaining_for_files=%u",
             budget->max_context,
             budget->reserved_output,
             budget->available_input,
             budget->tier0_tokens,
             budget->tier1_tokens,
             budget->tier1_graph_tokens,
             budget->tier2_tokens,
             budget->conversation_tokens,
             budget->remaining_for_files);
}