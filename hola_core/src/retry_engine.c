/*
 * retry_engine.c — Backoff and failover.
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
 * retry_engine.c — Backoff and failover.
 */

#include "hola/retry_engine.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

unsigned hola_backoff_delay_ms(unsigned attempt,
                                  unsigned base_ms,
                                  unsigned max_ms) {
    unsigned delay = base_ms * (1u << attempt);
    if (delay > max_ms) delay = max_ms;
    /* Add jitter: 0%–50% extra */
    delay += (rand() % (delay / 2 + 1));
    return delay;
}

hola_failover_node_t *hola_failover_node_new(const char *provider,
                                                  const char *model,
                                                  const char *base_url,
                                                  const char *api_key,
                                                  const char *api_mode) {
    hola_failover_node_t *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    n->provider_name = provider ? strdup(provider) : NULL;
    n->model = model ? strdup(model) : NULL;
    n->base_url = base_url ? strdup(base_url) : NULL;
    n->api_key = api_key ? strdup(api_key) : NULL;
    n->api_mode = api_mode ? strdup(api_mode) : NULL;
    return n;
}

void hola_failover_node_free(hola_failover_node_t *node) {
    if (!node) return;
    free(node->provider_name);
    free(node->model);
    free(node->base_url);
    free(node->api_key);
    free(node->api_mode);
    free(node);
}

void hola_failover_chain_free(hola_failover_node_t *head) {
    while (head) {
        hola_failover_node_t *next = head->next;
        hola_failover_node_free(head);
        head = next;
    }
}

void hola_retry_state_init(hola_retry_state_t *rs,
                              unsigned max_retries,
                              unsigned max_compressions,
                              hola_failover_node_t *failover_chain) {
    memset(rs, 0, sizeof(*rs));
    rs->max_retries = max_retries;
    rs->max_compressions = max_compressions;
    rs->failover_chain = failover_chain;
    rs->current_failover = NULL;
    srand((unsigned)time(NULL));
}

bool hola_retry_state_advance(hola_retry_state_t *rs,
                                 hola_error_category_t err) {
    hola_recovery_action_t action = hola_recommend_recovery(err);

    /* An abort verdict (out of credits, a model that takes no images) cannot be cured by asking again. */
    if (action == HOLA_RECOVER_ABORT) return false;

    if (action == HOLA_RECOVER_COMPRESS) {
        if (rs->compression_attempt < rs->max_compressions) {
            rs->compression_attempt++;
            rs->attempt = 0; /* reset inner retries after compression */
            return true;
        }
    }

    if (rs->attempt < rs->max_retries) {
        rs->attempt++;
        return true;
    }

    /* Try failover */
    if (rs->current_failover == NULL) {
        rs->current_failover = rs->failover_chain;
    } else {
        rs->current_failover = rs->current_failover->next;
    }
    if (rs->current_failover) {
        rs->attempt = 0;
        rs->compression_attempt = 0;
        return true;
    }

    return false;
}
