/* subagent.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/* subagent.c — Master/worker delegation (see hola/subagent.h). */

#include "hola/subagent.h"
#include "hola/profile.h"
#include "hola/message.h"
#include "hola/str.h"
#include "cJSON.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- parent context --------------------------------------------------- */

static pthread_mutex_t g_parent_lock = PTHREAD_MUTEX_INITIALIZER;
static hola_subagent_parent_t g_parent;
static bool g_parent_set;

void hola_subagent_set_parent(const hola_subagent_parent_t *parent) {
    pthread_mutex_lock(&g_parent_lock);
    if (parent) { g_parent = *parent; g_parent_set = true; }
    else { memset(&g_parent, 0, sizeof(g_parent)); g_parent_set = false; }
    pthread_mutex_unlock(&g_parent_lock);
}

const hola_subagent_parent_t *hola_subagent_parent(void) {
    return g_parent_set ? &g_parent : NULL;
}

/* --- modes -------------------------------------------------------------- */

hola_subagent_mode_t hola_subagent_mode_parse(const char *s) {
    if (!s) return HOLA_SUBAGENT_MODE_EDIT;
    if (strcmp(s, "explore") == 0) return HOLA_SUBAGENT_MODE_EXPLORE;
    if (strcmp(s, "test") == 0) return HOLA_SUBAGENT_MODE_TEST;
    return HOLA_SUBAGENT_MODE_EDIT;
}

const char *hola_subagent_mode_name(hola_subagent_mode_t m) {
    switch (m) {
    case HOLA_SUBAGENT_MODE_EXPLORE: return "explore";
    case HOLA_SUBAGENT_MODE_TEST: return "test";
    default: return "edit";
    }
}


/* Toolset presets. "delegate" is always excluded so a worker cannot fan
 * out again unless the application raises the depth limit explicitly.
 * "plan" is excluded too: plans live in the shared project, the newest one
 * is the current one, so a worker's plan replaced the master's and the
 * master's own steps could never be marked done. */
static void apply_mode_toolsets(hola_agent_config_t *cfg, hola_subagent_mode_t mode) {
    static const char *const explore[] = { "fs", "search", "git", "skills", "memory", "default", NULL };
    static const char *const test[]    = { "fs", "search", "git", "skills", "memory", "default", "exec", NULL };
    static const char *const no_delegate[] = { "delegate", "plan", NULL };

    hola_str_array_free(cfg->enabled_toolsets);
    hola_str_array_free(cfg->disabled_toolsets);
    cfg->enabled_toolsets = NULL;
    cfg->disabled_toolsets = NULL;

    switch (mode) {
    case HOLA_SUBAGENT_MODE_EXPLORE: cfg->enabled_toolsets = hola_str_array_dup(explore); break;
    case HOLA_SUBAGENT_MODE_TEST:    cfg->enabled_toolsets = hola_str_array_dup(test); break;
    default:                         cfg->disabled_toolsets = hola_str_array_dup(no_delegate); break;
    }
}

/* --- worker prompt ------------------------------------------------------ */

static const char WORKER_TRAILER[] =
    "\n\n## Worker role\n"
    "You are a worker agent. A master agent delegated the task below to you "
    "and will validate your work; it cannot see your transcript, only your "
    "final report. Do exactly the task, nothing more. Do not ask questions - "
    "if something is ambiguous, pick the most conservative reading and say so "
    "in the report. When done, respond with FINAL_RESPONSE: followed by:\n"
    "1. CHANGED: files you created or modified, one line each, with what changed.\n"
    "2. VERIFIED: commands you ran to check the work and their outcome.\n"
    "3. NOT DONE: anything you could not do or were unsure about (or 'none').\n";

static char *build_worker_system_prompt(const char *base) {
    size_t bl = base ? strlen(base) : 0;
    char *out = malloc(bl + sizeof(WORKER_TRAILER));
    if (!out) return NULL;
    if (bl) memcpy(out, base, bl);
    memcpy(out + bl, WORKER_TRAILER, sizeof(WORKER_TRAILER));
    return out;
}

static char *build_task_text(const hola_subagent_request_t *req) {
    if (!req->context || !*req->context) return strdup(req->task);
    size_t n = strlen(req->context) + strlen(req->task) + 32;
    char *out = malloc(n);
    if (!out) return NULL;
    snprintf(out, n, "Context from master:\n%s\n\nTask:\n%s", req->context, req->task);
    return out;
}

