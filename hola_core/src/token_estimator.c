/*
 * token_estimator.c — Rough token counting.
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
 * token_estimator.c — Rough token counting.
 */

#include "hola/token_estimator.h"
#include <string.h>
#include <stdlib.h>

unsigned hola_estimate_tokens(const char *text) {
    if (!text) return 0;
    size_t len = strlen(text);
    return (unsigned)((len + HOLA_CHARS_PER_TOKEN - 1) / HOLA_CHARS_PER_TOKEN);
}

unsigned hola_estimate_message_tokens(const hola_message_t *msg) {
    if (!msg) return 0;
    unsigned n = HOLA_MSG_OVERHEAD_TOKENS;
    if (msg->content)
        n += hola_estimate_tokens(msg->content);
    /* images: flat cost, never estimated from the base64 payload */
    n += (unsigned)msg->image_count * HOLA_IMAGE_TOKEN_ESTIMATE;
    /* tool calls */
    for (hola_tool_call_t *tc = msg->tool_calls; tc; tc = tc->next) {
        n += HOLA_MSG_OVERHEAD_TOKENS;
        char *args = cJSON_PrintUnformatted(tc->arguments);
        if (args) {
            n += hola_estimate_tokens(args);
            free(args);
        }
    }
    return n;
}

unsigned hola_estimate_chain_tokens(const hola_message_t *head) {
    unsigned total = 0;
    for (const hola_message_t *m = head; m; m = m->next)
        total += hola_estimate_message_tokens(m);
    return total;
}

bool hola_prompt_candidate_saves_enough(const char *baseline,
                                        const char *candidate,
                                        unsigned min_savings_percent,
                                        unsigned *baseline_tokens,
                                        unsigned *candidate_tokens) {
    unsigned base = hola_estimate_tokens(baseline);
    unsigned cand = hola_estimate_tokens(candidate);
    if (baseline_tokens) *baseline_tokens = base;
    if (candidate_tokens) *candidate_tokens = cand;
    if (!baseline || !candidate || base == 0) return false;
    if (min_savings_percent > 100) min_savings_percent = 100;
    return (unsigned long long)cand * 100ULL <=
           (unsigned long long)base * (100U - min_savings_percent);
}

unsigned hola_compression_threshold(unsigned context_length,
                                       float threshold_percent,
                                       unsigned minimum_tokens) {
    unsigned t = (unsigned)(context_length * threshold_percent);
    if (t < minimum_tokens) t = minimum_tokens;
    unsigned ceiling = (unsigned)(context_length * 0.8f);
    if (context_length && t > ceiling) t = ceiling;
    return t;
}
