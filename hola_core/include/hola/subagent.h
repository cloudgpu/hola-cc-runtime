/* subagent.h — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/* subagent.h — Master/worker delegation.
 *
 * A master agent (typically a frontier model) hands a self-contained task
 * to a worker agent running on a cheaper profile. The worker runs a full
 * hola_agent_run() with the same tool registry and project root, in its
 * own session, and only a compact report comes back - the worker's
 * transcript never enters the master's context.
 *
 * Nothing here is used unless an application registers a parent context
 * and a profile lists `workers`; with neither, the core behaves exactly as
 * before.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef HOLA_SUBAGENT_H
#define HOLA_SUBAGENT_H

#include "hola/agent.h"
#include "hola/agent_callbacks.h"
#include "hola/provider.h"
#include "hola/session_db.h"
#include "hola/tool_registry.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Everything a worker inherits from the agent that spawns it. The
 * application (hola-coder, the gateway) fills this once per master agent
 * and registers it with hola_subagent_set_parent(); the delegate plugin
 * reads it back with hola_subagent_parent(). All pointers are borrowed. */
typedef struct hola_subagent_parent {
    const hola_agent_config_t *cfg;      /* master's config (system prompt, root, policy) */
    hola_tool_registry_t *registry;      /* shared tool registry */
    hola_session_db_t *db;               /* shared session DB (may be NULL) */
    const char *session_id;              /* master's session id (may be NULL) */

    /* Master's UI callbacks; the worker's activity is forwarded through
     * these so the front-end can render it nested under the delegate call. */
    const hola_agent_callbacks_t *callbacks;
    void *userdata;

    /* Optional provider factory, mainly for tests. When NULL the worker's
     * provider is built with hola_provider_create() from the worker config. */
    hola_provider_t *(*make_provider)(const hola_agent_config_t *worker_cfg, void *ud);
    void *make_provider_ud;

    unsigned depth;                      /* 0 for a top-level master */
} hola_subagent_parent_t;

void hola_subagent_set_parent(const hola_subagent_parent_t *parent);
const hola_subagent_parent_t *hola_subagent_parent(void);

/* Worker toolset presets. */
typedef enum hola_subagent_mode {
    HOLA_SUBAGENT_MODE_EDIT = 0,   /* every tool except delegation         */
    HOLA_SUBAGENT_MODE_EXPLORE,    /* read-only: fs, search, git, skills    */
    HOLA_SUBAGENT_MODE_TEST,       /* explore + run_command                 */
} hola_subagent_mode_t;

hola_subagent_mode_t hola_subagent_mode_parse(const char *s); /* NULL/unknown -> EDIT */
const char *hola_subagent_mode_name(hola_subagent_mode_t m);

typedef struct hola_subagent_request {
    const char *profile;          /* worker profile; NULL = parent cfg->workers[0] */
    const char *task;             /* required */
    const char *context;          /* optional brief prepended to the task */
    hola_subagent_mode_t mode;
    unsigned max_turns;           /* 0 = parent cfg->delegate_max_turns, then profile/default */
    unsigned max_tokens;          /* 0 = parent cfg->delegate_max_tokens (0 = unlimited) */
} hola_subagent_request_t;

typedef struct hola_subagent_result {
    int rc;                       /* 0 = worker finished; nonzero = see error */
    char *error;                  /* set when rc != 0 */
    char *summary;                /* worker's final text (FINAL_RESPONSE stripped) */
    char *session_id;             /* worker's session, for audit / session_search */
    char *profile;                /* worker profile actually used */
    char *model;
    hola_subagent_mode_t mode;    /* mode the worker actually ran in */
    char **files_touched;         /* NULL-terminated; from write/edit tool calls */
    unsigned prompt_tokens;
    unsigned completion_tokens;
    unsigned turns;
    bool interrupted;
    bool budget_exhausted;
} hola_subagent_result_t;

/* Run one worker to completion. Blocking; safe to call from several
 * threads at once with the same parent (each worker gets its own agent,
 * provider and session). Returns 0 when the worker ran (check out->rc for
 * the worker's own outcome), -1 on setup failure (out->error explains). */
int hola_subagent_run(const hola_subagent_parent_t *parent,
                      const hola_subagent_request_t *req,
                      hola_subagent_result_t *out);

void hola_subagent_result_free(hola_subagent_result_t *r);

/* A worker whose run fails before any model call is refused for a few
 * minutes (the master is told to do the work itself). This clears that
 * list; tests use it. */
void hola_subagent_reset_unreachable(void);

/* Render a result as the compact JSON handed back to the master. Caller frees. */
char *hola_subagent_result_to_json(const hola_subagent_result_t *r);

/* Digest of a worker session for the master to validate against: user
 * task, tool calls with arguments, tool results (truncated), and the
 * final text - no reasoning. Caller frees; NULL if the session is unknown. */
char *hola_subagent_session_digest(hola_session_db_t *db, const char *session_id,
                                   size_t max_result_bytes);

#ifdef __cplusplus
}
#endif
#endif /* HOLA_SUBAGENT_H */
