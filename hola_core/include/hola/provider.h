/*
 * provider.h — Provider vtable abstraction.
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
 * provider.h — Provider vtable abstraction.
 *
 * Port of hola_cli/runtime_provider.py api_mode dispatch.
 */

#ifndef HOLA_PROVIDER_H
#define HOLA_PROVIDER_H

#include "message.h"
#include <signal.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Provider vtable                                                    */
/* ------------------------------------------------------------------ */

typedef struct hola_provider hola_provider_t;
typedef struct hola_provider_capabilities hola_provider_capabilities_t;

typedef struct hola_provider_vtable {
    /**
     * Send a chat request. Returns 0 on success.
     * The provider must fill *out_resp with a complete response.
     */
    int (*chat)(hola_provider_t *provider,
                const char *model,
                const hola_message_t *messages,
                const cJSON *tools,
                float temperature,
                unsigned max_tokens,
                hola_response_t **out_resp);

    /**
     * Streaming chat. Accumulates into *out_resp and fires callbacks.
     * If callbacks are NULL, just accumulates silently.
     */
    int (*chat_stream)(hola_provider_t *provider,
                       const char *model,
                       const hola_message_t *messages,
                       const cJSON *tools,
                       float temperature,
                       unsigned max_tokens,
                       hola_response_t **out_resp,
                       void (*on_delta)(const char *text, void *ud),
                       void (*on_reasoning)(const char *text, void *ud),
                       void *userdata);

    /** Destroy provider-specific state. */
    void (*destroy)(hola_provider_t *provider);

    /** Return last HTTP status or 0. */
    long (*last_http_status)(const hola_provider_t *provider);

    /** Return last error string (never NULL, valid until next call). */
    const char *(*last_error)(const hola_provider_t *provider);

    /** Optional: fill provider-specific capabilities. May be NULL. */
    void (*capabilities)(hola_provider_t *provider,
                         hola_provider_capabilities_t *caps);
} hola_provider_vtable_t;

struct hola_provider {
    const hola_provider_vtable_t *vt;
    char *provider_name;
    char *model;
    char *base_url;
    char *api_key;
    unsigned stream_read_timeout; /* seconds; 0 means default */

    /* Optional: points at a caller-owned flag (e.g. hola_agent_t.interrupted)
     * that curl's transfer progress callback polls so an in-flight request
     * can be aborted (Ctrl-C) instead of running to completion/timeout.
     * NULL means "not cancellable" - request runs to normal completion. */
    const volatile sig_atomic_t *cancel_flag;

    /* Optional per-request reasoning level for OpenAI-compatible chat
     * (minimal, low, medium, high, xhigh, none). Set by the agent before each
     * call; NULL means "use the profile default" (HOLA_REASONING_STRENGTH).
     * Must point at a string that outlives the call (a literal). */
    const char *reasoning_effort;

    /* Optional prompt-cache routing key sent as `prompt_cache_key` on
     * chat.completions and Responses bodies. Set by the agent per step (a
     * per-session hash, never the raw id); NULL sends nothing. Must point at
     * a string that outlives the call. Ignored by Anthropic Messages. */
    const char *prompt_cache_key;

    /* Optional JSON object text merged into chat.completions and Responses
     * bodies (profile extra_body); its keys replace Hola's. Set by the agent;
     * must outlive the call. */
    const char *extra_body;

    const char *trace_path;
};

/* ------------------------------------------------------------------ */
/* Generic wrappers                                                   */
/* ------------------------------------------------------------------ */

static inline int hola_provider_chat(hola_provider_t *p,
                                       const char *model,
                                       const hola_message_t *msgs,
                                       const cJSON *tools,
                                       float temperature,
                                       unsigned max_tokens,
                                       hola_response_t **out) {
    return p && p->vt && p->vt->chat ? p->vt->chat(p, model, msgs, tools, temperature, max_tokens, out) : -1;
}

static inline int hola_provider_chat_stream(hola_provider_t *p,
                                              const char *model,
                                              const hola_message_t *msgs,
                                              const cJSON *tools,
                                              float temperature,
                                              unsigned max_tokens,
                                              hola_response_t **out,
                                              void (*on_delta)(const char*, void*),
                                              void (*on_reasoning)(const char*, void*),
                                              void *ud) {
    return p && p->vt && p->vt->chat_stream ? p->vt->chat_stream(p, model, msgs, tools, temperature, max_tokens, out, on_delta, on_reasoning, ud) : -1;
}

