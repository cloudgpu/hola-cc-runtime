/*
 * token_estimator.h — Rough token counting.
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
 * token_estimator.h — Rough token counting.
 *
 * Port of agent/model_metadata.py + agent/context_compressor.py.
 */

#ifndef HOLA_TOKEN_ESTIMATOR_H
#define HOLA_TOKEN_ESTIMATOR_H

#include "message.h"
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOLA_CHARS_PER_TOKEN 4
/* Flat cost per attached image; the base64 payload is never estimated. */
#define HOLA_IMAGE_TOKEN_ESTIMATE 1000
#define HOLA_MSG_OVERHEAD_TOKENS 10

unsigned hola_estimate_tokens(const char *text);
unsigned hola_estimate_message_tokens(const hola_message_t *msg);
unsigned hola_estimate_chain_tokens(const hola_message_t *head);

/* True when candidate saves at least min_savings_percent vs baseline. */
bool hola_prompt_candidate_saves_enough(const char *baseline,
                                        const char *candidate,
                                        unsigned min_savings_percent,
                                        unsigned *baseline_tokens,
                                        unsigned *candidate_tokens);

/* Compute compression threshold from context length */
unsigned hola_compression_threshold(unsigned context_length,
                                       float threshold_percent,
                                       unsigned minimum_tokens);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_TOKEN_ESTIMATOR_H */