/* --- callback forwarding + budget stop ---------------------------------- */

typedef struct {
    const hola_subagent_parent_t *parent;
    hola_agent_t *agent;
    unsigned max_tokens;
    bool budget_exhausted;
} worker_ctx_t;

#define FWD(name, ...) \
    do { worker_ctx_t *c = (worker_ctx_t *)ud; \
         if (c->parent->callbacks && c->parent->callbacks->name) \
             c->parent->callbacks->name(__VA_ARGS__, c->parent->userdata); } while (0)

static void w_stream_delta(const char *t, void *ud) { FWD(on_stream_delta, t); }
static void w_reasoning_delta(const char *t, void *ud) { FWD(on_reasoning_delta, t); }
static void w_tool_gen(const char *n, void *ud) { FWD(on_tool_gen, n); }
static void w_tool_start(const char *n, const char *a, void *ud) { FWD(on_tool_start, n, a); }
static void w_tool_finish(const char *n, const hola_tool_result_t *r, void *ud) { FWD(on_tool_finish, n, r); }
static void w_api_call(void *ud) {
    worker_ctx_t *c = (worker_ctx_t *)ud;
    if (c->parent->callbacks && c->parent->callbacks->on_api_call)
        c->parent->callbacks->on_api_call(c->parent->userdata);
}
static void w_command_risk(const char *cmd, hola_command_risk_t r, const char *rn, void *ud) {
    FWD(on_command_risk_detected, cmd, r, rn);
}
static bool w_approval(const char *cmd, hola_command_risk_t r, const char *rn, void *ud) {
    worker_ctx_t *c = (worker_ctx_t *)ud;
    if (c->parent->callbacks && c->parent->callbacks->on_approval_required)
        return c->parent->callbacks->on_approval_required(cmd, r, rn, c->parent->userdata);
    return false; /* no approver: a worker never runs a risky command unasked */
}
static void w_turn_start(unsigned turn, void *ud) {
    worker_ctx_t *c = (worker_ctx_t *)ud;
    if (c->max_tokens) {
        unsigned pt = 0, ct = 0;
        hola_agent_run_usage(c->agent, &pt, &ct, NULL);
        if (pt + ct >= c->max_tokens) {
            c->budget_exhausted = true;
            hola_agent_interrupt(c->agent);
        }
    }
    FWD(on_turn_start, turn);
}
#undef FWD

/* --- result helpers ----------------------------------------------------- */

static bool is_write_tool(const char *name) {
    static const char *const w[] = { "write_file", "edit_file", "search_replace", "apply_patch", NULL };
    for (const char *const *p = w; *p; p++) if (strcmp(name, *p) == 0) return true;
    return false;
}

static char **collect_files_touched(const hola_message_t *msgs) {
    size_t cap = 8, n = 0;
    char **out = calloc(cap + 1, sizeof(char *));
    if (!out) return NULL;
    for (const hola_message_t *m = msgs; m; m = m->next) {
        if (m->role != HOLA_ROLE_ASSISTANT) continue;
        for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
            if (!tc->name || !is_write_tool(tc->name) || !tc->arguments) continue;
            cJSON *p = cJSON_GetObjectItemCaseSensitive(tc->arguments, "path");
            if (!cJSON_IsString(p) || !p->valuestring) continue;
            bool dup = false;
            for (size_t i = 0; i < n; i++) if (strcmp(out[i], p->valuestring) == 0) { dup = true; break; }
            if (dup) continue;
            if (n == cap) {
                cap *= 2;
                char **nb = realloc(out, (cap + 1) * sizeof(char *));
                if (!nb) break;
                out = nb;
            }
            out[n++] = strdup(p->valuestring);
            out[n] = NULL;
        }
    }
    return out;
}

static char *strip_sentinel(const char *text) {
    if (!text) return strdup("");
    const char *p = strstr(text, "FINAL_RESPONSE:");
    if (p) { p += strlen("FINAL_RESPONSE:"); while (*p == ' ' || *p == '\n') p++; return strdup(p); }
    return strdup(text);
}

/* --- unreachable workers ------------------------------------------------- */

