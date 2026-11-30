/*
 * session_db.h — SQLite session persistence (v11 schema port).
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
 * session_db.h — SQLite session persistence (v11 schema port).
 *
 * Port of hola_state.py SessionDB.
 */

#ifndef HOLA_SESSION_DB_H
#define HOLA_SESSION_DB_H

#include "message.h"
#include <sqlite3.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Session handle                                                     */
/* ------------------------------------------------------------------ */

typedef struct hola_session_db hola_session_db_t;

/**
 * Open (or create) the session database.
 * `db_path` is the SQLite file. Pass ":memory:" for testing.
 */
hola_session_db_t *hola_session_db_open(const char *db_path);
void hola_session_db_close(hola_session_db_t *db);

/* ------------------------------------------------------------------ */
/* Session lifecycle                                                  */
/* ------------------------------------------------------------------ */

/**
 * Create a new session. `id` should be a UUID. `source` is "cli", "api", etc.
 */
int hola_session_db_create_session(hola_session_db_t *db,
                                     const char *id,
                                     const char *source,
                                     const char *model,
                                     const char *system_prompt);

int hola_session_db_end_session(hola_session_db_t *db,
                                  const char *id,
                                  const char *reason);

/**
 * Delete a session and all its messages from the database.
 * Used to clean up empty sessions created during auto-continue.
 */
int hola_session_db_delete_session(hola_session_db_t *db,
                                     const char *id);

/**
 * Remove empty placeholder sessions (message_count == 0, no messages, no parent)
 * from the database. Returns 0 on success.
 */
int hola_session_db_cleanup_empty_sessions(hola_session_db_t *db);

/**
 * Rotate session: end old session, create new one with parent link.
 * Used by context compression.
 */
int hola_session_db_rotate_session(hola_session_db_t *db,
                                      const char *old_id,
                                      const char *new_id,
                                      const char *reason);

/* Open runtime failure for this session. NULL clears it. The value is copied
 * when compression rotates the session. Caller frees the getter result. */
int hola_session_db_set_runtime_issue(hola_session_db_t *db,
                                      const char *session_id, const char *issue);
char *hola_session_db_get_runtime_issue(hola_session_db_t *db,
                                        const char *session_id);

/* ------------------------------------------------------------------ */
/* Messages                                                           */
/* ------------------------------------------------------------------ */

int hola_session_db_append_message(hola_session_db_t *db,
                                     const char *session_id,
                                     const hola_message_t *msg);

/**
 * Load messages for a session. Optionally walk parent_session_id chain
 * to stitch compression continuations.
 */
hola_message_t *hola_session_db_load_messages(hola_session_db_t *db,
                                                   const char *session_id,
                                                   bool include_ancestors);

/**
 * Load one chat (thread) that may span several stored sessions. Without
 * include_ancestors: the session and its descendants (parent_session_id links,
 * cycle-safe, master/worker sub-sessions excluded). With it: the whole tree the
 * session belongs to, climbing to its ancestors first, so a resumed session
 * gets every continuation. The set is capped at 201 sessions. Messages come
 * back in time order across the joined sessions. Caller frees with
 * hola_message_chain_free().
 */
hola_message_t *hola_session_db_load_thread_messages(hola_session_db_t *db,
                                                     const char *session_id,
                                                     bool include_ancestors);

/**
 * Replace all messages for a session (atomic delete+reinsert).
 */
int hola_session_db_replace_messages(hola_session_db_t *db,
                                        const char *session_id,
                                        const hola_message_t *messages);

/* ------------------------------------------------------------------ */
/* Search                                                             */
/* ------------------------------------------------------------------ */

/**
 * FTS5 search with CJK routing. Returns a JSON array string.
 * Caller frees result.
 */
char *hola_session_db_search(hola_session_db_t *db,
                               const char *query,
                               const char *source_filter,
                               int limit);

/**
 * FTS5 search scoped to a session. When include_ancestors is true, parent
 * sessions created by compression/rotation are included too.
 * Caller frees result.
 */
char *hola_session_db_search_session(hola_session_db_t *db,
                                       const char *query,
                                       const char *session_id,
                                       bool include_ancestors,
                                       int limit);

/* Search actual user requests across this project's sessions. Returns a JSON
 * array with id, session_id, and content; caller frees. */
char *hola_session_db_search_user_messages(hola_session_db_t *db,
                                           const char *query,
                                           const char *session_id,
                                           int limit);

/* Fetch one user request by its SQLite message id. Returns JSON or NULL. */
char *hola_session_db_get_user_message(hola_session_db_t *db, long id);

/* ------------------------------------------------------------------ */
/* Metadata                                                           */
/* ------------------------------------------------------------------ */

/* Link a session to the session that spawned it (master/worker). */
int hola_session_db_set_parent(hola_session_db_t *db,
                               const char *session_id,
                               const char *parent_session_id);

int hola_session_db_set_title(hola_session_db_t *db,
                                const char *session_id,
                                const char *title);

int hola_session_db_set_model(hola_session_db_t *db,
                                const char *session_id,
                                const char *model);

/**
 * Retrieve the stored system_prompt for a session. Caller frees result.
 * Returns NULL if not found or empty.
 */
char *hola_session_db_get_system_prompt(hola_session_db_t *db,
                                          const char *session_id);

int hola_session_db_record_api_call(hola_session_db_t *db,
                                    const char *session_id,
                                    unsigned input_tokens,
                                    unsigned output_tokens,
                                    unsigned reasoning_tokens,
                                    unsigned cached_input_tokens);

int hola_session_db_record_tool_call(hola_session_db_t *db,
                                     const char *session_id);

/* Token totals of a session as recorded by hola_session_db_record_api_call(), plus the input/output tokens of the
 * worker sessions whose parent it is (delegation). Totals persist, so a resumed session keeps counting. */
typedef struct {
    unsigned long input, output, reasoning, cached;   /* this session */
    unsigned long worker_input, worker_output;        /* its worker sessions */
} hola_session_usage_t;

/* Returns 0 and fills *out, or -1 when the session does not exist. */
int hola_session_db_get_usage(hola_session_db_t *db, const char *session_id, hola_session_usage_t *out);

/* Compatibility helper for callers that only have aggregate token deltas. */
int hola_session_db_update_token_counts(hola_session_db_t *db,
                                          const char *session_id,
                                          unsigned input_tokens,
                                          unsigned output_tokens,
                                          unsigned reasoning_tokens);

/**
 * List recent sessions as a JSON array string. Each item contains id, model,
 * started_at, ended_at, end_reason, message_count, and title.
 * Caller frees the returned string.
 */
char *hola_session_db_list_recent(hola_session_db_t *db, int limit);

/**
 * Like list_recent, but restricted to sessions with the given source tag.
 * Used to prevent cross-tool session contamination.
 * Caller frees the returned string.
 */
char *hola_session_db_list_recent_by_source(hola_session_db_t *db,
                                              const char *source,
                                              int limit);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_SESSION_DB_H */