static inline void hola_provider_destroy(hola_provider_t *p) {
    if (p && p->vt && p->vt->destroy) p->vt->destroy(p);
}

static inline void hola_provider_set_stream_timeout(hola_provider_t *p,
                                                     unsigned seconds) {
    if (p) p->stream_read_timeout = seconds;
}

static inline void hola_provider_set_trace_path(hola_provider_t *p,
                                                const char *path) {
    if (p) p->trace_path = path;
}

/* Register the flag curl polls to abort an in-flight request early. Pass
 * the address of a volatile sig_atomic_t (not int: it is `long` on FreeBSD)
 * that the caller sets to non-zero (e.g. on SIGINT); pass NULL to make
 * requests non-cancellable
 * again. Safe to call at any time - takes effect on the next chat/
 * chat_stream call. */
static inline void hola_provider_set_cancel_flag(hola_provider_t *p,
                                                  const volatile sig_atomic_t *flag) {
    if (p) p->cancel_flag = flag;
}

static inline long hola_provider_last_http_status(const hola_provider_t *p) {
    return p && p->vt && p->vt->last_http_status ? p->vt->last_http_status(p) : 0;
}

static inline const char *hola_provider_last_error(const hola_provider_t *p) {
    return p && p->vt && p->vt->last_error ? p->vt->last_error(p) : "";
}

static inline void hola_provider_capabilities_query(
    hola_provider_t *p,
    hola_provider_capabilities_t *caps) {
    if (p && p->vt && p->vt->capabilities) p->vt->capabilities(p, caps);
}

/* ------------------------------------------------------------------ */
/* Factory                                                            */
/* ------------------------------------------------------------------ */

/**
 * Create a provider from config.
 * Detects api_mode from base_url if not specified.
 */
hola_provider_t *hola_provider_create(const char *provider_name,
                                          const char *model,
                                          const char *base_url,
                                          const char *api_key,
                                          const char *api_mode);

/**
 * Set the ChatGPT account ID on a provider (for Codex backend).
 * This is sent as the "ChatGPT-Account-ID" header with Responses API requests.
 * The provider must have been created with api_mode="codex" or "responses".
 */
void hola_provider_set_account_id(hola_provider_t *provider, const char *account_id);

/**
 * Which wire API this provider speaks, for display: "chat completions",
 * "responses" or "anthropic messages"; NULL for any other (e.g. local) provider.
 * The API is chosen by hola_provider_create() from api_mode / provider_name,
 * not guessed from the URL.
 */
const char *hola_provider_api_name(const hola_provider_t *provider);

/**
 * Validate a reasoning level (none, minimal, low, medium, high, xhigh) and
 * return the matching string literal, or NULL if `level` is not one of them.
 * This is the single list used by every API and by adaptive reasoning.
 */
const char *hola_reasoning_level_valid(const char *level);

/**
 * Build the Responses API "input" array from a message chain (system
 * messages are pulled out into *out_instructions instead, malloc'd -
 * caller frees; NULL if there were none). Tool results become
 * function_call_output items, assistant tool_calls become function_call
 * items; either half of a pair is dropped if its match isn't present
 * elsewhere in the chain, since Responses rejects the whole request with
 * "No tool call found for function call output with call_id ..." (or the
 * equivalent for an unanswered call) otherwise - which a context-
 * compression pass that trims messages by position, not by tool-call
 * grouping, can otherwise produce. Exposed (not just used internally by
 * the Responses/Codex request builder) so it's unit-testable in
 * isolation. Caller owns the returned array.
 */
cJSON *hola_provider_build_responses_input(const hola_message_t *messages,
                                           char **out_instructions);

/* Full request bodies for the Chat Completions and Anthropic Messages wire
 * formats, exposed so the serialization (including user image parts) can be
 * unit-tested without a network call. Caller owns the returned object. */
cJSON *hola_provider_build_chat_body(const char *model,
                                     const hola_message_t *messages,
                                     const cJSON *tools,
                                     float temperature,
                                     unsigned max_tokens,
                                     bool stream,
                                     bool cache_control,
                                     const char *reasoning_override);
cJSON *hola_provider_build_anthropic_body(const char *model,
                                          const hola_message_t *messages,
                                          const cJSON *tools,
                                          float temperature,
                                          unsigned max_tokens);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PROVIDER_H */