/* A worker whose run failed before any model call (connection refused, bad
 * key) is not called again for a while: masters kept re-sending the same
 * task to it. A cooldown rather than a ban, since the app server lives for
 * days and the outage may pass. Locked because delegate_parallel runs
 * workers on threads. */
#define WORKER_COOLDOWN_SEC 300
static pthread_mutex_t g_down_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char name[64]; time_t until; } g_down[8];

static bool worker_is_down(const char *profile) {
    time_t now = time(NULL);
    bool down = false;
    pthread_mutex_lock(&g_down_lock);
    for (size_t i = 0; i < sizeof(g_down) / sizeof(g_down[0]); i++)
        if (g_down[i].until > now && strcmp(g_down[i].name, profile) == 0) down = true;
    pthread_mutex_unlock(&g_down_lock);
    return down;
}

static void mark_worker_down(const char *profile) {
    time_t now = time(NULL);
    pthread_mutex_lock(&g_down_lock);
    size_t slot = 0;
    for (size_t i = 0; i < sizeof(g_down) / sizeof(g_down[0]); i++) {
        if (strcmp(g_down[i].name, profile) == 0 || g_down[i].until <= now) { slot = i; break; }
        if (g_down[i].until < g_down[slot].until) slot = i;
    }
    snprintf(g_down[slot].name, sizeof(g_down[slot].name), "%s", profile);
    g_down[slot].until = now + WORKER_COOLDOWN_SEC;
    pthread_mutex_unlock(&g_down_lock);
}

void hola_subagent_reset_unreachable(void) {
    pthread_mutex_lock(&g_down_lock);
    memset(g_down, 0, sizeof(g_down));
    pthread_mutex_unlock(&g_down_lock);
}

/* --- run ---------------------------------------------------------------- */

static int fail(hola_subagent_result_t *out, const char *msg) {
    out->rc = -1;
    free(out->error);
    out->error = strdup(msg);
    return -1;
}

