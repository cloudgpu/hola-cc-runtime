/*
 * agent.h — The AIAgent orchestrator.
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
 * agent.h — The AIAgent orchestrator.
 *
 * Port of run_agent.py AIAgent class.
 */

#ifndef HOLA_AGENT_H
#define HOLA_AGENT_H

#include "agent_config.h"
#include "agent_callbacks.h"
#include "provider.h"
#include "tool_registry.h"
#include "session_db.h"
#include "message.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Agent handle                                                       */
/* ------------------------------------------------------------------ */

typedef struct hola_agent hola_agent_t;

/**
 * Create an agent. Config is deep-copied.
 */
hola_agent_t *hola_agent_create(const hola_agent_config_t *cfg,
                                    hola_tool_registry_t *registry,
                                    hola_provider_t *provider,
                                    hola_session_db_t *session_db);

void hola_agent_destroy(hola_agent_t *agent);

/**
 * Reset conversation state (keeps config / provider / session).
 */
void hola_agent_reset(hola_agent_t *agent);

/**
 * Replace the system prompt and invalidate cache.
 */
void hola_agent_set_system_prompt(hola_agent_t *agent,
                                    const char *system_prompt);

void hola_agent_set_trace_dir(hola_agent_t *agent, const char *trace_dir);

/**
 * Load a previous session's messages from the session_db and replace the
 * agent's conversation state. Returns 0 on success.
 */
int hola_agent_load_session(hola_agent_t *agent, const char *session_id);

/**
 * Return the agent's current session id. The pointer is owned by the agent
 * and remains valid until the agent is destroyed.
 */
const char *hola_agent_session_id(const hola_agent_t *agent);

/**
 * The id of the chat: the session id it started with (or was loaded as). Unlike
 * hola_agent_session_id() it stays the same when context compression rotates the
 * session, so per-chat state such as the task plan is keyed by it.
 */
const char *hola_agent_chat_id(const hola_agent_t *agent);

/**
 * Run one user turn through the full agent loop.
 *
 * @param agent      Agent handle.
 * @param user_input The user's message text.
 * @param callbacks  Optional observation hooks (may be NULL).
 * @param userdata   Passed through to callbacks.
 * @param out_result Filled with the final assistant text. Caller frees.
 *
 * @return 0 on success, non-zero on fatal error.
 */
int hola_agent_run(hola_agent_t *agent,
                     const char *user_input,
                     const hola_agent_callbacks_t *callbacks,
                     void *userdata,
                     char **out_result);

/**
 * Like hola_agent_run(), but the user message also carries images (see
 * hola_message_add_image()). The images are borrowed: they are copied, and
 * the caller keeps ownership. They are validated before anything runs; when
 * one is refused the function returns -1 and no turn starts.
 */
int hola_agent_run_with_images(hola_agent_t *agent,
                               const char *user_input,
                               const hola_image_t *images,
                               size_t image_count,
                               const hola_agent_callbacks_t *callbacks,
                               void *userdata,
                               char **out_result);

/* Return codes of hola_agent_run() and hola_agent_run_with_images():
 *   0                        completed. A text reply with no tool calls ends
 *                            the run; the reply is the result text.
 *   HOLA_AGENT_RUN_STOPPED   stopped by a limit (turn limit, token budget,
 *                            repeated or invalid tool calls, repeated empty
 *                            replies). The result text is the model's last
 *                            words plus "Stopped: <reason>.". Not an error.
 *   -1                       error (provider failure, refused images, ...).
 * hola-coder exits 0, 2 and 1 for these. */
#define HOLA_AGENT_RUN_STOPPED 2

/* What the most recent run did, for a one-line end-of-run summary. The
 * pointers are owned by the agent and valid until the next run starts. */
typedef struct hola_run_summary {
    unsigned files_changed;             /* named files written plus unnamed writes */
    const char *const *changed_paths;   /* named files, first-write order */
    unsigned changed_path_count;
    unsigned commands;                  /* shell commands the run ran */
    unsigned commands_failed;           /* of those: errored or exited non-zero */
    unsigned plan_tasks;                /* tasks in the plan the run used; 0 = none */
    unsigned plan_done;
    const char *plan_next;              /* first open plan task, or NULL */
} hola_run_summary_t;

/* Fill *out from the most recent run. */
void hola_agent_run_summary(const hola_agent_t *agent, hola_run_summary_t *out);

/* One line such as "files changed: 2 (src/index.css, .gitignore) · commands: 5
 * (1 failed) · plan: 3/3 done". Parts with nothing to report are left out.
 * Returns NULL when the run did nothing to report. Caller frees. */