int hola_subagent_run(const hola_subagent_parent_t *parent,
                      const hola_subagent_request_t *req,
                      hola_subagent_result_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!parent || !parent->cfg || !parent->registry) return fail(out, "no parent agent context");
    if (!req || !req->task || !*req->task) return fail(out, "task is required");

    const hola_agent_config_t *pcfg = parent->cfg;
    const char *profile = req->profile;
    /* Models reading the tool schema's "default is the first configured
     * worker" description sometimes pass the literal string "default"
     * instead of omitting the field - treat that the same as unset rather
     * than failing a lookup against a profile that was never meant to
     * exist. */
    if (profile && strcasecmp(profile, "default") == 0) profile = NULL;
    if (!profile || !*profile) profile = pcfg->workers ? pcfg->workers[0] : NULL;
    if (!profile) return fail(out, "no worker profile configured (profile 'workers' list is empty)");
    if (worker_is_down(profile)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "worker '%s' could not be reached a few minutes ago; do this work "
                 "yourself instead of delegating it again", profile);
        return fail(out, msg);
    }

    /* Worker config: parent's policy + worker profile on top, env untouched. */
    hola_agent_config_t *cfg = hola_agent_config_dup(pcfg);
    if (!cfg) return fail(out, "out of memory");

    hola_profile_t prof = {0};
    if (hola_profile_load(profile, cfg->project_root, &prof) != 0) {
        hola_profile_free(&prof);
        hola_agent_config_free(cfg);
        char msg[256];
        snprintf(msg, sizeof(msg), "worker profile '%s' not found", profile);
        return fail(out, msg);
    }
    hola_profile_apply_to_config_ex(&prof, cfg, false);
    hola_profile_free(&prof);

    /* Never inherit the master's worker list - that is what stops recursion. */
    hola_str_array_free(cfg->workers);
    cfg->workers = NULL;
    free(cfg->agent_role);
    cfg->agent_role = strdup("worker");
    apply_mode_toolsets(cfg, req->mode);
    hola_agent_loop_apply(cfg);
    for (char **ts = pcfg->disabled_toolsets; ts && *ts; ts++) {
        if (hola_str_array_add(&cfg->disabled_toolsets, *ts) != 0) {
            hola_agent_config_free(cfg);
            return fail(out, "out of memory");
        }
    }
    cfg->auto_plan = false;           /* the master owns the project's plan */
    cfg->include_active_plan = false;

    unsigned max_turns = req->max_turns ? req->max_turns : pcfg->delegate_max_turns;
    if (max_turns) cfg->max_turns = max_turns;
    unsigned max_tokens = req->max_tokens ? req->max_tokens : pcfg->delegate_max_tokens;

    char *sys = build_worker_system_prompt(pcfg->system_prompt);
    free(cfg->system_prompt);
    cfg->system_prompt = sys;

    /* Workers get their own session source so an app's "continue latest
     * session" logic never resumes a worker by accident. */
    {
        const char *src = pcfg->session_source ? pcfg->session_source : "cli";
        size_t n = strlen(src) + 8;
        char *ws = malloc(n);
        if (ws) { snprintf(ws, n, "%s:worker", src); free(cfg->session_source); cfg->session_source = ws; }
    }
    free(cfg->trace_dir);
    cfg->trace_dir = NULL;
    if (pcfg->trace_dir) {
        size_t n = strlen(pcfg->trace_dir) + 16;
        cfg->trace_dir = malloc(n);
        if (cfg->trace_dir) snprintf(cfg->trace_dir, n, "%s/worker", pcfg->trace_dir);
    }

    hola_provider_t *provider = parent->make_provider
        ? parent->make_provider(cfg, parent->make_provider_ud)
        : hola_provider_create(cfg->provider_name, cfg->model, cfg->base_url,
                               cfg->api_key, cfg->api_mode);
    if (!provider) {
        hola_agent_config_free(cfg);
        return fail(out, "could not create provider for worker profile");
    }

    hola_agent_t *agent = hola_agent_create(cfg, parent->registry, provider, parent->db);
    if (!agent) {
        hola_provider_destroy(provider);
        hola_agent_config_free(cfg);
        return fail(out, "could not create worker agent");
    }
    if (parent->db && parent->session_id)
        hola_session_db_set_parent(parent->db, hola_agent_session_id(agent), parent->session_id);

    worker_ctx_t ctx = { .parent = parent, .agent = agent, .max_tokens = max_tokens };
    hola_agent_callbacks_t cb = {
        .on_stream_delta = w_stream_delta,
        .on_reasoning_delta = w_reasoning_delta,
        .on_tool_gen = w_tool_gen,
        .on_tool_start = w_tool_start,
        .on_tool_finish = w_tool_finish,
        .on_command_risk_detected = w_command_risk,
        .on_approval_required = w_approval,
        .on_turn_start = w_turn_start,
        .on_api_call = w_api_call,
    };

    char *task = build_task_text(req);
    char *result = NULL;
    int rc = hola_agent_run(agent, task ? task : req->task, &cb, &ctx, &result);
    free(task);

    if (ctx.budget_exhausted) {
        /* The interrupt aborts the in-flight request, so the run reports
         * a transport error. That is our doing, not the worker's: report
         * it as a clean budget stop the master can act on. */
        out->rc = 0;
        unsigned pt = 0, ct = 0, turns = 0;
        hola_agent_run_usage(agent, &pt, &ct, &turns);
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "Worker stopped: token budget of %u exhausted after %u turn(s) (%u prompt + %u "
                 "completion tokens). Finish the remaining work yourself; delegate_review shows what "
                 "the worker did.",
                 max_tokens, turns, pt, ct);
        out->summary = strdup(msg);
    } else {
        out->rc = rc;
        if (rc != 0) out->error = strdup(result && *result ? result : "worker run failed");
        out->summary = strip_sentinel(result);
    }
    free(result);
    out->session_id = strdup(hola_agent_session_id(agent));
    out->profile = strdup(profile);
    out->model = cfg->model ? strdup(cfg->model) : NULL;
    out->mode = req->mode;
    out->files_touched = collect_files_touched(hola_agent_messages(agent));
    hola_agent_run_usage(agent, &out->prompt_tokens, &out->completion_tokens, &out->turns);
    out->interrupted = hola_agent_was_interrupted(agent);
    out->budget_exhausted = ctx.budget_exhausted;
    if (out->rc != 0 && !out->interrupted && !out->prompt_tokens && !out->completion_tokens)
        mark_worker_down(profile);

    hola_agent_destroy(agent);
    hola_provider_destroy(provider);
    hola_agent_config_free(cfg);
    return 0;
}

void hola_subagent_result_free(hola_subagent_result_t *r) {
    if (!r) return;
    free(r->error);
    free(r->summary);
    free(r->session_id);
    free(r->profile);
    free(r->model);
    hola_str_array_free(r->files_touched);
    memset(r, 0, sizeof(*r));
}

char *hola_subagent_result_to_json(const hola_subagent_result_t *r) {
    cJSON *o = cJSON_CreateObject();
    if (!r) { cJSON_AddStringToObject(o, "status", "error"); }
    else {
        /* An edit-mode worker that finished without calling a single write
         * tool changed nothing, however confident its report reads. Say so
         * rather than "ok": the master cannot see the worker's transcript,
         * so this JSON is its only chance to notice a fabricated report. */
        bool no_changes = r->mode == HOLA_SUBAGENT_MODE_EDIT &&
                          (!r->files_touched || !r->files_touched[0]);
        const char *status = r->rc != 0 ? "error"
                           : r->budget_exhausted ? "budget_exhausted"
                           : r->interrupted ? "interrupted"
                           : no_changes ? "no_changes" : "ok";
        cJSON_AddStringToObject(o, "status", status);
        if (r->error) cJSON_AddStringToObject(o, "error", r->error);
        if (r->summary) cJSON_AddStringToObject(o, "report", r->summary);
        cJSON *files = cJSON_AddArrayToObject(o, "files");
        for (char **f = r->files_touched; f && *f; f++) cJSON_AddItemToArray(files, cJSON_CreateString(*f));
        if (r->session_id) cJSON_AddStringToObject(o, "session", r->session_id);
        if (r->profile) cJSON_AddStringToObject(o, "worker", r->profile);
        if (r->model) cJSON_AddStringToObject(o, "model", r->model);
        cJSON *t = cJSON_AddObjectToObject(o, "usage");
        cJSON_AddNumberToObject(t, "prompt_tokens", r->prompt_tokens);
        cJSON_AddNumberToObject(t, "completion_tokens", r->completion_tokens);
        cJSON_AddNumberToObject(t, "turns", r->turns);
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

char *hola_subagent_session_digest(hola_session_db_t *db, const char *session_id,
                                   size_t max_result_bytes) {
    if (!db || !session_id) return NULL;
    hola_message_t *msgs = hola_session_db_load_messages(db, session_id, false);
    if (!msgs) return NULL;
    if (max_result_bytes == 0) max_result_bytes = 2048;

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) { hola_message_chain_free(msgs); return NULL; }
    buf[0] = '\0';
#define APPEND(fmt, ...) do { \
        int need = snprintf(NULL, 0, fmt, __VA_ARGS__); \
        if (need < 0) break; \
        if (len + (size_t)need + 1 > cap) { \
            while (len + (size_t)need + 1 > cap) cap *= 2; \
            char *nb = realloc(buf, cap); if (!nb) break; buf = nb; } \
        len += (size_t)snprintf(buf + len, cap - len, fmt, __VA_ARGS__); } while (0)

    for (const hola_message_t *m = msgs; m; m = m->next) {
        switch (m->role) {
        case HOLA_ROLE_SYSTEM: break;
        case HOLA_ROLE_USER:
            APPEND("## task\n%s\n\n", m->content ? m->content : "");
            break;
        case HOLA_ROLE_ASSISTANT:
            for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
                APPEND("-> %s %s\n", tc->name ? tc->name : "?", args ? args : "{}");
                free(args);
            }
            if (m->content && *m->content && !m->tool_calls)
                APPEND("## final\n%s\n", m->content);
            break;
        case HOLA_ROLE_TOOL: {
            const char *c = m->content ? m->content : "";
            size_t cl = strlen(c);
            if (cl > max_result_bytes)
                APPEND("<- %s: %.*s\n   ...(%zu more bytes)\n", m->name ? m->name : "?",
                       (int)max_result_bytes, c, cl - max_result_bytes);
            else
                APPEND("<- %s: %s\n", m->name ? m->name : "?", c);
            break;
        }
        }
    }
#undef APPEND
    hola_message_chain_free(msgs);
    return buf;
}