char *hola_run_summary_line(const hola_run_summary_t *summary);

/* The user-facing text of a run refused for image input. */
#define HOLA_AGENT_IMAGES_REFUSED_TEXT \
    "This model cannot read images. Pick a vision model or remove the image."

/**
 * True when the most recent run stopped because the provider refused image
 * input (HOLA_ERR_IMAGES_UNSUPPORTED). The run's result text is then a user-facing
 * explanation, and the run returned -1.
 */
bool hola_agent_images_refused(const hola_agent_t *agent);

/* Queue an image (from a read_file tool result) to be sent as an image part
 * on the next user message. mime/data_b64 are copied. Returns 0 on success,
 * non-zero on allocation failure or when the message image limits would be
 * exceeded (validated with a scratch hola_message_add_image). */
int hola_agent_queue_image(hola_agent_t *agent, const char *mime,
                           const char *data_b64);

/**
 * Interrupt a running agent loop (thread-safe).
 */
void hola_agent_interrupt(hola_agent_t *agent);

/**
 * Check if the agent was interrupted.
 */
bool hola_agent_was_interrupted(const hola_agent_t *agent);

/**
 * Return a pointer to the agent's configuration.
 * The pointer is valid for the lifetime of the agent.
 */
const hola_agent_config_t *hola_agent_config(const hola_agent_t *agent);

/**
 * Change convergence enforcement for subsequent runs without rebuilding the
 * agent or losing its conversation.  Interactive frontends use this to keep
 * casual chat conversational while still enforcing action on project tasks.
 */
void hola_agent_set_convergence_mode(hola_agent_t *agent,
                                     hola_convergence_mode_t mode);
/* Interactive frontends only: a final reply that asks the user a question
 * (hola_response_asks_user) ends the run as a normal answer. Off by default. */
void hola_agent_set_allow_questions(hola_agent_t *agent, bool enabled);
int hola_agent_set_toolset_enabled(hola_agent_t *agent, const char *toolset, bool enabled);
typedef char **(*hola_tool_selector_fn)(const char *request, const cJSON *catalog, void *userdata);
void hola_agent_set_tool_selector(hola_agent_t *agent, hola_tool_selector_fn fn, void *userdata);
/* True when the most recent hola_agent_run() ended on such a question. */
bool hola_agent_last_turn_asked_user(const hola_agent_t *agent);

/* Heuristic: true when the reply is mainly a question for the user. Fenced code
 * blocks are ignored. True if the final non-empty line ends with '?', or at least
 * 2 of the last 25 non-empty lines do. Trailing spaces and markup (`*`, `_`, `)`,
 * quotes, backticks) are ignored. NULL or empty text is false. */
bool hola_response_asks_user(const char *text);

/* State captured from the most recent hola_agent_run() call.  All return
 * false if the agent handle is NULL. */
bool hola_agent_run_made_progress(const hola_agent_t *agent);
bool hola_agent_run_completed_action(const hola_agent_t *agent);

/* Token usage and provider-call count of the most recent hola_agent_run().
 * Any output pointer may be NULL. */
void hola_agent_run_usage(const hola_agent_t *agent, unsigned *prompt_tokens,
                          unsigned *completion_tokens, unsigned *turns);

/* Cached prompt tokens summed over the most recent hola_agent_run(). */
unsigned long hola_agent_run_cached_tokens(const hola_agent_t *agent);

/* True once any provider call of this agent carried cached-token fields, even when they were 0. A provider that never
 * reports caching leaves this false, so a prompt can leave the cache figure out instead of showing a misleading 0%. */
bool hola_agent_cache_reported(const hola_agent_t *agent);

/* Usage of the most recent provider call only (its prompt is the current context
 * size, unlike hola_agent_run_usage() which sums every call). Any pointer may be NULL. */
void hola_agent_last_call_usage(const hola_agent_t *agent, unsigned *prompt_tokens,
                                unsigned *completion_tokens, unsigned *cached_tokens);

/* The prompt-token ceiling one request is held to right now (a profile's request_token_budget,
 * HOLA_REQUEST_TOKEN_BUDGET, or the built-in default, never above the model's input window).
 * 0 when budgeting is off (HOLA_TOKEN_EFFICIENT=0). A prompt UI can show last-call usage against it. */
unsigned hola_agent_request_budget(const hola_agent_t *agent);

/* Read-only view of the agent's message chain (system message first).
 * Valid until the next call that mutates the agent. */
const hola_message_t *hola_agent_messages(const hola_agent_t *agent);
bool hola_agent_run_project_changed(const hola_agent_t *agent);
bool hola_agent_run_verification_required(const hola_agent_t *agent);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_AGENT_H */
