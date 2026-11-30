/*
 * agent.c — AIAgent orchestrator.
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
#include "hola/agent.h"
#include "hola/json_utils.h"
#include "hola/prompt_builder.h"
#include "hola/provider_capabilities.h"
#include "hola/convergence.h"
#include "hola/token_estimator.h"
#include "hola/context_store.h"
#include "hola/decision.h"
#include "hola/hpl_frame.h"
#include "hola/task_planner.h"
#include "hola/command_safety.h"
#include "hola/error_classifier.h"
#include "hola/retry_engine.h"
#include "hola/hola_dir.h"
#include "cJSON.h"
#include <hola/message.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <ctype.h>
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include "hola/fs.h"
#include "hola/env.h"
#include "hola/hpl_compiler.h"
#include "hola/strbuf.h"
#include "hola/rate_limit.h"
#include "hola/str.h"

/* Portable access to stat.mtim: glibc uses st_mtim, macOS/BSD use st_mtimespec */
#if defined(__APPLE__)
#define STAT_MTIM(st) ((st).st_mtimespec)
#else
#define STAT_MTIM(st) ((st).st_mtim)
#endif

typedef struct read_track {
    char *key;                 /* canonical path + slice */
    char *path;                /* file path, for staleness checks */
    bool cold;                 /* an earlier read of it was spilled */
    bool pinned;               /* in the adaptive working set */
    unsigned rereads;          /* re-reads after being spilled */
    unsigned long long touch;  /* LRU clock */
    unsigned long long epoch;  /* world epoch the track was last valid in */
    bool sig_valid;
    dev_t dev; ino_t ino; off_t size; struct timespec mtime;
    struct read_track *next;
} read_track_t;

/* read_file coverage for read deltas (see read_delta_for). */
#define READ_DELTA_FILES 16
#define READ_DELTA_RANGES 16

typedef struct {
    unsigned first, last;      /* lines delivered, inclusive */
    char *call_id;             /* the tool message that carries them */
} read_delta_range_t;

typedef struct {
    char *path;                /* as the call named it */
    long long mtime_ns, size;  /* version the ranges were delivered from */
    unsigned long long seq;    /* last use, for eviction */
    bool last_reduced;         /* the previous read was a delta or stub... */
    unsigned last_first, last_last;  /* ...for this requested page */
    unsigned n;
    read_delta_range_t ranges[READ_DELTA_RANGES];
} read_delta_file_t;

struct hola_agent {
    hola_agent_config_t config;
    hola_tool_registry_t *registry;
    hola_provider_t *provider;
    hola_session_db_t *session_db;
    hola_message_t *messages;
    char *session_id;
    char *cached_system_prompt;
    unsigned trace_seq;        /* monotonic trace file counter across runs */
    unsigned context_length;
    unsigned api_call_count;
    hola_context_store_t *context_store;
    char *context_scope_id;
    char prompt_cache_key[32];  /* "hola-" + 16 hex of the session id, see prompt_cache_key_for() */
    hola_hpl_frame_t *frame;        /* HPL continuation frame trail */
    char **mcp_window;              /* MCP schemas loaded so far this session */
    char **route_window;
    hola_tool_selector_fn tool_selector;
    void *tool_selector_ud;
    hola_message_t *frame_msg;      /* ephemeral §state message while attached */
    const char *reasoning_choice;   /* last adaptive-reasoning verdict: "think", "direct" or "" */
    const char *tool_routing_choice; /* run-local Laya verdict, recorded in context metrics */
    bool plan_in_session;           /* a plan tool ran in this session: only then is the project plan shown */
    char *run_plan_id;              /* exact plan touched by this run; never gate on a stale project plan */
    char *runtime_issue;            /* unresolved user-reported runtime failure */
    /* Tool log of the current run, sealed into run_summary when it ends. */
    bool run_side_effect;           /* a side-effecting tool or command succeeded this run */
    char **run_changed_paths;       /* distinct paths written by successful write tools */
    size_t run_changed_count, run_changed_cap;
    unsigned run_unnamed_writes;
    unsigned run_commands, run_commands_failed;
    char *run_next_open_task;       /* first open task of the run's plan, for the summary */
    hola_run_summary_t run_summary;
    bool allow_questions;           /* interactive: a final question is an answer, not a stall */
    bool run_asked_user;            /* the last run ended on such a question */
    unsigned run_context_spilled_records;
    unsigned long long run_context_spilled_bytes;
    volatile sig_atomic_t interrupted;
    bool images_refused;      /* the last run's provider refused image input */
    hola_image_t *pending_images; /* tool-queued images for the next user message; owned */
    size_t pending_image_count;
    pthread_mutex_t lock;

    /* Summary of the most recent hola_agent_run() call. */
    bool run_made_progress;
    bool run_completed_action;
    bool run_project_changed;
    bool run_verification_required;
    unsigned run_prompt_tokens;      /* summed over provider calls in the run */
    unsigned run_completion_tokens;
    unsigned long run_cached_tokens;  /* cached prompt tokens summed over the run's provider calls */
    /* The provider has sent cached-token fields on some call of this agent (see hola_agent_cache_reported). */
    bool cache_reported;
    unsigned run_turns;
    /* The most recent provider call alone: its prompt is the live context size. */
    unsigned last_prompt_tokens;
    unsigned last_completion_tokens;
    unsigned last_cached_tokens;

    /* Adaptive read working set (issue #66). */
    read_track_t *read_tracks;
    unsigned long long ws_touch_seq;
    unsigned long long world_epoch;    /* bumped by any call that may change the world */
    unsigned ws_entries, ws_tokens;
    unsigned run_ws_promotions, run_ws_evictions, run_ws_peak_tokens;
    unsigned run_ws_decider_calls, run_ws_decider_vetoes;
    unsigned run_ws_decider_answers;   /* calls that returned a parsed answer */
    unsigned run_repeat_asks, run_repeat_flags;  /* fuzzy-repeat second opinions asked / flagged */
    unsigned run_repeat_stubs;                   /* identical tool outputs replaced by a stub */
    unsigned long long run_repeat_tokens_saved;  /* estimated tokens those stubs kept out of history */
    char *repeat_last_key;                       /* call key of the last tool result (name + args) */
    bool repeat_last_stubbed;                    /* ...and whether that result was sent as a stub */
    read_delta_file_t read_delta[READ_DELTA_FILES];  /* read_file coverage, newest files kept */
    unsigned long long read_delta_seq;
    unsigned run_read_delta_hits;                /* read_file pages sent as a delta or stub */
    unsigned long long run_read_delta_tokens_saved;
    char ws_decider_last[16];          /* last answer ("pin"/"skip") */
    double ws_decider_last_conf;
};

static void read_delta_free(hola_agent_t *agent) {
    for (unsigned i = 0; i < READ_DELTA_FILES; i++) {
        read_delta_file_t *e = &agent->read_delta[i];
        for (unsigned r = 0; r < e->n; r++) free(e->ranges[r].call_id);
        free(e->path);
        memset(e, 0, sizeof(*e));
    }
}

static unsigned request_token_budget(const hola_agent_t *agent);

static bool reports_runtime_failure(const char *text) {
    if (!text) return false;
    return strcasestr(text, "uncaught ") || strcasestr(text, "typeerror") ||
           strcasestr(text, "referenceerror") || strcasestr(text, "runtime error") ||
           strcasestr(text, "browser crash") || strcasestr(text, "blank screen") ||
           strcasestr(text, "error occurred in <") ||
           (strcasestr(text, "browser") &&
            (strcasestr(text, "crash") || strcasestr(text, "error")));
}

static bool confirms_runtime_fixed(const char *text) {
    return text && !strchr(text, '?') &&
        (strcasestr(text, "works now") || strcasestr(text, "issue is gone") ||
         strcasestr(text, "error is gone") || strcasestr(text, "fixed now"));
}

static bool continues_runtime_failure(const char *text) {
    return text && (strcasestr(text, "still happening") ||
                    strcasestr(text, "still crashing") ||
                    strcasestr(text, "same error") ||
                    strcasestr(text, "not fixed") ||
                    strcasestr(text, "fix it") ||
                    strcasestr(text, "try again"));
}

static void set_runtime_issue(hola_agent_t *agent, const char *issue) {
    free(agent->runtime_issue);
    agent->runtime_issue = issue ? strndup(issue, 512) : NULL;
    if (agent->session_db)
        hola_session_db_set_runtime_issue(agent->session_db, agent->session_id,
                                          agent->runtime_issue);
}
static bool request_fits_budget(const hola_agent_t *agent,
                                const hola_message_t *messages, const cJSON *tools);

static void read_tracks_free(hola_agent_t *agent) {
    while (agent->read_tracks) {
        read_track_t *t = agent->read_tracks;
        agent->read_tracks = t->next;
        free(t->key); free(t->path); free(t);
    }
    agent->ws_entries = 0;
    agent->ws_tokens = 0;
}

static _Atomic unsigned long session_counter;

static unsigned session_random(void) {
    unsigned r = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&r, sizeof(r), 1, f) != 1) r = 0;
        fclose(f);
    }
    if (r == 0) {
        /* Fallback: mix time, pid, and the atomic counter into a pseudo-random
         * value. Not cryptographically strong, but prevents same-second reuse. */
        r = (unsigned)time(NULL) ^ (unsigned)getpid() ^
            (unsigned)atomic_fetch_add(&session_counter, 1);
    }
    return r;
}

/* Prompt-cache routing key for the current session. A hash, so the raw
 * session id never leaves the process; stable for as long as the id is. */
static const char *prompt_cache_key_for(hola_agent_t *agent) {
    char hex[65];
    hola_hpl_sha256_hex(agent->session_id ? agent->session_id : "", hex);
    snprintf(agent->prompt_cache_key, sizeof(agent->prompt_cache_key), "hola-%.16s", hex);
    return agent->prompt_cache_key;
}

static void make_session_id(char *out, size_t out_size) {
    unsigned long serial = atomic_fetch_add(&session_counter, 1);
    unsigned rnd = session_random();
    snprintf(out, out_size, "sess-%lu-%ld-%lu-%08x", (unsigned long)time(NULL),
             (long)getpid(), serial, rnd);
}

static bool is_whitespace_only(const char *text) {
    if (!text) return true;
    while (*text) {
        if (!isspace((unsigned char)*text)) return false;
        text++;
    }
    return true;
}

static bool is_invalid_tool_result(const char *result) {
    return result && strncmp(result, "Tool call invalid", 17) == 0;
}

/* An MCP tool can report a call as successful (isError:false) while its own
 * result content is a wrapped API error - the Binance MCP server does this
 * for a rejected order/transfer: isError:false, with the result's
 * content[0].text holding the escaped JSON string
 * '{"error":"BinanceAPIError","message":"..."}'. hola_tool_registry_dispatch()
 * only sees the transport-level isError flag (see mcp_client's own fix for
 * servers that report it correctly), so a call that actually failed still
 * reads as HOLA_TOOL_STATUS_SUCCESS here - invisible to both the invalid-
 * call escalation above (which needs hola's own "Tool call invalid" prefix)
 * and the repeated-identical-call loop guard below (which only tracks real
 * errors). Reproduced live: the same rejected NEARUSDT buy ("Margin is
 * insufficient") was retried 5+ times before the model gave up into empty
 * responses. Unwraps the MCP envelope one level ({"content":[{"text":
 * "<json string>"}],...}) to reach the actual payload, then looks for that
 * specific two-field {"error":...,"message":...} shape rather than any
 * object with an "error" key, to keep false positives on legitimate data
 * low. */
static bool looks_like_wrapped_tool_error(const char *content) {
    if (!content || !*content) return false;
    cJSON *envelope = cJSON_Parse(content);
    if (!envelope) return false;

    bool wrapped = false;
    const char *payload = content;  /* fall back to the raw string if there's no envelope */
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(envelope, "content");
    if (cJSON_IsArray(arr)) {
        cJSON *first = cJSON_GetArrayItem(arr, 0);
        cJSON *text = cJSON_IsObject(first)
            ? cJSON_GetObjectItemCaseSensitive(first, "text") : NULL;
        if (cJSON_IsString(text) && text->valuestring) payload = text->valuestring;
    }

    cJSON *inner = (payload == content) ? envelope : cJSON_Parse(payload);
    if (inner) {
        cJSON *err = cJSON_GetObjectItemCaseSensitive(inner, "error");
        cJSON *msg = cJSON_GetObjectItemCaseSensitive(inner, "message");
        wrapped = cJSON_IsString(err) && err->valuestring && *err->valuestring &&
                 cJSON_IsString(msg);
        if (inner != envelope) cJSON_Delete(inner);
    }
    cJSON_Delete(envelope);
    return wrapped;
}

/* Match a failed approach across changing incidental arguments (for example
 * order_id=1, 2, 3). Include the target so an error on a different symbol or
 * file does not consume the first target's recovery budget. */
static char *tool_error_outcome_key(const hola_tool_call_t *tc,
                                    const hola_tool_result_t *result) {
    if (!tc || !tc->name || !result || !result->content) return NULL;
    const char *body = result->content;
    cJSON *outer = cJSON_Parse(body);
    cJSON *inner = NULL;
    if (outer) {
        cJSON *arr = cJSON_GetObjectItemCaseSensitive(outer, "content");
        cJSON *first = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, 0) : NULL;
        cJSON *text = cJSON_IsObject(first)
            ? cJSON_GetObjectItemCaseSensitive(first, "text") : NULL;
        if (cJSON_IsString(text) && text->valuestring)
            inner = cJSON_Parse(text->valuestring);
    }
    const cJSON *payload = inner ? inner : outer;
    const cJSON *err = payload ? cJSON_GetObjectItemCaseSensitive(payload, "error") : NULL;
    const cJSON *msg = payload ? cJSON_GetObjectItemCaseSensitive(payload, "message") : NULL;
    const char *message = cJSON_IsString(msg) ? msg->valuestring : body;
    const char *error = cJSON_IsString(err) ? err->valuestring : "";
    const cJSON *target = tc->arguments
        ? cJSON_GetObjectItemCaseSensitive(tc->arguments, "symbol") : NULL;
    if (!cJSON_IsString(target) && tc->arguments)
        target = cJSON_GetObjectItemCaseSensitive(tc->arguments, "path");
    const char *target_text = cJSON_IsString(target) ? target->valuestring : "";
    size_t message_len = strlen(message);
    if (message_len > 512) message_len = 512;
    size_t size = strlen(tc->name) + strlen(target_text) + strlen(error) +
                  message_len + 4;
    char *key = malloc(size);
    if (key) snprintf(key, size, "%s|%s|%s|%.*s", tc->name, target_text,
                      error, (int)message_len, message);
    cJSON_Delete(inner);
    cJSON_Delete(outer);
    return key;
}

/* ctrl-c handling */
void hola_agent_interrupt(hola_agent_t *agent) {
    if (agent) agent->interrupted = 1;
}

bool hola_agent_was_interrupted(const hola_agent_t *agent) {
    return agent ? agent->interrupted != 0 : false;
}

void hola_agent_run_summary(const hola_agent_t *agent, hola_run_summary_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (agent) *out = agent->run_summary;
}

char *hola_run_summary_line(const hola_run_summary_t *s) {
    if (!s) return NULL;
    hola_sb_t sb;
    hola_sb_init(&sb);
    bool any = false;
    if (s->files_changed) {
        hola_sb_addf(&sb, "files changed: %u", s->files_changed);
        if (s->changed_path_count && s->changed_paths) {
            hola_sb_add(&sb, " (");
            unsigned shown = s->changed_path_count < 3 ? s->changed_path_count : 3;
            for (unsigned i = 0; i < shown; i++) {
                if (i) hola_sb_add(&sb, ", ");
                hola_sb_add(&sb, s->changed_paths[i]);
            }
            if (s->changed_path_count > shown)
                hola_sb_addf(&sb, ", +%u more", s->changed_path_count - shown);
            hola_sb_add(&sb, ")");
        }
        any = true;
    }
    if (s->commands) {
        hola_sb_addf(&sb, "%scommands: %u", any ? " \xc2\xb7 " : "", s->commands);
        if (s->commands_failed) hola_sb_addf(&sb, " (%u failed)", s->commands_failed);
        any = true;
    }
    if (s->plan_tasks) {
        hola_sb_addf(&sb, "%splan: %u/%u done", any ? " \xc2\xb7 " : "",
                     s->plan_done, s->plan_tasks);
        if (s->plan_next && s->plan_done < s->plan_tasks) {
            /* One line: a title's newlines and control bytes become spaces,
             * and it is cut to a short, character-safe length. */
            char title[64];
            size_t len = strlen(s->plan_next);
            if (len > 60) len = hola_utf8_sanitize(s->plan_next, len, 60, HOLA_UTF_FLOOR);
            for (size_t i = 0; i < len; i++) {
                unsigned char c = (unsigned char)s->plan_next[i];
                title[i] = c < 0x20 ? ' ' : (char)c;
            }
            title[len] = '\0';
            hola_sb_addf(&sb, " (next: %s)", title);
        }
        any = true;
    }
    if (!any) {
        hola_sb_free(&sb);
        return NULL;
    }
    return hola_sb_take(&sb);
}

bool hola_agent_images_refused(const hola_agent_t *agent) {
    return agent ? agent->images_refused : false;
}

static void pending_images_clear(hola_agent_t *agent) {
    for (size_t i = 0; i < agent->pending_image_count; i++) {
        free(agent->pending_images[i].mime);
        free(agent->pending_images[i].data_b64);
    }
    free(agent->pending_images);
    agent->pending_images = NULL;
    agent->pending_image_count = 0;
}

int hola_agent_queue_image(hola_agent_t *agent, const char *mime,
                           const char *data_b64) {
    if (!agent || !mime || !data_b64) return -1;
    hola_message_t *probe = hola_message_new(HOLA_ROLE_USER, NULL);
    if (!probe) return -1;
    for (size_t i = 0; i < agent->pending_image_count; i++)
        if (hola_message_add_image(probe, agent->pending_images[i].mime,
                                   agent->pending_images[i].data_b64) != 0) {
            hola_message_free(probe);
            return -1;
        }
    if (hola_message_add_image(probe, mime, data_b64) != 0) {
        hola_message_free(probe);
        return -1;
    }
    hola_message_free(probe);
    hola_image_t *grown = realloc(agent->pending_images,
                                  (agent->pending_image_count + 1) * sizeof(*grown));
    if (!grown) return -1;
    char *m = strdup(mime);
    char *d = strdup(data_b64);
    if (!m || !d) {
        free(m);
        free(d);
        if (grown != agent->pending_images) agent->pending_images = grown;
        return -1;
    }
    for (char *p = m; *p; p++) *p = (char)tolower((unsigned char)*p);
    agent->pending_images = grown;
    agent->pending_images[agent->pending_image_count].mime = m;
    agent->pending_images[agent->pending_image_count].data_b64 = d;
    agent->pending_image_count++;
    return 0;
}

const hola_agent_config_t *hola_agent_config(const hola_agent_t *agent) {
    return agent ? &agent->config : NULL;
}

void hola_agent_set_convergence_mode(hola_agent_t *agent,
                                     hola_convergence_mode_t mode) {
    if (agent) agent->config.convergence_policy.mode = mode;
}

void hola_agent_set_tool_selector(hola_agent_t *agent, hola_tool_selector_fn fn, void *userdata) {
    if (!agent) return;
    agent->tool_selector = fn;
    agent->tool_selector_ud = userdata;
}

static void route_tools_for_turn(hola_agent_t *agent, hola_convergence_run_t *conv,
                                 const char *user_input) {
    if (!agent->tool_selector || !agent->registry || !agent->config.tools_enabled ||
        agent->config.convergence_policy.mode != HOLA_CONVERGENCE_OFF)
        return;
    const char **enabled = (const char **)agent->config.enabled_toolsets;
    const char **disabled = (const char **)agent->config.disabled_toolsets;
    char **picks = NULL;
    size_t valid = 0;
    if (user_input && *user_input) {
        cJSON *all = hola_tool_registry_build_tools_filtered(agent->registry, enabled, disabled);
        cJSON *catalog = cJSON_CreateArray();
        const cJSON *it;
        cJSON_ArrayForEach(it, all) {
            const cJSON *fn = cJSON_GetObjectItemCaseSensitive((cJSON *)it, "function");
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive((cJSON *)fn, "name");
            const cJSON *ds = cJSON_GetObjectItemCaseSensitive((cJSON *)fn, "description");
            if (!cJSON_IsString(nm)) continue;
            cJSON *row = cJSON_CreateObject();
            cJSON_AddStringToObject(row, "name", nm->valuestring);
            cJSON_AddStringToObject(row, "description", cJSON_IsString(ds) ? ds->valuestring : "");
            cJSON_AddItemToArray(catalog, row);
        }
        picks = agent->tool_selector(user_input, catalog, agent->tool_selector_ud);
        for (size_t i = 0; picks && picks[i]; i++) {
            const hola_tool_entry_t *e = hola_tool_registry_lookup(agent->registry, picks[i]);
            if (e && hola_toolset_allowed(e->toolset, enabled, disabled)) valid++;
        }
        cJSON_Delete(catalog);
        cJSON_Delete(all);
    }
    if (valid > 0 || agent->route_window)
        hola_convergence_route(conv, agent->registry, (const char *const *)agent->route_window,
                               valid ? (const char *const *)picks : NULL);
    hola_str_array_free(picks);
}

void hola_agent_set_allow_questions(hola_agent_t *agent, bool enabled) {
    if (agent) agent->allow_questions = enabled;
}

int hola_agent_set_toolset_enabled(hola_agent_t *agent, const char *toolset, bool enabled) {
    if (!agent) return -1;
    return hola_agent_config_set_toolset_enabled(&agent->config, agent->registry, toolset, enabled);
}

bool hola_agent_last_turn_asked_user(const hola_agent_t *agent) {
    return agent && agent->run_asked_user;
}

/* Characters that decorate the end of a question line: **bold**, _italic_,
 * "quoted", (parenthetical) and `code`. */
#define ASKS_USER_MARKUP "*_)\"'`"
#define ASKS_USER_WINDOW 25

bool hola_response_asks_user(const char *text) {
    if (!text) return false;
    bool window[ASKS_USER_WINDOW] = { false };  /* ends-with-'?' of recent lines */
    unsigned seen = 0;                           /* non-empty lines outside fences */
    bool last_is_question = false;
    bool in_fence = false;
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        const char *end = eol ? eol : p + strlen(p);
        const char *s = p;
        while (s < end && isspace((unsigned char)*s)) s++;
        if (end - s >= 3 && strncmp(s, "```", 3) == 0) {
            in_fence = !in_fence;
        } else if (!in_fence) {
            const char *e = end;
            while (e > s && (isspace((unsigned char)e[-1]) ||
                             strchr(ASKS_USER_MARKUP, e[-1]))) e--;
            if (e > s) {
                last_is_question = e[-1] == '?';
                window[seen % ASKS_USER_WINDOW] = last_is_question;
                seen++;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    if (seen == 0) return false;
    if (last_is_question) return true;
    /* Unfilled slots are false, so counting the whole window is exact. */
    unsigned questions = 0;
    for (unsigned i = 0; i < ASKS_USER_WINDOW; i++)
        if (window[i]) questions++;
    return questions >= 2;
}

bool hola_agent_run_made_progress(const hola_agent_t *agent) {
    return agent && agent->run_made_progress;
}

static void record_run_usage(hola_agent_t *agent, const hola_response_t *resp) {
    agent->run_prompt_tokens += resp->prompt_tokens;
    agent->run_completion_tokens += resp->completion_tokens;
    agent->run_cached_tokens += resp->cached_prompt_tokens;
    if (resp->cache_reported) agent->cache_reported = true;
    agent->last_prompt_tokens = resp->prompt_tokens;
    agent->last_completion_tokens = resp->completion_tokens;
    agent->last_cached_tokens = resp->cached_prompt_tokens;
}

void hola_agent_last_call_usage(const hola_agent_t *agent, unsigned *prompt_tokens,
                                unsigned *completion_tokens, unsigned *cached_tokens) {
    if (prompt_tokens) *prompt_tokens = agent ? agent->last_prompt_tokens : 0;
    if (completion_tokens) *completion_tokens = agent ? agent->last_completion_tokens : 0;
    if (cached_tokens) *cached_tokens = agent ? agent->last_cached_tokens : 0;
}

void hola_agent_run_usage(const hola_agent_t *agent, unsigned *prompt_tokens,
                          unsigned *completion_tokens, unsigned *turns) {
    if (prompt_tokens) *prompt_tokens = agent ? agent->run_prompt_tokens : 0;
    if (completion_tokens) *completion_tokens = agent ? agent->run_completion_tokens : 0;
    if (turns) *turns = agent ? agent->run_turns : 0;
}

unsigned long hola_agent_run_cached_tokens(const hola_agent_t *agent) {
    return agent ? agent->run_cached_tokens : 0;
}

bool hola_agent_cache_reported(const hola_agent_t *agent) {
    return agent && agent->cache_reported;
}

const hola_message_t *hola_agent_messages(const hola_agent_t *agent) {
    return agent ? agent->messages : NULL;
}

bool hola_agent_run_completed_action(const hola_agent_t *agent) {
    return agent && agent->run_completed_action;
}

bool hola_agent_run_project_changed(const hola_agent_t *agent) {
    return agent && agent->run_project_changed;
}

bool hola_agent_run_verification_required(const hola_agent_t *agent) {
    return agent && agent->run_verification_required;
}

static bool check_always(void) { return true; }

static hola_tool_result_t *tool_session_search(const char *name,
                                                const cJSON *arguments,
                                                const char *task_id,
                                                void *userdata) {
    (void)name; (void)task_id;
    hola_agent_t *agent = (hola_agent_t *)userdata;
    if (!agent || !agent->session_db)
        return hola_tool_result_new_error("Error: no session database available", 0);

    const cJSON *qj = cJSON_GetObjectItemCaseSensitive(arguments, "query");
    if (!cJSON_IsString(qj))
        return hola_tool_result_new_error("Error: query must be a string", 0);

    int limit = 10;
    const cJSON *lj = cJSON_GetObjectItemCaseSensitive(arguments, "limit");
    if (cJSON_IsNumber(lj)) limit = lj->valueint;
    if (limit <= 0) limit = 10;
    if (limit > 100) limit = 100;

    const cJSON *scope_j = cJSON_GetObjectItemCaseSensitive(arguments, "scope");
    const char *scope = cJSON_IsString(scope_j) ? scope_j->valuestring : "current";
    char *res = NULL;
    if (scope && strcmp(scope, "all") == 0) {
        res = hola_session_db_search(agent->session_db, qj->valuestring, NULL, limit);
    } else {
        res = hola_session_db_search_session(agent->session_db, qj->valuestring,
                                             agent->session_id, true, limit);
    }
    if (!res) return hola_tool_result_new_error("Error: search failed", 0);
    hola_tool_result_t *r = hola_tool_result_new_success(res);
    free(res);
    return r;
}

/* Propagate project-root confinement settings to env vars so that
 * dynamically-loaded plugins (coder_tools, git, etc.) can read them.
 * Plugins run in the same process and use getenv() to discover the
 * project root and whether confinement is active. */
static void agent_propagate_confinement_env(const hola_agent_config_t *cfg) {
    if (!cfg) return;

    /* Always expose the project root when known, even if confinement
     * is off — plugins can use it for snapshot storage, plan paths, etc. */
    if (cfg->project_root && *cfg->project_root)
        setenv("HOLA_PROJECT_ROOT", cfg->project_root, 1);
    else {
        /* Auto-detect project root from cwd if not explicitly set. */
        char *root = hola_dir_find_project_root(NULL);
        if (root) {
            setenv("HOLA_PROJECT_ROOT", root, 1);
            free(root);
        }
    }

    setenv("HOLA_CONFINE_TO_PROJECT_ROOT",
           cfg->confine_to_project_root ? "1" : "0", 1);
}

/* lifecycle */
hola_agent_t *hola_agent_create(const hola_agent_config_t *cfg,
                                    hola_tool_registry_t *registry,
                                    hola_provider_t *provider,
                                    hola_session_db_t *session_db) {
    if (!cfg || !provider) return NULL;

    /* Propagate confinement settings before any plugin or tool can run. */
    agent_propagate_confinement_env(cfg);

    hola_agent_t *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    hola_agent_config_t *dup = hola_agent_config_dup(cfg);
    a->config = *dup;
    free(dup);
    a->registry = registry;
    a->provider = provider;
    if (provider) {
        provider->stream_read_timeout = a->config.stream_read_timeout;
        /* Let hola_agent_interrupt() (Ctrl-C) abort an in-flight request
         * instead of only taking effect after it finally returns. */
        hola_provider_set_cancel_flag(provider, &a->interrupted);
    }
    a->session_db = session_db;
    {
        hola_provider_capabilities_t caps;
        hola_provider_capabilities(provider, &caps);
        a->context_length = caps.context_length > 0 ? caps.context_length : 128000;
        /* The profile/config knows the deployed model better than the table. */
        if (a->config.context_length) a->context_length = a->config.context_length;
        const char *ctx_env = getenv("HOLA_CONTEXT_LENGTH");
        if (ctx_env && *ctx_env) {
            char *end = NULL;
            unsigned long n = strtoul(ctx_env, &end, 10);
            if (end != ctx_env && *end == '\0' && n >= 1024 && n <= 100000000)
                a->context_length = (unsigned)n;
        }
    }
    pthread_mutex_init(&a->lock, NULL);

    /* Generate session ID */
    a->session_id = malloc(64);
    if (a->session_id) make_session_id(a->session_id, 64);
    a->context_scope_id = a->session_id ? strdup(a->session_id) : NULL;

    const char *context_root = a->config.project_root;
    if (!context_root || !*context_root) context_root = getenv("HOLA_PROJECT_ROOT");
    if (context_root && *context_root)
        a->context_store = hola_context_store_open(context_root);

    /* Register core memory tools when a session database is available.
     * Do this before building the system prompt so guidance mentions them. */
    if (a->registry && a->session_db) {
        cJSON *params = cJSON_Parse(
            "{\"type\":\"object\","
            "\"properties\":{"
            "  \"query\":{\"type\":\"string\",\"description\":\"Search query\"},"
            "  \"limit\":{\"type\":\"integer\",\"description\":\"Max results\",\"default\":10},"
            "  \"scope\":{\"type\":\"string\",\"description\":\"Search scope: current session by default; use all only when explicitly recalling other sessions\",\"enum\":[\"current\",\"all\"],\"default\":\"current\"}"
            "},"
            "\"required\":[\"query\"]}");
        hola_tool_schema_t sch = {
            .name = "session_search",
            .description = "Search conversation messages using FTS5. Defaults to the current session; pass scope=all only for explicit cross-session recall.",
            .parameters = params
        };
        hola_tool_registry_register(a->registry, "session_search", "memory",
                                    &sch,
                                    &HOLA_TOOL_META(HOLA_TOOL_EFFECT_READ, HOLA_TOOL_RISK_LOW, false, false, false),
                                    tool_session_search, check_always,
                                    false, "🔍", 0);
        cJSON_Delete(params);
    }

    /* HPL is an optimization, never permission to expand the prompt. Build
     * both representations and require a material saving before selecting HPL. */
    if (a->config.use_hpl_prompt) {
        char *hpl = hola_prompt_build_hpl(
            &a->config, registry, a->session_id,
            a->config.model, a->config.provider_name,
            a->config.knowledge_graph);
        char *classic = hola_prompt_build_system_prompt(
            &a->config, registry, a->session_id,
            a->config.model, a->config.provider_name);
        unsigned min_savings = 10;
        const char *saving_env = getenv("HOLA_HPL_MIN_SAVINGS_PERCENT");
        if (saving_env && *saving_env) {
            char *end = NULL;
            unsigned long v = strtoul(saving_env, &end, 10);
            if (end != saving_env && *end == '\0' && v <= 100)
                min_savings = (unsigned)v;
        }
        bool use_hpl = hpl && *hpl &&
            (!classic || !*classic ||
             hola_prompt_candidate_saves_enough(classic, hpl, min_savings,
                                                NULL, NULL));
        char *rich = use_hpl ? hpl : classic;
        if (rich && *rich) {
            free(a->config.system_prompt);
            a->config.system_prompt = rich;
        } else {
            free(rich);
        }
        if (use_hpl) free(classic);
        else free(hpl);
    } else if (!a->config.skip_context_files || a->config.soul_md_path) {
        char *rich = hola_prompt_build_system_prompt(
            &a->config, registry, a->session_id,
            a->config.model, a->config.provider_name);
        if (rich && *rich) {
            free(a->config.system_prompt);
            a->config.system_prompt = rich;
        }
    }

    /* The session row stores the built prompt (persona, context files), the
     * one actually sent, so a resumed session sends the same bytes. */
    if (a->session_db) {
        hola_session_db_create_session(a->session_db, a->session_id,
                                         a->config.session_source,
                                         a->config.model,
                                         a->config.system_prompt);
    }

    /* Seed system prompt */
    if (a->config.system_prompt) {
        a->messages = hola_message_new(HOLA_ROLE_SYSTEM, a->config.system_prompt);
        a->cached_system_prompt = strdup(a->config.system_prompt);
    }

    return a;
}

static void run_log_reset(hola_agent_t *agent);

void hola_agent_destroy(hola_agent_t *agent) {
    if (!agent) return;
    hola_agent_config_clear(&agent->config);
    hola_message_chain_free(agent->messages);
    hola_context_store_close(agent->context_store);
    hola_hpl_frame_free(agent->frame);
    hola_str_array_free(agent->mcp_window);
    hola_str_array_free(agent->route_window);
    read_tracks_free(agent);
    free(agent->context_scope_id);
    free(agent->session_id);
    free(agent->cached_system_prompt);
    free(agent->run_plan_id);
    free(agent->runtime_issue);
    free(agent->repeat_last_key);
    run_log_reset(agent);
    free(agent->run_changed_paths);
    read_delta_free(agent);
    pending_images_clear(agent);
    pthread_mutex_destroy(&agent->lock);
    free(agent);
}

const char *hola_agent_session_id(const hola_agent_t *agent) {
    return agent ? agent->session_id : NULL;
}

const char *hola_agent_chat_id(const hola_agent_t *agent) {
    if (!agent) return NULL;
    return agent->context_scope_id ? agent->context_scope_id : agent->session_id;
}

void hola_agent_reset(hola_agent_t *agent) {
    if (!agent) return;
    set_runtime_issue(agent, NULL);
    hola_message_chain_free(agent->messages);
    agent->messages = NULL;
    agent->frame_msg = NULL;
    free(agent->repeat_last_key);
    agent->repeat_last_key = NULL;
    agent->repeat_last_stubbed = false;
    pending_images_clear(agent);
    read_delta_free(agent);
    if (agent->frame) hola_hpl_frame_reset(agent->frame);
    agent->plan_in_session = false;
    free(agent->run_plan_id);
    agent->run_plan_id = NULL;
    read_tracks_free(agent);
    hola_str_array_free(agent->route_window);
    agent->route_window = NULL;
    agent->api_call_count = 0;
    agent->interrupted = 0;
    if (agent->config.system_prompt) {
        agent->messages = hola_message_new(HOLA_ROLE_SYSTEM, agent->config.system_prompt);
    }
}

void hola_agent_set_system_prompt(hola_agent_t *agent,
                                    const char *system_prompt) {
    if (!agent) return;
    free(agent->config.system_prompt);
    agent->config.system_prompt = system_prompt ? strdup(system_prompt) : NULL;
    free(agent->cached_system_prompt);
    agent->cached_system_prompt = NULL;

    /* Replace existing system message */
    hola_message_t **cur = &agent->messages;
    while (*cur) {
        if ((*cur)->role == HOLA_ROLE_SYSTEM) {
            hola_message_t *dead = *cur;
            *cur = dead->next;
            dead->next = NULL;
            hola_message_free(dead);
            break;
        }
        cur = &(*cur)->next;
    }
    hola_message_t *sys = hola_message_new(HOLA_ROLE_SYSTEM, system_prompt);
    sys->next = agent->messages;
    agent->messages = sys;
}

void hola_agent_set_trace_dir(hola_agent_t *agent, const char *trace_dir) {
    if (!agent) return;
    free(agent->config.trace_dir);
    agent->config.trace_dir = trace_dir ? strdup(trace_dir) : NULL;
}

/* message list helpers */
static void append_message(hola_agent_t *agent, hola_message_t *msg) {
    if (!agent->messages) {
        agent->messages = msg;
        return;
    }
    hola_message_t *tail = agent->messages;
    while (tail->next) tail = tail->next;
    tail->next = msg;
    msg->prev = tail;
}

/* True for a real user message: user role, not a control nudge, volatile
 * frame, empty text, or internal "§state" note. */
static bool is_human_request(const hola_message_t *m) {
    return m && m->role == HOLA_ROLE_USER && !m->control && !m->volatile_tail &&
           m->content && *m->content && strncmp(m->content, "§state", 7) != 0;
}

/* Control nudges from the loop are user-role on the wire but are not the
 * user's words. They stay in this run only: never written to the session
 * store, so a resumed session cannot read them as real instructions. */
static void append_control_nudge(hola_agent_t *agent, hola_message_t *msg) {
    if (!msg) return;
    msg->control = true;
    append_message(agent, msg);
}

/* Forward declaration; defined just below. */
static const hola_tool_entry_t *find_tool_fuzzy(hola_tool_registry_t *reg,
                                                const char *name);

/* Build a hola_tool_call_t from a JSON object that contains "name" and
 * "arguments". Returns NULL if the shape is wrong. Caller owns root. */
static hola_tool_call_t *tool_call_from_json_obj(cJSON *root, const char *id) {
    cJSON *namej = cJSON_GetObjectItemCaseSensitive(root, "name");
    cJSON *argsj = cJSON_GetObjectItemCaseSensitive(root, "arguments");
    if (!cJSON_IsString(namej) || !namej->valuestring) return NULL;
    if (!cJSON_IsObject(argsj) && !cJSON_IsNull(argsj)) return NULL;
    return hola_tool_call_new(id, namej->valuestring, argsj);
}

/* Append extracted calls to resp->tools and trim trailing whitespace from
 * resp->content after blocks have been removed. */
static void attach_extracted_calls(hola_response_t *resp,
                                   hola_tool_call_t *head) {
    if (!head) return;
    if (!resp->tools) {
        resp->tools = head;
    } else {
        hola_tool_call_t *t = resp->tools;
        while (t->next) t = t->next;
        t->next = head;
    }
    if (resp->content) {
        size_t len = strlen(resp->content);
        while (len > 0 && isspace((unsigned char)resp->content[len - 1])) {
            resp->content[--len] = '\0';
        }
    }
}

/* Thinking is not an answer and not a tool call. Some endpoints and chat
 * templates deliver it inline in `content` instead of a separate reasoning
 * field: "<think>...</think>answer", or "...</think>answer" when the template
 * already opened the block, or an unclosed "<think>..." when the output was
 * cut off. Move it to resp->reasoning before anything parses `content`, so a
 * tool call drafted while thinking is never executed, thinking never becomes
 * the visible answer, and it is not stored or re-sent as answer text. */
static void append_reasoning(hola_response_t *resp, const char *text, size_t len) {
    while (len && isspace((unsigned char)*text)) { text++; len--; }
    while (len && isspace((unsigned char)text[len - 1])) len--;
    if (!len) return;
    size_t old = resp->reasoning ? strlen(resp->reasoning) : 0;
    char *n = realloc(resp->reasoning, old + len + 2);
    if (!n) return;
    if (old) n[old++] = '\n';
    memcpy(n + old, text, len);
    n[old + len] = '\0';
    resp->reasoning = n;
}

static void split_inline_thinking_pair(hola_response_t *resp,
                                       const char *open, const char *close) {
    size_t olen = strlen(open), clen = strlen(close);
    char *c = resp->content;
    if (!c) return;

    /* Closer with no opener before it: everything before it is thinking. */
    char *first_close = strstr(c, close);
    char *first_open = strstr(c, open);
    if (first_close && (!first_open || first_close < first_open)) {
        append_reasoning(resp, c, (size_t)(first_close - c));
        memmove(c, first_close + clen, strlen(first_close + clen) + 1);
    }

    char *o;
    while ((o = strstr(resp->content, open)) != NULL) {
        char *e = strstr(o + olen, close);
        if (!e) {                    /* unclosed: the rest is thinking */
            append_reasoning(resp, o + olen, strlen(o + olen));
            *o = '\0';
            break;
        }
        append_reasoning(resp, o + olen, (size_t)(e - (o + olen)));
        memmove(o, e + clen, strlen(e + clen) + 1);
    }
}

static void split_inline_thinking(hola_response_t *resp) {
    if (!resp || !resp->content) return;
    split_inline_thinking_pair(resp, "<think>", "</think>");
    split_inline_thinking_pair(resp, "<thinking>", "</thinking>");
    char *c = resp->content;
    size_t skip = 0;
    while (c[skip] && isspace((unsigned char)c[skip])) skip++;
    if (skip) memmove(c, c + skip, strlen(c + skip) + 1);
}

/* Some local reasoning models (Ornith, etc.) emit tool calls inside
 * <tool_call>...</tool_call> XML blocks instead of the OpenAI tool_calls
 * response field. Parse them out and attach them to the response so the
 * normal dispatch path can run them. Returns the number of tool calls
 * extracted; the XML blocks are removed from resp->content. */
static int extract_xml_tool_calls(hola_response_t *resp) {
    if (!resp || !resp->content) return 0;
    const char *start_tag = "<tool_call>";
    const char *end_tag = "</tool_call>";
    size_t start_len = strlen(start_tag);
    size_t end_len = strlen(end_tag);

    int count = 0;
    char *p = resp->content;
    hola_tool_call_t *head = NULL, *tail = NULL;

    while ((p = strstr(p, start_tag)) != NULL) {
        char *inner = p + start_len;
        char *end = strstr(inner, end_tag);
        if (!end) break;

        /* Trim whitespace around the inner JSON. */
        while (*inner && isspace((unsigned char)*inner)) inner++;
        char *inner_end = end;
        while (inner_end > inner && isspace((unsigned char)inner_end[-1])) inner_end--;
        size_t json_len = (size_t)(inner_end - inner);
        if (json_len == 0) { p = end + end_len; continue; }

        char *json = malloc(json_len + 1);
        if (!json) { p = end + end_len; continue; }
        memcpy(json, inner, json_len);
        json[json_len] = '\0';

        cJSON *root = cJSON_Parse(json);
        free(json);
        if (!root) { p = end + end_len; continue; }

        hola_tool_call_t *tc = tool_call_from_json_obj(root, "call_xml");
        cJSON_Delete(root);
        if (!tc) { p = end + end_len; continue; }

        if (head) { tail->next = tc; } else { head = tc; }
        tail = tc;
        count++;

        /* Remove the XML block from content by shifting the remainder. */
        memmove(p, end + end_len, strlen(end + end_len) + 1);
        /* p stays at same position to catch adjacent blocks. */
    }

    attach_extracted_calls(resp, head);
    return count;
}

/* Find the closing brace matching an opening '{' at start, respecting
 * quoted strings. Returns a pointer to the matching '}' or NULL. */
static char *find_matching_brace(const char *start) {
    if (!start || *start != '{') return NULL;
    int depth = 1;
    bool in_string = false;
    bool escape = false;
    const char *p = start + 1;
    while (*p) {
        char c = *p;
        if (escape) {
            escape = false;
        } else if (c == '\\') {
            escape = true;
        } else if (c == '"') {
            in_string = !in_string;
        } else if (!in_string) {
            if (c == '{') depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) return (char *)p;
            }
        }
        p++;
    }
    return NULL;
}

/* Some models (Qwen3 via certain templates, etc.) emit a plain JSON object
 * {"name": "...", "arguments": {...}} directly in the response content
 * without XML wrappers. Extract any such objects. */
static int extract_json_tool_calls(hola_response_t *resp) {
    if (!resp || !resp->content) return 0;

    int count = 0;
    char *p = resp->content;
    hola_tool_call_t *head = NULL, *tail = NULL;

    while (*p) {
        char *start = strchr(p, '{');
        if (!start) break;
        char *end = find_matching_brace(start);
        if (!end) break;

        size_t json_len = (size_t)(end - start + 1);
        char *json = malloc(json_len + 1);
        if (!json) { p = end + 1; continue; }
        memcpy(json, start, json_len);
        json[json_len] = '\0';

        cJSON *root = cJSON_Parse(json);
        free(json);
        if (!root) { p = end + 1; continue; }

        hola_tool_call_t *tc = tool_call_from_json_obj(root, "call_json");
        cJSON_Delete(root);
        if (!tc) { p = end + 1; continue; }

        if (head) { tail->next = tc; } else { head = tc; }
        tail = tc;
        count++;

        /* Remove the JSON object from content. */
        memmove(start, end + 1, strlen(end + 1) + 1);
        p = start;
    }

    attach_extracted_calls(resp, head);
    return count;
}

/* Qwen native tool-call format used by some chat templates:
 *   <function=name>
 *   <parameter=key>value</parameter>
 *   ...
 *   </function>
 * Values may be plain text or JSON. */
static int extract_qwen_tool_calls(hola_response_t *resp) {
    if (!resp || !resp->content) return 0;

    int count = 0;
    char *p = resp->content;
    hola_tool_call_t *head = NULL, *tail = NULL;

    while ((p = strstr(p, "<function=")) != NULL) {
        char *name_start = p + strlen("<function=");
        char *tag_end = strchr(name_start, '>');
        if (!tag_end) break;
        size_t name_len = (size_t)(tag_end - name_start);
        if (name_len == 0 || name_len > 127) { p = tag_end + 1; continue; }

        char name[128];
        memcpy(name, name_start, name_len);
        name[name_len] = '\0';

        char *func_start = p;
        char *func_end = strstr(tag_end, "</function>");
        if (!func_end) break;

        cJSON *args = cJSON_CreateObject();
        if (!args) { p = func_end + 1; continue; }

        char *inner = tag_end + 1;
        *func_end = '\0'; /* temporarily terminate for easier scanning */
        char *q = inner;
        while ((q = strstr(q, "<parameter=")) != NULL && q < func_end) {
            char *key_start = q + strlen("<parameter=");
            char *key_end = strchr(key_start, '>');
            if (!key_end) break;
            size_t key_len = (size_t)(key_end - key_start);
            if (key_len == 0 || key_len > 127) { q = key_end + 1; continue; }
            char key[128];
            memcpy(key, key_start, key_len);
            key[key_len] = '\0';

            char *val_start = key_end + 1;
            char *val_end = strstr(val_start, "</parameter>");
            if (!val_end) break;
            size_t val_len = (size_t)(val_end - val_start);

            /* Try to parse as JSON; otherwise store as string. */
            char *val = malloc(val_len + 1);
            if (!val) { q = val_end + 1; continue; }
            memcpy(val, val_start, val_len);
            val[val_len] = '\0';
            cJSON *jv = cJSON_Parse(val);
            if (!jv) jv = cJSON_CreateString(val);
            free(val);
            cJSON_AddItemToObject(args, key, jv);
            q = val_end + 1;
        }
        *func_end = '<'; /* restore */

        hola_tool_call_t *tc = hola_tool_call_new("call_qwen", name, args);
        cJSON_Delete(args);
        if (tc) {
            if (head) { tail->next = tc; } else { head = tc; }
            tail = tc;
            count++;
        }

        memmove(func_start, func_end + strlen("</function>"),
                strlen(func_end + strlen("</function>")) + 1);
        /* p stays at same position. */
    }

    attach_extracted_calls(resp, head);
    return count;
}

/* Dispatch to the selected content-based tool-call parser. The OpenAI
 * parser relies on the provider already populating resp->tools, so no
 * content extraction is needed for that path.  Hermes-style templates
 * typically use the same <tool_call> XML wrapper as our generic XML
 * parser, so they share that implementation. */
static int extract_content_tool_calls(hola_response_t *resp,
                                      hola_tool_call_parser_t parser) {
    switch (parser) {
    case HOLA_TOOL_CALL_PARSER_XML:
    case HOLA_TOOL_CALL_PARSER_HERMES:
        return extract_xml_tool_calls(resp);
    case HOLA_TOOL_CALL_PARSER_JSON:
        return extract_json_tool_calls(resp);
    case HOLA_TOOL_CALL_PARSER_QWEN:
        return extract_qwen_tool_calls(resp);
    case HOLA_TOOL_CALL_PARSER_OPENAI:
    default:
        return 0;
    }
}

/* Common hallucinated tool names -> real tool suggestions. */
static const char *suggest_tool_name(hola_tool_registry_t *reg,
                                     const char *name) {
    if (!name || !*name) return NULL;

    /* Known aliases / common hallucinations. */
    static const struct {
        const char *alias;
        const char *suggestion;
    } aliases[] = {
        {"cat",      "read_file"},
        {"ls",       "list_dir"},
        {"find",     "list_dir"},
        {"edit",     "edit_file"},
        {"write",    "write_file"},
        {"search",   "search_code"},
        {"grep",     "search_code"},
        {"execute",  "run_command"},
        {"shell",    "run_command"},
        {"patch",    "apply_patch"},
        {"replace",  "search_replace"},
        {NULL, NULL}
    };
    for (size_t i = 0; aliases[i].alias; i++) {
        if (strcasecmp(name, aliases[i].alias) == 0)
            return aliases[i].suggestion;
    }

    /* Fuzzy fallback. */
    const hola_tool_entry_t *best = find_tool_fuzzy(reg, name);
    return best ? best->name : NULL;
}

/* fuzzy tool lookup */
static const hola_tool_entry_t *find_tool_fuzzy(hola_tool_registry_t *reg,
                                                   const char *name) {
    const hola_tool_entry_t *exact = hola_tool_registry_lookup(reg, name);
    if (exact) return exact;
    /* Linear scan for case-insensitive or partial match */
    size_t n;
    hola_tool_entry_t **snap = hola_tool_registry_snapshot(reg, &n);
    const hola_tool_entry_t *best = NULL;
    int best_score = 0;
    for (size_t i = 0; i < n; i++) {
        int score = 0;
        const char *a = snap[i]->name;
        const char *b = name;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            score++;
            a++; b++;
        }
        if (score > best_score) { best_score = score; best = snap[i]; }
    }
    hola_tool_registry_snapshot_free(snap);
    return best_score >= 3 ? best : NULL;
}

static void budget_json_update(const hola_agent_t *agent,
                               unsigned prompt_tokens,
                               unsigned completion_tokens,
                               unsigned cached_prompt_tokens);

/* OpenAI-compatible providers require every role=tool message to belong to
 * the immediately preceding assistant tool-call group, and every assistant
 * tool call to have a matching tool result before the next non-tool message.
 * Context trimming/compression must preserve that protocol as an atomic unit. */
static bool assistant_has_tool_call_id(const hola_message_t *assistant,
                                       const char *tool_call_id) {
    if (!assistant || assistant->role != HOLA_ROLE_ASSISTANT ||
        !tool_call_id || !*tool_call_id)
        return false;
    for (const hola_tool_call_t *tc = assistant->tool_calls; tc; tc = tc->next)
        if (tc->id && strcmp(tc->id, tool_call_id) == 0) return true;
    return false;
}

static const hola_message_t *tool_result_owner(const hola_message_t *tool) {
    if (!tool || tool->role != HOLA_ROLE_TOOL) return NULL;
    const hola_message_t *m = tool->prev;
    while (m && m->role == HOLA_ROLE_TOOL) m = m->prev;
    return (m && m->role == HOLA_ROLE_ASSISTANT) ? m : NULL;
}

/* Defensive cleanup for histories produced by older buggy builds. New code
 * should never create these orphans, but dropping an unusable orphan result is
 * preferable to sending a request the provider will reject outright. */
static unsigned drop_orphan_tool_results(hola_agent_t *agent) {
    if (!agent) return 0;
    unsigned dropped = 0;
    hola_message_t *m = agent->messages;
    while (m) {
        hola_message_t *next = m->next;
        if (m->role == HOLA_ROLE_TOOL) {
            const hola_message_t *owner = tool_result_owner(m);
            if (!owner || !assistant_has_tool_call_id(owner, m->tool_call_id)) {
                hola_message_t *prev = m->prev;
                if (prev) prev->next = m->next; else agent->messages = m->next;
                if (m->next) m->next->prev = prev;
                m->prev = NULL;
                m->next = NULL;
                hola_message_free(m);
                dropped++;
            }
        }
        m = next;
    }
    return dropped;
}

/* An interrupted or aborted tool batch leaves an assistant message whose calls
 * were never all answered. Providers reject that, and Hola's own protocol
 * check refuses to send it, so the whole session would stay dead after a
 * Ctrl-C. Answer every unanswered call with a short "did not finish" result,
 * placed right after the group's existing results, so the conversation can
 * simply carry on. Returns how many results were added. */
static unsigned complete_incomplete_tool_groups(hola_agent_t *agent) {
    if (!agent) return 0;
    unsigned added = 0;
    for (hola_message_t *m = agent->messages; m; m = m->next) {
        if (m->role != HOLA_ROLE_ASSISTANT || !m->tool_calls) continue;
        hola_message_t *last = m;
        while (last->next && last->next->role == HOLA_ROLE_TOOL) last = last->next;
        for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
            if (!tc->id) continue;
            bool answered = false;
            for (const hola_message_t *q = m->next; q && q->role == HOLA_ROLE_TOOL; q = q->next)
                if (q->tool_call_id && strcmp(q->tool_call_id, tc->id) == 0) { answered = true; break; }
            if (answered) continue;
            hola_message_t *fill = hola_message_tool_result(
                tc->id, tc->name ? tc->name : "",
                "[interrupted] This tool call did not finish because the run was "
                "interrupted; no result is available. Run it again if it is still needed.");
            if (!fill) continue;
            fill->prev = last;
            fill->next = last->next;
            if (last->next) last->next->prev = fill;
            last->next = fill;
            last = fill;
            added++;
        }
    }
    return added;
}

static bool tool_protocol_history_valid(const hola_message_t *messages) {
    for (const hola_message_t *m = messages; m; m = m->next) {
        if (m->role == HOLA_ROLE_TOOL) {
            const hola_message_t *owner = tool_result_owner(m);
            if (!owner || !assistant_has_tool_call_id(owner, m->tool_call_id))
                return false;
        }
        if (m->role == HOLA_ROLE_ASSISTANT && m->tool_calls) {
            for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                bool matched = false;
                for (const hola_message_t *q = m->next;
                     q && q->role == HOLA_ROLE_TOOL; q = q->next) {
                    if (q->tool_call_id && tc->id &&
                        strcmp(q->tool_call_id, tc->id) == 0) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) return false;
            }
        }
    }
    return true;
}

/* compression */
static bool should_compress(hola_agent_t *agent) {
    if (!agent->config.compression_enabled) return false;
    unsigned threshold = hola_compression_threshold(
        agent->context_length,
        agent->config.compression_threshold_percent,
        agent->config.compression_minimum_tokens);
    unsigned tokens = hola_estimate_chain_tokens(agent->messages);
    return tokens >= threshold;
}

static int compress_context(hola_agent_t *agent,
                            hola_agent_callbacks_t *callbacks,
                            void *userdata) {
    /* Basic compression: summarize middle messages via LLM call */
    unsigned total = hola_message_chain_len(agent->messages);
    if (total <= 6) return -1; /* not enough to compress */

    /* Protect a small head and tail, but never split an assistant
     * tool_calls message from its contiguous role=tool results. The old fixed
     * 3/3 slicing could retain a tool result while summarizing away its owner,
     * producing provider errors such as "tool_call_id ... has no matching
     * assistant message with tool_calls". */
    hola_message_t *head = agent->messages;
    (void)hola_message_chain_tail(agent->messages); /* ensure chain validity */

    unsigned head_keep = total < 3 ? total : 3;
    hola_message_t *after_head = head;
    for (unsigned i = 0; after_head && i < head_keep; i++)
        after_head = after_head->next;
    while (after_head && after_head->role == HOLA_ROLE_TOOL) {
        head_keep++;
        after_head = after_head->next;
    }

    unsigned tail_start_index = total > 3 ? total - 3 : 0;
    hola_message_t *tail_start = head;
    for (unsigned i = 0; tail_start && i < tail_start_index; i++)
        tail_start = tail_start->next;
    while (tail_start && tail_start->role == HOLA_ROLE_TOOL &&
           tail_start_index > 0) {
        tail_start = tail_start->prev;
        tail_start_index--;
    }

    /* Keep the latest real user message word for word after the summary: move tail start back to it if it is in the middle. */
    {
        unsigned latest_idx = 0;
        bool found = false;
        unsigned i = 0;
        for (hola_message_t *m = head; m; m = m->next, i++) {
            if (is_human_request(m)) {
                latest_idx = i;
                found = true;
            }
        }
        if (found && latest_idx >= head_keep &&
            latest_idx < tail_start_index)
            tail_start_index = latest_idx;
    }

    /* If preserving complete protocol groups leaves no real middle section,
     * there is nothing safe/useful to summarize. */
    if (tail_start_index <= head_keep) return -1;

    /* Build summary prompt from middle messages. A long run has hundreds of messages here: with a small cap
     * each got a few dozen bytes and the summary lost the model's decisions and the files it wrote, so the
     * resumed model redid its work. The model's own text and its tool calls (paths, commands, files written)
     * carry that state; raw tool output is capped hardest. */
    size_t cap = 65536;
    char *summary_prompt = malloc(cap);
    if (!summary_prompt) return -1;
    size_t off = snprintf(summary_prompt, cap,
        "Convert the following turns into compact task state, not a transcript. "
        "Use only these sections when applicable: Objective; Completed; Decisions; "
        "Files created or changed (path and what it holds); Active files/symbols; "
        "Evidence/tests; Remaining; Constraints. "
        "Keep concrete paths, errors, test outcomes, and user constraints. "
        "Drop narration, repeated attempts, superseded details, and raw logs. "
        "Target <=1500 tokens.\n\n");
    if (off > cap) off = cap;
    int idx = 0;
    for (hola_message_t *m = head;
         m && idx < (int)tail_start_index; m = m->next, idx++) {
        if (idx < (int)head_keep) continue; /* skip protected head */
        const char *role = hola_role_str(m->role);
        char *with_calls = NULL;
        if (m->role == HOLA_ROLE_ASSISTANT && m->tool_calls) {
            hola_sb_t sb;
            hola_sb_init(&sb);
            hola_sb_add(&sb, m->content ? m->content : "");
            for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
                hola_sb_addf(&sb, "\n-> %s(%.300s)", tc->name ? tc->name : "tool", args ? args : "");
                free(args);
            }
            with_calls = hola_sb_take(&sb);
        }
        const char *content = with_calls ? with_calls : (m->content ? m->content : "");
        /* Share the remaining budget across ALL middle messages. A verbose
         * early build log must not hide newer outcomes from the summarizer.
         * Keep both ends of oversized results: command status is usually at
         * the start, while test verdicts and timeout notices are at the end. */
        size_t remaining = (size_t)((int)tail_start_index - idx);
        size_t share = (cap - off - 1) / remaining;
        size_t overhead = strlen(role) + 3; /* role, colon, space, newline */
        if (share <= overhead) { free(with_calls); break; }
        size_t budget = share - overhead;
        if (m->role == HOLA_ROLE_TOOL && budget > 600) budget = 600;
        size_t len = strlen(content);
        const char *omitted = "\n[... omitted ...]\n";
        size_t marker_len = strlen(omitted);
        int n;
        if (len > budget && budget > marker_len) {
            size_t head_len = (budget - marker_len) / 2;
            size_t tail_len = budget - marker_len - head_len;
            n = snprintf(summary_prompt + off, cap - off, "%s: %.*s%s%.*s\n",
                         role, (int)head_len, content, omitted,
                         (int)tail_len, content + len - tail_len);
        } else {
            n = snprintf(summary_prompt + off, cap - off, "%s: %.*s\n",
                         role, (int)budget, content);
        }
        free(with_calls);
        if (n > 0) off += n;
        if (off > cap) off = cap;
    }

    /* Call model for summary */
    hola_message_t *summ_msg = hola_message_new(HOLA_ROLE_USER, summary_prompt);
    hola_message_t *tmp_chain = hola_message_new(HOLA_ROLE_SYSTEM,
        "You are a summarizer. Produce only compact, durable task state.");
    tmp_chain->next = summ_msg;
    summ_msg->prev = tmp_chain;

    if (!request_fits_budget(agent, tmp_chain, NULL)) {
        hola_message_chain_free(tmp_chain);
        free(summary_prompt);
        return -1;
    }
    /* A reasoning model counts its thinking inside max_tokens: at a high level 1024 tokens can all go to
     * reasoning and leave no summary, which failed compression silently. Summarise at a low level (only
     * when the profile sets one, so models without reasoning get no new field) with room to spare. */
    const char *saved_effort = agent->provider ? agent->provider->reasoning_effort : NULL;
    if (agent->provider && hola_reasoning_level_valid(getenv("HOLA_REASONING_STRENGTH")))
        agent->provider->reasoning_effort = "low";
    hola_response_t *resp = NULL;
    int rc = hola_provider_chat(agent->provider, agent->config.model,
                                   tmp_chain, NULL,
                                   0.2f, 4096, &resp);
    if (agent->provider) agent->provider->reasoning_effort = saved_effort;
    hola_message_chain_free(tmp_chain);
    free(summary_prompt);

    if (rc != 0 || !resp || !resp->content) {
        hola_response_free(resp);
        return -1;
    }

    /* Compression is a provider call too. Attribute it to the old session
     * before rotating so the session chain preserves complete usage. */
    agent->api_call_count++;
    if (agent->session_db) {
        hola_session_db_record_api_call(agent->session_db, agent->session_id,
                                        resp->prompt_tokens,
                                        resp->completion_tokens, 0,
                                        resp->cached_prompt_tokens);
    }
    budget_json_update(agent, resp->prompt_tokens, resp->completion_tokens,
                       resp->cached_prompt_tokens);
    record_run_usage(agent, resp);

    /* Rotate session */
    char new_id[64];
    make_session_id(new_id, sizeof(new_id));
    if (agent->session_db) {
        hola_session_db_rotate_session(agent->session_db,
                                          agent->session_id, new_id,
                                          "compression");
    }
    free(agent->session_id);
    agent->session_id = strdup(new_id);

    /* Rebuild messages: head + summary + tail */
    hola_message_t *new_head = NULL, *new_tail = NULL;
    idx = 0;
    for (hola_message_t *m = head;
         m && idx < (int)head_keep; m = m->next, idx++) {
        hola_message_t *cpy = hola_message_dup(m);
        if (!new_head) new_head = cpy;
        if (new_tail) { new_tail->next = cpy; cpy->prev = new_tail; }
        new_tail = cpy;
    }
    /* Insert summary as assistant message */
    hola_message_t *summary_msg = hola_message_new(HOLA_ROLE_ASSISTANT, resp->content);
    if (!new_head) new_head = summary_msg;
    if (new_tail) { new_tail->next = summary_msg; summary_msg->prev = new_tail; }
    new_tail = summary_msg;

    /* Append tail messages */
    idx = 0;
    for (hola_message_t *m = head; m; m = m->next, idx++) {
        if (idx < (int)tail_start_index) continue;
        hola_message_t *cpy = hola_message_dup(m);
        if (!new_head) new_head = cpy;
        if (new_tail) { new_tail->next = cpy; cpy->prev = new_tail; }
        new_tail = cpy;
    }

    hola_message_chain_free(agent->messages);
    agent->messages = new_head;

    char *summary = (resp && resp->content) ? strdup(resp->content) : NULL;
    if (callbacks && callbacks->on_compression)
        callbacks->on_compression(summary ? summary : "", userdata);
    free(summary);

    hola_response_free(resp);

    return 0;
}


static bool token_efficient_runtime_enabled(void);

static unsigned clamp_unsigned(unsigned v, unsigned lo, unsigned hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Input tokens the model can take: its context window minus the room kept for
 * its own reply and a 5% margin for estimator error. This is the hard limit on
 * a request budget; the budget itself defaults lower (see below) and every
 * history budget is a share of it. */
static unsigned model_input_tokens(const hola_agent_t *agent) {
    unsigned ctx = agent && agent->context_length ? agent->context_length : 128000;
    unsigned out = agent && agent->config.max_tokens ? agent->config.max_tokens : 4096;
    uint64_t reserve = (uint64_t)out + ctx / 20;
    return (uint64_t)ctx > reserve + 4000
               ? ctx - (unsigned)reserve
               : ctx / 2;
}

/* Default cap on prompt tokens per request. Sending more than this on every
 * turn of a long run is what costs money, so it is a deliberate ceiling; a
 * profile's request_token_budget (or HOLA_REQUEST_TOKEN_BUDGET) raises or
 * lowers it, and a model whose window is smaller is limited to that window. */
#define HOLA_DEFAULT_REQUEST_BUDGET 16000

static unsigned request_token_budget(const hola_agent_t *agent) {
    if (!token_efficient_runtime_enabled()) return 0;
    unsigned window = model_input_tokens(agent);
    unsigned def = agent && agent->config.request_token_budget
                       ? agent->config.request_token_budget
                       : (window < HOLA_DEFAULT_REQUEST_BUDGET ? window : HOLA_DEFAULT_REQUEST_BUDGET);
    unsigned requested = hola_env_uint_range("HOLA_REQUEST_TOKEN_BUDGET", def, 1000, 4000000);
    return requested < window ? requested : window;
}

unsigned hola_agent_request_budget(const hola_agent_t *agent) {
    return request_token_budget(agent);
}

/* True when someone chose the ceiling (a profile's request_token_budget or HOLA_REQUEST_TOKEN_BUDGET): then it is a hard limit.
 * The built-in default is a cost target, not a promise: see the oversize handling where a request is sized. */
static bool request_budget_is_explicit(const hola_agent_t *agent) {
    const char *env = getenv("HOLA_REQUEST_TOKEN_BUDGET");
    return (agent && agent->config.request_token_budget) || (env && *env);
}

/* Tokens of the schemas that count against the request budget. The built-in tools are a fixed cost of the harness, not
 * something the user can trade against conversation, so only external (MCP) schemas are charged, and only while they are
 * deferred and loaded per task: sent as the default fixed array they are a cached fixed cost too, and charging them let a
 * large MCP server (87 schemas, ~14k tokens) squeeze the conversation out of the 16k default. Without an agent, all. */
static unsigned tool_schema_tokens(const hola_agent_t *agent, const cJSON *tools);
static bool budget_trim_is_external(const hola_agent_t *agent, const cJSON *item);
static unsigned tool_schema_tokens(const hola_agent_t *agent, const cJSON *tools) {
    if (!tools) return 0;
    unsigned n = 0;
    bool mcp_deferred = agent && hola_convergence_mcp_deferred(&agent->config.convergence_policy);
    const cJSON *item;
    cJSON_ArrayForEach(item, tools) {
        if (agent && (!mcp_deferred || !budget_trim_is_external(agent, item))) continue;
        char *s = cJSON_PrintUnformatted((cJSON *)item);
        if (!s) continue;
        n += hola_estimate_tokens(s);
        free(s);
    }
    return n;
}

static bool request_fits_budget(const hola_agent_t *agent,
                                const hola_message_t *messages, const cJSON *tools) {
    unsigned budget = request_token_budget(agent);
    return !budget || (uint64_t)hola_estimate_chain_tokens(messages) +
                     tool_schema_tokens(agent, tools) <= budget;
}

static void append_context_metric(const hola_agent_t *agent, unsigned turn,
                                  unsigned message_tokens,
                                  unsigned tools_tokens,
                                  unsigned visible_tools,
                                  unsigned budget,
                                  bool compacted,
                                  unsigned trimmed) {
    if (!agent || !token_efficient_runtime_enabled()) return;
    const char *root = agent->config.project_root;
    if (!root || !*root) return;
    const char *gate = getenv("HOLA_CONTEXT_METRICS");
    if (gate && (*gate == '0' || *gate == 'n' || *gate == 'N' ||
                 *gate == 'f' || *gate == 'F')) return;

    char dir[PATH_MAX], path[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/.hola", root);
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/.hola/context-metrics.jsonl", root);
    FILE *f = fopen(path, "ab");
    if (!f) return;
    unsigned total = message_tokens + tools_tokens;
    fprintf(f,
            "{\"session\":\"%s\",\"turn\":%u,\"message_tokens\":%u,"
            "\"tool_schema_tokens\":%u,\"total_tokens\":%u,"
            "\"visible_tools\":%u,\"budget\":%u,\"over_budget\":%s,"
            "\"compacted\":%s,\"tools_trimmed\":%u,"
            "\"cold_records\":%u,\"cold_bytes\":%llu,"
            "\"ws_entries\":%u,\"ws_tokens\":%u,\"ws_promotions\":%u,"
            "\"ws_evictions\":%u,\"ws_decider_calls\":%u,\"ws_decider_vetoes\":%u,"
            "\"ws_decider_answers\":%u,\"ws_decider_last\":\"%s\",\"ws_decider_last_conf\":%.4f,"
            "\"repeat_asks\":%u,\"repeat_flags\":%u,\"reasoning\":\"%s\",\"tool_routing\":\"%s\","
            "\"repeat_stubs\":%u,\"repeat_tokens_saved\":%llu,"
            "\"read_delta_hits\":%u,\"read_delta_tokens_saved\":%llu}\n",
            agent->session_id ? agent->session_id : "",
            turn, message_tokens, tools_tokens, total, visible_tools, budget,
            (budget && total > budget) ? "true" : "false",
            compacted ? "true" : "false", trimmed,
            agent->run_context_spilled_records, agent->run_context_spilled_bytes,
            agent->ws_entries, agent->ws_tokens, agent->run_ws_promotions,
            agent->run_ws_evictions, agent->run_ws_decider_calls,
            agent->run_ws_decider_vetoes, agent->run_ws_decider_answers,
            agent->ws_decider_last, agent->ws_decider_last_conf,
            agent->run_repeat_asks, agent->run_repeat_flags,
            agent->reasoning_choice ? agent->reasoning_choice : "",
            agent->tool_routing_choice ? agent->tool_routing_choice : "",
            agent->run_repeat_stubs, agent->run_repeat_tokens_saved,
            agent->run_read_delta_hits, agent->run_read_delta_tokens_saved);
    fclose(f);
}

static void prepend_context_meta_tools(const hola_agent_t *agent, cJSON **tools);
static bool working_set_shed_one(hola_agent_t *agent);
static unsigned spill_cold_history(hola_agent_t *agent, const char *task_text);
static unsigned purge_consumed_internal_retrievals(hola_agent_t *agent);

/* Prefer conversation compaction; then, only when ranked filtering is active,
 * trim lowest-ranked schemas from the tail. High-value/core tools stay first. */
/* Tools that request-budget trimming must keep: retrieval/discovery meta
 * tools and anything that can change state (project write, shell). */
static bool budget_trim_protected(const hola_agent_t *agent, const cJSON *item) {
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "function");
    const cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive((cJSON *)fn, "name") : NULL;
    if (!cJSON_IsString(nm) || !nm->valuestring) return false;
    const char *name = nm->valuestring;
    if (!strcmp(name, "tool_search") || !strcmp(name, "context_search") ||
        !strcmp(name, "context_get"))
        return true;
    if (!agent || !agent->registry) return false;
    const hola_tool_entry_t *e = hola_tool_registry_lookup(agent->registry, name);
    return e && (e->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
                 e->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC);
}

/* True for a tool that comes from an external (MCP) server. */
static bool budget_trim_is_external(const hola_agent_t *agent, const cJSON *item) {
    const cJSON *fn = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "function");
    const cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive((cJSON *)fn, "name") : NULL;
    if (!cJSON_IsString(nm) || !nm->valuestring || !agent || !agent->registry) return false;
    const hola_tool_entry_t *e = hola_tool_registry_lookup(agent->registry, nm->valuestring);
    return e && e->toolset && !strncmp(e->toolset, "mcp:", 4);
}

/* The readable part of a provider error body: error.message from a JSON (or SSE "data: {...}") body, else the body itself. */
static char *provider_error_text(const char *body) {
    if (!body || !*body) return strdup("Provider request failed");
    const char *json = body;
    while (*json == ' ' || *json == '\n' || *json == '\r' || *json == '\t') json++;
    if (strncmp(json, "data:", 5) == 0) json += 5;
    cJSON *root = cJSON_Parse(json);
    const cJSON *err = root ? cJSON_GetObjectItemCaseSensitive(root, "error") : NULL;
    const cJSON *msg = cJSON_IsObject(err) ? cJSON_GetObjectItemCaseSensitive((cJSON *)err, "message")
                                           : (cJSON_IsString(err) ? err : NULL);
    char *out = cJSON_IsString(msg) && msg->valuestring && *msg->valuestring ? strdup(msg->valuestring) : strdup(body);
    cJSON_Delete(root);
    return out;
}

typedef struct {
    bool compacted;
    unsigned trimmed;
} request_budget_adjustment_t;

static request_budget_adjustment_t enforce_request_budget(hola_agent_t *agent,
                                   hola_convergence_run_t *conv,
                                   cJSON **tools,
                                   const hola_agent_callbacks_t *callbacks,
                                   void *userdata,
                                   unsigned frame_reserve,
                                   const char *task_text, bool tools_allowed) {
    request_budget_adjustment_t adjustment = {0};
    if (!agent || !tools) return adjustment;
    unsigned ceiling = request_token_budget(agent);
    if (!ceiling) return adjustment;
    unsigned budget = ceiling > frame_reserve ? ceiling - frame_reserve : 0;

    unsigned msg = hola_estimate_chain_tokens(agent->messages);
    unsigned tt = tool_schema_tokens(agent, *tools);
    bool compacted = false;
    unsigned trimmed = 0;

    while (msg + tt > budget && agent->ws_entries &&
           working_set_shed_one(agent)) {
        spill_cold_history(agent, task_text);
        msg = hola_estimate_chain_tokens(agent->messages);
    }

    if (msg + tt > budget) {
        if (compress_context(agent, (hola_agent_callbacks_t *)callbacks, userdata) == 0) {
            compacted = true;
            cJSON_Delete(*tools);
            *tools = tools_allowed
                ? hola_convergence_build_tools(
                      conv, agent->registry,
                      (const char **)agent->config.enabled_toolsets,
                      (const char **)agent->config.disabled_toolsets)
                : NULL;
            if (tools_allowed) prepend_context_meta_tools(agent, tools);
            msg = hola_estimate_chain_tokens(agent->messages);
            tt = tool_schema_tokens(agent, *tools);
        }
    }

    if (msg + tt > budget &&
        agent->config.convergence_policy.dynamic_tool_filtering && *tools) {
        /* Shed only optional tools, lowest-ranked first. Action tools (project
         * write, shell) and the discovery/retrieval meta tools are never
         * trimmed: removing them cannot fix a message-size overrun (a schema
         * is ~100 tokens) and leaves the model unable to write or run
         * anything without a tool_search round trip. */
        /* External (MCP) schemas go first: a server with dozens of tools must
         * not push the local read/search tools out of the catalog, which
         * leaves the model reading files through the shell. */
        for (int pass = 0; pass < 2; pass++) {
        int i = cJSON_GetArraySize(*tools) - 1;
        while (msg + tt > budget && cJSON_GetArraySize(*tools) > 8 && i >= 0) {
            cJSON *item = cJSON_GetArrayItem(*tools, i);
            if (pass == 0 && !budget_trim_is_external(agent, item)) { i--; continue; }
            if (budget_trim_protected(agent, item)) { i--; continue; }
            cJSON_DeleteItemFromArray(*tools, i);
            i--;
            trimmed++;
            tt = tool_schema_tokens(agent, *tools);
        }
        }
    }

    adjustment.compacted = compacted;
    adjustment.trimmed = trimmed;
    return adjustment;
}

static void frame_seed_from_history(hola_agent_t *agent);

int hola_agent_load_session(hola_agent_t *agent, const char *session_id) {
    if (!agent || !agent->session_db || !session_id) return -1;
    hola_message_t *msgs = hola_session_db_load_thread_messages(agent->session_db, session_id, true);
    /* An empty session (placeholder or new) is valid to load: it simply has
     * no messages yet. In that case we still restore the stored system prompt
     * and take over the session id. */

    /* Restore the original system prompt stored in the sessions row.
     * The message chain stored in the DB does not include the system prompt,
     * so without this step the resumed session would run without instructions. */
    char *stored_system = hola_session_db_get_system_prompt(agent->session_db, session_id);

    hola_message_chain_free(agent->messages);
    agent->messages = msgs;

    if (stored_system && *stored_system) {
        /* Remove any existing system message from the loaded chain. */
        hola_message_t **cur = &agent->messages;
        while (*cur) {
            if ((*cur)->role == HOLA_ROLE_SYSTEM) {
                hola_message_t *dead = *cur;
                *cur = dead->next;
                if (*cur) (*cur)->prev = dead->prev;
                dead->next = NULL;
                hola_message_free(dead);
            } else {
                cur = &(*cur)->next;
            }
        }
        /* Prepend the stored system prompt. */
        hola_message_t *sys = hola_message_new(HOLA_ROLE_SYSTEM, stored_system);
        if (agent->messages) agent->messages->prev = sys;
        sys->next = agent->messages;
        agent->messages = sys;

        /* Also update the agent's cached system prompt so later resets match. */
        free(agent->cached_system_prompt);
        agent->cached_system_prompt = stored_system;
        free(agent->config.system_prompt);
        agent->config.system_prompt = strdup(stored_system);
    } else {
        free(stored_system);
    }

    free(agent->session_id);
    agent->session_id = strdup(session_id);
    hola_str_array_free(agent->mcp_window);
    agent->mcp_window = NULL;
    hola_str_array_free(agent->route_window);
    agent->route_window = NULL;
    free(agent->runtime_issue);
    agent->runtime_issue = hola_session_db_get_runtime_issue(agent->session_db, session_id);
    free(agent->context_scope_id);
    agent->context_scope_id = strdup(session_id);
    frame_seed_from_history(agent);
    return 0;
}

/* Helper: set a numeric key, creating or replacing as needed. */
static void budget_set_num(cJSON *obj, const char *key, double val) {
    cJSON *existing = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (existing) {
        cJSON_SetNumberValue(existing, val);
    } else {
        cJSON_AddNumberToObject(obj, key, val);
    }
}

/* Update <root>/.hola/budget.json with accumulated token usage.
 * Lives under .hola/ so the context scanner never treats it as project
 * source (a budget.json in the root got indexed and read by the model).
 * Minimal: read existing JSON (if any), add this response's tokens, write back. */
static void budget_json_update(const hola_agent_t *agent,
                               unsigned prompt_tokens,
                               unsigned completion_tokens,
                               unsigned cached_prompt_tokens) {
    if (!agent || (prompt_tokens == 0 && completion_tokens == 0)) return;
    const char *root = agent->config.project_root;
    if (!root || !*root) return;

    char path[4096], legacy[4096];
    snprintf(path, sizeof(path), "%s/.hola", root);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/.hola/budget.json", root);
    snprintf(legacy, sizeof(legacy), "%s/budget.json", root);
    if (access(path, F_OK) != 0 && access(legacy, F_OK) == 0)
        rename(legacy, path);  /* one-time move of pre-.hola budgets */

    /* Read existing budget or start fresh */
    cJSON *budget = NULL;
    char *budget_text = hola_read_file(path, 1024 * 1024 - 1, NULL);
    if (budget_text) {
        budget = cJSON_Parse(budget_text);
        free(budget_text);
    }
    if (!budget) budget = cJSON_CreateObject();

    /* Accumulate */
    cJSON *j_pt = cJSON_GetObjectItemCaseSensitive(budget, "total_prompt_tokens");
    cJSON *j_ct = cJSON_GetObjectItemCaseSensitive(budget, "total_completion_tokens");
    cJSON *j_tt = cJSON_GetObjectItemCaseSensitive(budget, "total_tokens");
    cJSON *j_cp = cJSON_GetObjectItemCaseSensitive(budget, "total_cached_prompt_tokens");

    unsigned pt = (cJSON_IsNumber(j_pt) ? (unsigned)j_pt->valuedouble : 0) + prompt_tokens;
    unsigned ct = (cJSON_IsNumber(j_ct) ? (unsigned)j_ct->valuedouble : 0) + completion_tokens;
    unsigned tt = (cJSON_IsNumber(j_tt) ? (unsigned)j_tt->valuedouble : 0) + prompt_tokens + completion_tokens;
    unsigned cp = (cJSON_IsNumber(j_cp) ? (unsigned)j_cp->valuedouble : 0) + cached_prompt_tokens;

    budget_set_num(budget, "total_prompt_tokens", pt);
    budget_set_num(budget, "total_completion_tokens", ct);
    budget_set_num(budget, "total_tokens", tt);
    budget_set_num(budget, "total_cached_prompt_tokens", cp);

    /* Track per-session breakdown */
    cJSON *sessions = cJSON_GetObjectItemCaseSensitive(budget, "sessions");
    if (!sessions) {
        sessions = cJSON_CreateObject();
        cJSON_AddItemToObject(budget, "sessions", sessions);
    }
    char sid[64];
    snprintf(sid, sizeof(sid), "%s", agent->session_id ? agent->session_id : "unknown");
    cJSON *sess = cJSON_GetObjectItemCaseSensitive(sessions, sid);
    if (!sess) {
        sess = cJSON_CreateObject();
        cJSON_AddItemToObject(sessions, sid, sess);
    }
    cJSON *s_pt = cJSON_GetObjectItemCaseSensitive(sess, "prompt_tokens");
    cJSON *s_ct = cJSON_GetObjectItemCaseSensitive(sess, "completion_tokens");
    unsigned s_ptv = (cJSON_IsNumber(s_pt) ? (unsigned)s_pt->valuedouble : 0) + prompt_tokens;
    unsigned s_ctv = (cJSON_IsNumber(s_ct) ? (unsigned)s_ct->valuedouble : 0) + completion_tokens;
    budget_set_num(sess, "prompt_tokens", s_ptv);
    budget_set_num(sess, "completion_tokens", s_ctv);

    /* Write back */
    char *out = cJSON_Print(budget);
    cJSON_Delete(budget);
    if (out) {
        FILE *wf = fopen(path, "wb");
        if (wf) {
            fputs(out, wf);
            fputc('\n', wf);
            fclose(wf);
        }
        free(out);
    }
}


static bool token_efficient_runtime_enabled(void) {
    const char *v = hola_env_get("HOLA_TOKEN_EFFICIENT");
    return !(v && (*v == '0' || *v == 'n' || *v == 'N' ||
                   *v == 'f' || *v == 'F'));
}


static bool context_search_runtime_enabled(const hola_agent_t *agent) {
    if (!agent || !agent->context_store || !token_efficient_runtime_enabled()) return false;
    const char *v = hola_env_get("HOLA_CONTEXT_SEARCH");
    return !(v && (*v == '0' || *v == 'n' || *v == 'N' ||
                   *v == 'f' || *v == 'F'));
}

/* Recent-history window kept hot before older turns spill to the cold store. */
static unsigned hot_history_token_budget(const hola_agent_t *agent) {
    unsigned share = request_token_budget(agent);
    if (!share) share = model_input_tokens(agent);
    unsigned floor = share / 2 < 7000 ? share / 2 : 7000;   /* a small budget scales the floor down */
    unsigned def = share / 100 * 45 > floor ? share / 100 * 45 : floor;
    return hola_env_uint_range("HOLA_HOT_HISTORY_TOKENS", def, 1000, 4000000);
}

static cJSON *context_search_schema(void) {
    return cJSON_Parse(
        "{\"type\":\"function\",\"function\":{"
        "\"name\":\"context_search\","
        "\"description\":\"Search prior user requests from project sessions and older task evidence moved out of the hot prompt. Use this to recover requested features, decisions, test results, or file facts.\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{"
        "\"query\":{\"type\":\"string\",\"description\":\"What prior fact, decision, file, error, test, or tool result to recover\"},"
        "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":8,\"description\":\"Maximum compact matches; default 5\"},"
        "\"scope\":{\"type\":\"string\",\"enum\":[\"current\",\"all\"],\"description\":\"Current task/conversation by default; all searches the project context store\",\"default\":\"current\"}"
        "},\"required\":[\"query\"]}}}");
}

static cJSON *context_get_schema(void) {
    return cJSON_Parse(
        "{\"type\":\"function\",\"function\":{"
        "\"name\":\"context_get\","
        "\"description\":\"Fetch one exact prior user message or archived context record returned by context_search.\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{"
        "\"id\":{\"type\":\"string\",\"description\":\"ctx-* record id returned by context_search\"},"
        "\"max_bytes\":{\"type\":\"integer\",\"minimum\":512,\"maximum\":8192,\"description\":\"Maximum content bytes to return; default 4096\"}"
        "},\"required\":[\"id\"]}}}");
}

static void prepend_context_meta_tools(const hola_agent_t *agent, cJSON **tools) {
    if (!tools || !context_search_runtime_enabled(agent)) return;
    cJSON *merged = cJSON_CreateArray();
    if (!merged) return;
    cJSON *search = context_search_schema();
    cJSON *get = context_get_schema();
    if (search) cJSON_AddItemToArray(merged, search);
    if (get) cJSON_AddItemToArray(merged, get);
    if (*tools) {
        cJSON *item;
        cJSON_ArrayForEach(item, *tools)
            cJSON_AddItemToArray(merged, cJSON_Duplicate(item, 1));
        cJSON_Delete(*tools);
    }
    *tools = merged;
}

static unsigned message_estimated_tokens(const hola_message_t *m) {
    if (!m) return 0;
    /* Wire size: reasoning is kept for the session log but never re-sent to
     * the provider, so it must not count against the request. */
    unsigned n = hola_estimate_tokens(m->content ? m->content : "") + 4;
    for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
        n += hola_estimate_tokens(tc->name ? tc->name : "") + 3;
        char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
        if (args) { n += hola_estimate_tokens(args); free(args); }
    }
    return n;
}

static char *message_for_context_store(const hola_message_t *m) {
    if (!m) return NULL;
    /* Spilled text keeps an "[N image(s) attached]" marker; base64 never leaves
     * the request. */
    char *stored = hola_message_text_for_store(m);
    const char *text = stored ? stored : m->content;
    size_t cap = (text ? strlen(text) : 0) +
                 (m->reasoning ? strlen(m->reasoning) : 0) + 512;
    for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
        cap += (tc->name ? strlen(tc->name) : 0) + 256;
        char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
        if (args) { cap += strlen(args); free(args); }
    }
    char *out = calloc(1, cap + 1);
    if (!out) {
        free(stored);
        return NULL;
    }
    size_t off = snprintf(out, cap, "role=%s\n", hola_role_str(m->role));
    if (text && *text)
        off += snprintf(out + off, cap - off, "%s", text);
    if (m->reasoning && *m->reasoning && off < cap)
        off += snprintf(out + off, cap - off, "\n[reasoning]\n%s", m->reasoning);
    for (const hola_tool_call_t *tc = m->tool_calls; tc && off < cap; tc = tc->next) {
        char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
        off += snprintf(out + off, cap - off, "\n[tool_call %s] %s",
                        tc->name ? tc->name : "?", args ? args : "{}");
        free(args);
    }
    free(stored);
    return out;
}

static unsigned archive_message_range(hola_agent_t *agent,
                                      hola_message_t *start,
                                      hola_message_t *end) {
    if (!agent || !agent->context_store || !start || !end) return 0;
    unsigned count = 0;
    for (hola_message_t *m = start; m; m = m->next) {
        char *body = message_for_context_store(m);
        if (body && *body) {
            const char *kind = m->role == HOLA_ROLE_USER ? "user" :
                               m->role == HOLA_ROLE_ASSISTANT ? "assistant" :
                               m->role == HOLA_ROLE_TOOL ? "tool_result" : "system";
            const char *source = (m->role == HOLA_ROLE_TOOL && m->name) ? m->name : kind;
            char *id = hola_context_store_add(agent->context_store, kind, source,
                                              agent->context_scope_id, body);
            if (id) {
                agent->run_context_spilled_records++;
                agent->run_context_spilled_bytes += strlen(body);
                count++;
                free(id);
            }
        }
        free(body);
        if (m == end) break;
    }
    return count;
}

/* The immediately preceding conversational exchange is active working state,
 * not cold history. A short follow-up such as "merge it", "do that", or
 * "the second one" depends on this exact exchange and must never need a
 * context_search round-trip merely because the older transcript crossed the
 * hot-history budget. Return the previous user message when available so the
 * complete user -> assistant exchange (including any intervening tool
 * protocol messages) stays structurally valid. */
static hola_message_t *immediate_dialogue_exchange_start(hola_message_t *pinned) {
    if (!pinned || pinned->role != HOLA_ROLE_USER) return NULL;

    hola_message_t *prev_assistant = pinned->prev;
    while (prev_assistant && prev_assistant->role != HOLA_ROLE_ASSISTANT &&
           prev_assistant->role != HOLA_ROLE_SYSTEM)
        prev_assistant = prev_assistant->prev;
    if (!prev_assistant || prev_assistant->role != HOLA_ROLE_ASSISTANT) return NULL;

    hola_message_t *prev_user = prev_assistant->prev;
    while (prev_user && prev_user->role != HOLA_ROLE_USER &&
           prev_user->role != HOLA_ROLE_SYSTEM)
        prev_user = prev_user->prev;
    return (prev_user && prev_user->role == HOLA_ROLE_USER)
        ? prev_user : prev_assistant;
}

/* The objective is not the only piece of state that must survive hot-history
 * spill. Once the agent changes the project, that mutation is a new fact
 * about the world. If we hard-pin only the original user task but archive the
 * edit that satisfied it, the model can see "do X" after forgetting "X was
 * already done" and naturally starts the task again.
 *
 * Keep only the latest state-changing assistant tool-call group. Retaining
 * from that call through the recent tail also keeps its tool result and later
 * verification evidence without pinning every old edit/read forever. */
static bool assistant_has_state_mutation(const hola_agent_t *agent,
                                         const hola_message_t *message) {
    if (!agent || !agent->registry || !message ||
        message->role != HOLA_ROLE_ASSISTANT)
        return false;

    for (const hola_tool_call_t *tc = message->tool_calls; tc; tc = tc->next) {
        if (!tc->name) continue;
        const hola_tool_entry_t *entry = hola_tool_registry_lookup(agent->registry, tc->name);
        if (!entry) continue;
        hola_tool_effect_t effect = entry->metadata.effect;
        if (effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
            effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE)
            return true;
    }
    return false;
}

static hola_message_t *latest_mutation_anchor(const hola_agent_t *agent,
                                               hola_message_t *pinned) {
    if (!agent || !pinned) return NULL;
    hola_message_t *latest = NULL;
    for (hola_message_t *m = pinned->next; m; m = m->next)
        if (assistant_has_state_mutation(agent, m)) latest = m;
    return latest;
}

/* True when earlier occurs at or before later in the current forward chain. */
static bool message_precedes_or_equals(hola_message_t *earlier,
                                       hola_message_t *later) {
    if (!earlier || !later) return false;
    for (hola_message_t *m = earlier; m; m = m->next)
        if (m == later) return true;
    return false;
}

/* ------------------------------------------------------------------ */
/* Adaptive read working set (issue #66)                               */
/*                                                                    */
/* Hot history is capped, so an older read can be spilled to the cold  */
/* store. When the model then reads the same file again, it has        */
/* demonstrated that the file is active working state. The newest      */
/* complete read group for such a file is kept hot under its own        */
/* capped, LRU-evicted budget until the file changes on disk or the    */
/* run ends. Files read once cost nothing extra.                        */
/* An optional local decider (Laya) may veto a promotion only when it   */
/* is confident; a file re-read after spilling twice is always pinned.  */
/* ------------------------------------------------------------------ */

static unsigned conversation_token_budget(const hola_agent_t *agent);

/* Extra hot budget for pinned reads. 0 disables the feature. The cap is kept
 * below the request budget and below the compression trigger so a pinned
 * working set is never immediately summarised away. */
static unsigned working_set_token_budget(const hola_agent_t *agent) {
    unsigned reqb = request_token_budget(agent);
    unsigned share = reqb ? reqb : model_input_tokens(agent);
    unsigned ws_floor = share / 4 < 6000 ? share / 4 : 6000;
    unsigned cap = hola_env_uint_range("HOLA_WORKING_SET_TOKENS",
                                  share / 100 * 30 > ws_floor ? share / 100 * 30 : ws_floor,
                                  1000, 4000000);
    if (!cap) return 0;
    unsigned hot = hot_history_token_budget(agent);
    if (reqb && cap > reqb / 2) cap = reqb / 2;
    if (agent->config.compression_enabled) {
        unsigned thr = hola_compression_threshold(
            agent->context_length, agent->config.compression_threshold_percent,
            agent->config.compression_minimum_tokens);
        unsigned reserve = conversation_token_budget(agent) + 2000; /* spine + system prompt */
        unsigned room = thr > hot + reserve ? thr - hot - reserve : 0;
        if (cap > room) cap = room;
    }
    return cap;
}

static unsigned working_set_max_entries(const hola_agent_t *agent) {
    unsigned share = request_token_budget(agent);
    if (!share) share = model_input_tokens(agent);
    return hola_env_uint_range("HOLA_WORKING_SET_MAX_ENTRIES",
                          clamp_unsigned(share / 8000, 8, 32), 1, 64);
}

static bool read_tool_name(const char *name) {
    return name && (strcmp(name, "read_file") == 0 || strcmp(name, "l16_read") == 0);
}

/* Resource key for a read call: canonical path plus the requested slice, so
 * reading different regions of a large file does not alias. *path_out is the
 * file path (for staleness checks). */
static char *read_call_key(const hola_tool_call_t *tc, char **path_out) {
    if (path_out) *path_out = NULL;
    if (!tc || !read_tool_name(tc->name) || !tc->arguments) return NULL;
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(tc->arguments, "path");
    if (!cJSON_IsString(p) || !p->valuestring || !*p->valuestring) return NULL;
    char resolved[PATH_MAX];
    const char *path = realpath(p->valuestring, resolved) ? resolved : p->valuestring;
    char *slice = NULL;
    if (strcmp(tc->name, "read_file") == 0) {
        const cJSON *off = cJSON_GetObjectItemCaseSensitive(tc->arguments, "offset");
        const cJSON *lim = cJSON_GetObjectItemCaseSensitive(tc->arguments, "limit");
        const cJSON *mb = cJSON_GetObjectItemCaseSensitive(tc->arguments, "max_bytes");
        const cJSON *bo = cJSON_GetObjectItemCaseSensitive(tc->arguments, "byte_offset");
        char range[96];
        snprintf(range, sizeof(range), "%s:%d:%d:%d",
                 bo ? "bytes" : "lines",
                 bo ? bo->valueint : (cJSON_IsNumber(off) ? off->valueint : 1),
                 cJSON_IsNumber(lim) ? lim->valueint : 200,
                 cJSON_IsNumber(mb) ? mb->valueint : 8192);
        slice = strdup(range);
    } else {
        /* l16_read uses start_line/end_line/max_chars, not offset/limit. */
        slice = cJSON_PrintUnformatted(tc->arguments);
    }
    if (!slice) return NULL;
    size_t size = strlen(tc->name) + strlen(path) + strlen(slice) + 3;
    char *key = malloc(size);
    if (key) snprintf(key, size, "%s#%s#%s", tc->name, path, slice);
    free(slice);
    if (key && path_out) *path_out = strdup(path);
    return key;
}

/* Shell commands: drop trailing noise (diagnostic "; echo ..." tails,
 * redirections, head/tail) so cosmetic variants of one command share a key. */
static char *normalize_shell_command(const char *cmd) {
    if (!cmd) return NULL;
    char *n = strdup(cmd);
    if (!n) return NULL;
    char *cut = strstr(n, "; echo ");
    if (!cut) cut = strstr(n, ";echo ");
    if (cut) *cut = '\0';
    for (;;) {
        size_t len = strlen(n);
        while (len && (n[len - 1] == ' ' || n[len - 1] == '\t' || n[len - 1] == '\n'))
            n[--len] = '\0';
        if (len >= 4 && !strcmp(n + len - 4, "2>&1")) { n[len - 4] = '\0'; continue; }
        if (len >= 11 && !strcmp(n + len - 11, "2>/dev/null")) { n[len - 11] = '\0'; continue; }
        char *pipe = strrchr(n, '|');
        if (pipe && (!strncmp(pipe, "| head", 6) || !strncmp(pipe, "| tail", 6))) {
            bool simple = true;
            for (const char *q = pipe + 6; *q; q++)
                if (!(*q == ' ' || *q == '-' || *q == 'n' || (*q >= '0' && *q <= '9'))) simple = false;
            if (simple) { *pipe = '\0'; continue; }
        }
        break;
    }
    return n;
}

/* The key the repeat guard uses for a call: tool name plus, for shell, the
 * normalized command, otherwise the argument JSON. */
static char *evidence_call_key(const hola_tool_call_t *tc, bool shell_call) {
    char *body = NULL;
    if (shell_call && tc->arguments) {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(tc->arguments, "command");
        if (cJSON_IsString(c)) body = normalize_shell_command(c->valuestring);
    }
    if (!body) body = cJSON_PrintUnformatted(tc->arguments);
    size_t n = strlen(tc->name) + 1 + (body ? strlen(body) : 0) + 1;
    char *key = malloc(n);
    if (key) snprintf(key, n, "%s\x1e%s", tc->name, body ? body : "");
    free(body);
    return key;
}

/* Was an identical call (same repeat-guard key) issued earlier and is it still
 * in the hot prompt? Only repeats of calls the model can still see count as
 * stagnation; a repeat after the earlier call was spilled is context loss,
 * which the working set addresses, not model misbehaviour. */
static bool evidence_key_visible(const hola_agent_t *agent, const char *key,
                                 const hola_message_t *current_assistant) {
    for (const hola_message_t *m = agent->messages; m && m != current_assistant; m = m->next) {
        if (m->role != HOLA_ROLE_ASSISTANT) continue;
        for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
            if (!tc->name) continue;
            const hola_tool_entry_t *e = agent->registry
                ? hola_tool_registry_lookup(agent->registry, tc->name) : NULL;
            bool shell = e && e->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC;
            char *k = evidence_call_key(tc, shell);
            bool hit = k && strcmp(k, key) == 0;
            free(k);
            if (hit) return true;
        }
    }
    return false;
}

/* Identity of a read-only observation, driven by tool metadata so no tool
 * needs special-casing: file reads (with a stat guard), any tool declared
 * HOLA_TOOL_EFFECT_READ (name + arguments), and shell commands the safety
 * classifier calls SAFE. Everything else returns NULL and is never pinned. */
static char *observation_key(const hola_agent_t *agent, const hola_tool_call_t *tc,
                             char **path_out) {
    if (path_out) *path_out = NULL;
    if (!agent || !tc || !tc->name) return NULL;
    char *key = read_call_key(tc, path_out);
    if (key) return key;
    const hola_tool_entry_t *e = agent->registry
        ? hola_tool_registry_lookup(agent->registry, tc->name) : NULL;
    if (!e) return NULL;
    char *body = NULL;
    if (e->metadata.effect == HOLA_TOOL_EFFECT_READ) {
        body = cJSON_PrintUnformatted(tc->arguments);
    } else if (e->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC && tc->arguments) {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(tc->arguments, "command");
        if (cJSON_IsString(c) && c->valuestring &&
            hola_command_classify(c->valuestring) == HOLA_RISK_SAFE)
            body = normalize_shell_command(c->valuestring);
    } else {
        return NULL;
    }
    if (!body) return NULL;
    size_t n = strlen(tc->name) + 1 + strlen(body) + 1;
    char *out = malloc(n);
    if (out) snprintf(out, n, "%s\x1f%s", tc->name, body);
    free(body);
    return out;
}

/* True when a finished call may have changed what read-only tools report. */
static bool call_may_change_world(const hola_tool_entry_t *entry, const hola_tool_call_t *tc) {
    if (!entry) return false;
    switch (entry->metadata.effect) {
    case HOLA_TOOL_EFFECT_PROJECT_WRITE:
    case HOLA_TOOL_EFFECT_EXTERNAL_WRITE:
    case HOLA_TOOL_EFFECT_UNKNOWN:
        return true;
    case HOLA_TOOL_EFFECT_SHELL_EXEC: {
        const cJSON *c = tc && tc->arguments
            ? cJSON_GetObjectItemCaseSensitive(tc->arguments, "command") : NULL;
        return !(cJSON_IsString(c) && c->valuestring &&
                 hola_command_classify(c->valuestring) == HOLA_RISK_SAFE);
    }
    default:
        return false;
    }
}

static read_track_t *read_track_find(hola_agent_t *agent, const char *key) {
    for (read_track_t *t = agent->read_tracks; t; t = t->next)
        if (strcmp(t->key, key) == 0) return t;
    return NULL;
}

static void read_track_stat(read_track_t *t) {
    struct stat st;
    t->sig_valid = t->path && stat(t->path, &st) == 0;
    if (t->sig_valid) {
        t->dev = st.st_dev; t->ino = st.st_ino; t->size = st.st_size;
        t->mtime = STAT_MTIM(st);
    }
}

static bool read_track_stale(const hola_agent_t *agent, const read_track_t *t) {
    struct stat st;
    if (!t->path) return t->epoch != agent->world_epoch;
    if (!t->sig_valid) return false;
    if (stat(t->path, &st) != 0) return true;
    return st.st_dev != t->dev || st.st_ino != t->ino || st.st_size != t->size ||
           STAT_MTIM(st).tv_sec != t->mtime.tv_sec ||
           STAT_MTIM(st).tv_nsec != t->mtime.tv_nsec;
}

/* A cold marker for a file's earlier read. Called when a read group is
 * archived out of hot history. */
static void note_read_spilled(hola_agent_t *agent, const hola_message_t *assistant) {
    for (const hola_tool_call_t *tc = assistant->tool_calls; tc; tc = tc->next) {
        char *path = NULL;
        char *key = observation_key(agent, tc, &path);
        if (!key) continue;
        read_track_t *t = read_track_find(agent, key);
        if (!t) {
            t = calloc(1, sizeof(*t));
            if (t) {
                t->key = key; key = NULL;
                t->path = path; path = NULL;
                t->next = agent->read_tracks;
                agent->read_tracks = t;
            }
        }
        if (t) { t->cold = true; t->epoch = agent->world_epoch; }
        free(key); free(path);
    }
}

/* Ask the optional local decider whether a cold re-read should be pinned.
 * Returns false (skip) only on a confident "skip" and when the re-read is
 * not already a repeat; every other outcome, including no decider, pins. */
static bool decider_allows_pin(hola_agent_t *agent, const read_track_t *t) {
    if (t->rereads >= 2 || !hola_decision_available()) return true;

    char label[96];
    const char *base = t->path ? strrchr(t->path, '/') : NULL;
    base = base ? base + 1 : t->path;
    if (!base) {
        size_t k = strcspn(t->key, "\x1f");
        snprintf(label, sizeof(label), "%.*s", (int)(k < sizeof(label) - 1 ? k : sizeof(label) - 1), t->key);
        base = label;
    }
    unsigned pinned = 0;
    for (const read_track_t *p = agent->read_tracks; p; p = p->next) if (p->pinned) pinned++;

    char state[512];
    snprintf(state, sizeof(state),
             "A coding agent ran %s, the result was evicted from its context, "
             "and it was run again. Repeats after eviction: %u. "
             "Files already kept in working memory: %u.",
             base, t->rereads, pinned);

    static const char *const criteria[] = {
        "pin", "the file is repeatedly needed for the current task",
        "skip", "the re-read looks incidental or one-off",
        NULL, NULL
    };
    cJSON *st = cJSON_CreateString(state);
    cJSON *pin = hola_decision_question(st, "pin", "choice",
        "Should this file stay in working memory because the agent keeps needing it?",
        criteria);
    cJSON_Delete(st);
    agent->run_ws_decider_calls++;
    if (!pin) return true;

    bool allow = true;
    const cJSON *choice = cJSON_GetObjectItemCaseSensitive(pin, "choice");
    const cJSON *conf = cJSON_GetObjectItemCaseSensitive(pin, "confidence");
    if (cJSON_IsString(choice) && choice->valuestring) {
        agent->run_ws_decider_answers++;
        snprintf(agent->ws_decider_last, sizeof(agent->ws_decider_last), "%s",
                 choice->valuestring);
        agent->ws_decider_last_conf = cJSON_IsNumber(conf) ? conf->valuedouble : 0;
    }
    if (cJSON_IsString(choice) && choice->valuestring &&
        strcmp(choice->valuestring, "skip") == 0 &&
        cJSON_IsNumber(conf) && conf->valuedouble >= 0.5) {
        allow = false;
        agent->run_ws_decider_vetoes++;
    }
    cJSON_Delete(pin);
    return allow;
}

/* Record a finished tool call: promote a cold re-read, touch an existing pin,
 * and drop all pins after a project mutation (the files may have changed). */
static void working_set_observe(hola_agent_t *agent, const hola_tool_call_t *tc,
                                const hola_tool_result_t *result) {
    if (!agent || !tc || !tc->name || !result) return;

    const hola_tool_entry_t *entry = agent->registry
        ? hola_tool_registry_lookup(agent->registry, tc->name) : NULL;
    /* Anything that may change the world (an edit, an unclassified shell
     * command, an external write) ends the validity of results from tools we
     * cannot stat; file reads are guarded by their own stat signature. */
    if (call_may_change_world(entry, tc)) {
        agent->world_epoch++;
        return;
    }
    if (result->status != HOLA_TOOL_STATUS_SUCCESS) return;
    if (!working_set_token_budget(agent)) return;

    char *path = NULL;
    char *key = observation_key(agent, tc, &path);
    if (!key) return;
    read_track_t *t = read_track_find(agent, key);
    if (t && !t->path && t->epoch != agent->world_epoch) {
        t->cold = false; t->pinned = false; t->rereads = 0;
        t->epoch = agent->world_epoch;
    }
    if (t && t->pinned) {
        t->touch = ++agent->ws_touch_seq;
        read_track_stat(t);
    } else if (t && t->cold) {
        t->rereads++;
        t->cold = false;
        if (decider_allows_pin(agent, t)) {
            t->pinned = true;
            t->touch = ++agent->ws_touch_seq;
            t->epoch = agent->world_epoch;
            read_track_stat(t);
            agent->run_ws_promotions++;
        }
    }
    free(key); free(path);
}

typedef struct ws_group {
    read_track_t *track;
    hola_message_t *start, *end;
    unsigned tokens;
} ws_group_t;

/* Locate the newest complete assistant+tool-result group that issued this
 * track's read. Returns false when it is no longer in hot history. */
static bool ws_find_group(hola_agent_t *agent, read_track_t *t, ws_group_t *g) {
    bool found = false;
    for (hola_message_t *m = agent->messages; m; m = m->next) {
        if (m->role != HOLA_ROLE_ASSISTANT || !m->tool_calls) continue;
        unsigned expected = 0, got = 0;
        for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) expected++;
        hola_message_t *end = m;
        for (hola_message_t *q = m->next; q && q->role == HOLA_ROLE_TOOL && got < expected; q = q->next) {
            end = q; got++;
        }
        if (got != expected) continue;
        bool hit = false;
        for (hola_tool_call_t *tc = m->tool_calls; tc && !hit; tc = tc->next) {
            char *key = observation_key(agent, tc, NULL);
            hit = key && strcmp(key, t->key) == 0;
            free(key);
        }
        if (hit) {
            g->track = t; g->start = m; g->end = end; g->tokens = 0;
            for (hola_message_t *x = m; x; x = x->next) {
                g->tokens += message_estimated_tokens(x);
                if (x == end) break;
            }
            found = true; /* keep scanning: newest wins */
        }
    }
    return found;
}

static unsigned ws_count_distinct_tokens(const ws_group_t *gs, size_t n) {
    unsigned total = 0;
    for (size_t i = 0; i < n; i++) {
        bool dup = false;
        for (size_t j = 0; j < i && !dup; j++) dup = gs[j].start == gs[i].start;
        if (!dup) total += gs[i].tokens;
    }
    return total;
}

/* Mark the nodes of pinned groups in `prot` (indexed like `nodes`). Enforces
 * the token and entry caps by rejecting the newest pins, and drops
 * pins whose file changed or whose group is gone. Returns pinned tokens. */
static unsigned working_set_mark(hola_agent_t *agent, hola_message_t **nodes,
                                 unsigned char *prot, size_t n) {
    ws_group_t groups[64];
    size_t ng = 0;
    for (read_track_t *t = agent->read_tracks; t; t = t->next) {
        if (!t->pinned) continue;
        ws_group_t g;
        if (read_track_stale(agent, t) || !ws_find_group(agent, t, &g)) {
            t->pinned = false; t->cold = true;
            agent->run_ws_evictions++;
        } else if (ng < 64) {
            groups[ng++] = g;
        } else {
            t->pinned = false; t->cold = true;
        }
    }
    unsigned budget = working_set_token_budget(agent);
    unsigned max_entries = working_set_max_entries(agent);
    unsigned total;
    for (;;) {
        total = ws_count_distinct_tokens(groups, ng);
        if (ng && (!budget || total > budget || ng > max_entries)) {
            /* Over capacity: reject the newest pin, not the oldest. A task
             * that cycles through more files than fit would otherwise evict
             * exactly the file it needs next (LRU's worst case) and thrash.
             * A stable set plus the ordinary hot tail covers the overflow. */
            size_t victim = 0;
            for (size_t i = 1; i < ng; i++)
                if (groups[i].track->touch > groups[victim].track->touch) victim = i;
            groups[victim].track->pinned = false;
            groups[victim].track->cold = true;
            agent->run_ws_evictions++;
            groups[victim] = groups[--ng];
            continue;
        }
        break;
    }
    if (total > agent->run_ws_peak_tokens) agent->run_ws_peak_tokens = total;
    for (size_t i = 0; i < ng; i++) {
        bool in = false;
        for (size_t k = 0; k < n; k++) {
            if (nodes[k] == groups[i].start) in = true;
            if (in) prot[k] = 1;
            if (nodes[k] == groups[i].end) break;
        }
    }
    agent->ws_entries = (unsigned)ng;
    agent->ws_tokens = total;
    return total;
}

/* Evict the least-recently-touched pin. Returns false when none remain. */
static bool working_set_shed_one(hola_agent_t *agent) {
    read_track_t *victim = NULL;
    for (read_track_t *t = agent->read_tracks; t; t = t->next)
        if (t->pinned && (!victim || t->touch < victim->touch)) victim = t;
    if (!victim) return false;
    victim->pinned = false;
    victim->cold = true;
    agent->run_ws_evictions++;
    return true;
}

/* Tokens reserved for the conversation's own thread (see below). 0 disables. */
static unsigned conversation_token_budget(const hola_agent_t *agent) {
    unsigned share = request_token_budget(agent);
    if (!share) share = model_input_tokens(agent);
    return hola_env_uint_range("HOLA_CONVERSATION_TOKENS",
                          clamp_unsigned(share / 100 * 12, share / 8 < 3000 ? share / 8 : 3000, 64000),
                          500, 1000000);
}

/* A single turn longer than this is data (a pasted log), not conversation. */
static unsigned conversation_record_cap(const hola_agent_t *agent) {
    unsigned share = request_token_budget(agent);
    if (!share) share = model_input_tokens(agent);
    return clamp_unsigned(share / 40, 800, 8000);
}

/* Conversation spine. Spilling keeps only the previous exchange hot, so a
 * resumed or long chat loses every earlier instruction ("use the binance
 * mcp", "I have $50") and the agent starts each turn from a blank slate. The
 * human turns and the assistant's text-only replies are tiny compared with
 * tool output, so keep the newest of them hot under their own cap and let
 * only tool calls and results spill.
 *
 * A USER message is a real turn only when it follows the start of the chat or
 * a text-only reply; one that follows a tool result or a tool call is a
 * mid-run nudge from Hola and must not become a lingering instruction. */
static void conversation_spine_mark(hola_message_t **nodes, unsigned char *prot, size_t n,
                                    unsigned budget, unsigned record_cap) {
    if (!budget) return;
    unsigned used = 0;
    /* Pass 0: the human's turns (small, and they carry the instructions).
     * Pass 1: the assistant's text replies, newest first, in what is left. */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t k = n; k-- > 0;) {
            const hola_message_t *m = nodes[k];
            if (prot[k] || !m->content || !*m->content) continue;
            bool keep = false;
            if (pass == 0 && m->role == HOLA_ROLE_USER) {
                const hola_message_t *prev = m->prev;
                keep = !prev || prev->role == HOLA_ROLE_SYSTEM || prev->role == HOLA_ROLE_USER ||
                       (prev->role == HOLA_ROLE_ASSISTANT && !prev->tool_calls);
            } else if (pass == 1 && m->role == HOLA_ROLE_ASSISTANT && !m->tool_calls) {
                keep = true;
            }
            if (!keep) continue;
            unsigned t = message_estimated_tokens(m);
            if (t > record_cap) continue;  /* a pasted log or a long dump is data, not conversation */
            if (used + t > budget) {
                if (pass == 0) return;  /* the human turns alone fill the cap */
                continue;               /* a long reply: try an older, shorter one */
            }
            used += t;
            prot[k] = 1;
        }
    }
}

/* Move old conversation turns to cold storage before provider serialization.
 * Keep the system prompt, the current user's task, the immediately preceding
 * conversational exchange, the latest state-changing tool-call group, and a
 * bounded recent tail. The conversational exchange and latest mutation are
 * correctness pins: the model must not retain "do X" more reliably than the
 * evidence that X was already changed/verified. If these pins exceed the
 * nominal hot budget, correctness wins and they remain hot. If the tail
 * starts with tool results, extend it backward to the assistant tool-call
 * message so provider tool-call/result invariants remain valid. */
static unsigned spill_cold_history(hola_agent_t *agent, const char *task_text) {
    if (!context_search_runtime_enabled(agent) || !agent->messages) return 0;
    unsigned budget = hot_history_token_budget(agent);
    hola_message_t *system = agent->messages->role == HOLA_ROLE_SYSTEM ? agent->messages : NULL;
    hola_message_t *pinned = NULL;
    unsigned history_tokens = 0;
    size_t n = 0;
    for (hola_message_t *m = agent->messages; m; m = m->next) {
        n++;
        if (m != system) history_tokens += message_estimated_tokens(m);
        if (m->role == HOLA_ROLE_USER && task_text && m->content &&
            strcmp(m->content, task_text) == 0)
            pinned = m; /* last exact match is the current user task */
    }
    /* Pinned reads sit on top of the ordinary budget, so only skip the pass
     * when the whole history fits it. */
    if (history_tokens <= budget) return 0;
    /* This spill rewrites the prompt anyway, so drop consumed retrieval groups
     * now and measure again. Dropping them every turn rewrote the middle of the
     * prompt and broke provider prefix caching. */
    if (purge_consumed_internal_retrievals(agent) > 0)
        return spill_cold_history(agent, task_text);

    hola_message_t *working_start = immediate_dialogue_exchange_start(pinned);
    unsigned hard_pinned_tokens = 0;
    if (working_start && pinned) {
        for (hola_message_t *m = working_start; m; m = m->next) {
            hard_pinned_tokens += message_estimated_tokens(m);
            if (m == pinned) break;
        }
    } else if (pinned) {
        hard_pinned_tokens = message_estimated_tokens(pinned);
    }
    /* Spill in batches, not one message per turn: once over budget, drop to a
     * low-water mark. A window that slides by one message every turn rewrites
     * the prompt prefix each time and defeats provider prefix caching; a batch
     * keeps the prefix byte-identical until the next spill, many turns later. */
    unsigned low_water = budget - budget / 100 * 40;
    unsigned tail_budget = low_water > hard_pinned_tokens
        ? low_water - hard_pinned_tokens : 0;
    hola_message_t *tail = hola_message_chain_tail(agent->messages);
    hola_message_t *keep_start = NULL;
    unsigned used = 0;
    for (hola_message_t *m = tail; m && m != pinned && m != system; m = m->prev) {
        unsigned mt = message_estimated_tokens(m);
        if (keep_start && used + mt > tail_budget) break;
        used += mt;
        keep_start = m;
    }
    while (keep_start && keep_start->role == HOLA_ROLE_TOOL &&
           keep_start->prev && keep_start->prev != pinned && keep_start->prev != system)
        keep_start = keep_start->prev;

    /* A budget-derived recent tail may begin after the edit that established
     * current project state. Extend it back to the latest mutation, but only
     * when necessary. This preserves one state transition plus everything
     * after it rather than allowing the original objective to outlive proof of
     * completion. */
    hola_message_t *mutation_anchor = latest_mutation_anchor(agent, pinned);
    if (mutation_anchor &&
        (!keep_start || message_precedes_or_equals(mutation_anchor, keep_start)))
        keep_start = mutation_anchor;

    /* Mark phase: everything not protected is archived, in whole contiguous
     * runs, so protocol groups are never split. Protected = system, the
     * immediate exchange through the current task, the recent tail, and the
     * adaptive working-set read groups. */
    hola_message_t **nodes = malloc(n * sizeof(*nodes));
    unsigned char *prot = calloc(n, 1);
    if (!nodes || !prot) { free(nodes); free(prot); return 0; }
    size_t i = 0;
    bool in_exchange = false, in_tail = false;
    for (hola_message_t *m = agent->messages; m; m = m->next, i++) {
        nodes[i] = m;
        if (m == system) prot[i] = 1;
        if (working_start ? m == working_start : m == pinned) in_exchange = true;
        if (in_exchange) prot[i] = 1;
        if (m == pinned) in_exchange = false;
        if (m == keep_start) in_tail = true;
        if (in_tail) prot[i] = 1;
    }
    working_set_mark(agent, nodes, prot, n);
    conversation_spine_mark(nodes, prot, n, conversation_token_budget(agent),
                            conversation_record_cap(agent));

    unsigned archived = 0;
    i = 0;
    while (i < n) {
        if (prot[i]) { i++; continue; }
        size_t j = i;
        while (j + 1 < n && !prot[j + 1]) j++;
        hola_message_t *start = nodes[i], *end = nodes[j];
        archived += archive_message_range(agent, start, end);
        for (hola_message_t *m = start; ; m = m->next) {
            if (m->role == HOLA_ROLE_ASSISTANT && m->tool_calls)
                note_read_spilled(agent, m);
            if (m == end) break;
        }
        hola_message_t *prev = start->prev;
        hola_message_t *next = end->next;
        if (prev) prev->next = next; else agent->messages = next;
        if (next) next->prev = prev;
        start->prev = NULL;
        end->next = NULL;
        hola_message_chain_free(start);
        i = j + 1;
    }
    free(nodes);
    free(prot);
    return archived;
}


/* Adaptive reasoning. The profile's reasoning level is what the model gets for
 * a step that needs real thinking; for a step that does not (a lookup, relaying
 * a tool result, a direct answer) the local decision model can lower it, which
 * saves latency and tokens. Without a decider, or with a profile that sets no
 * level, nothing changes: the profile default is used for every step. Only a
 * confident "direct" lowers the level, so an unsure decider errs toward
 * thinking. */
static const char *decide_reasoning_effort(hola_agent_t *agent, const char *task,
                                           unsigned turn) {
    agent->reasoning_choice = "";
    /* A HOLA_ADAPTIVE_REASONING the user set wins; otherwise setting reasoning_direct (profile or env) asks for
     * adaptive reasoning even where the loop's default turns it off. */
    const char *user_set = getenv("HOLA_ADAPTIVE_REASONING");
    const char *direct_set = getenv("HOLA_REASONING_DIRECT");
    const char *off = (user_set && *user_set) ? user_set
                    : (direct_set && *direct_set) ? "1"
                    : hola_env_get("HOLA_ADAPTIVE_REASONING");
    if (off && (*off == '0' || *off == 'n' || *off == 'N' || *off == 'f' || *off == 'F'))
        return NULL;
    const char *think = hola_reasoning_level_valid(getenv("HOLA_REASONING_STRENGTH"));
    if (!think || !strcmp(think, "none") || !hola_decision_available()) return NULL;
    const char *direct = hola_reasoning_level_valid(getenv("HOLA_REASONING_DIRECT"));
    if (!direct) direct = "minimal";

    char last[321] = "";
    const hola_message_t *tail = agent->messages ? hola_message_chain_tail(agent->messages) : NULL;
    if (tail && tail->role == HOLA_ROLE_TOOL && tail->content)
        snprintf(last, sizeof(last), "%.320s", tail->content);

    cJSON *state = cJSON_CreateObject();
    if (!state) return NULL;
    char clipped[401];
    snprintf(clipped, sizeof(clipped), "%.400s", task ? task : "");
    cJSON_AddStringToObject(state, "task", clipped);
    cJSON_AddNumberToObject(state, "turn", turn);
    cJSON_AddStringToObject(state, "last_tool_result", last);
    static const char *const criteria[] = {
        "think", "planning, debugging a failure, weighing options, or a multi-step change",
        "direct", "a simple lookup, a short answer, or relaying a tool result that needs no analysis",
        NULL, NULL
    };
    cJSON *r = hola_decision_question(state, "reasoning", "choice",
        "Does the agent's next step need deep reasoning, or can it act or answer directly?",
        criteria);
    cJSON_Delete(state);
    if (!r) return NULL;

    /* A choice answer carries `confidence` (how far the answer is from a coin
     * flip, small in practice) and `probabilities` (the odds of each option).
     * The odds are the number to threshold on: lower the level only when the
     * model puts at least 60% on "direct". */
    bool is_direct = false;
    const cJSON *choice = cJSON_GetObjectItemCaseSensitive(r, "choice");
    const cJSON *probs = cJSON_GetObjectItemCaseSensitive(r, "probabilities");
    const cJSON *p_direct = cJSON_GetObjectItemCaseSensitive(probs, "direct");
    if (cJSON_IsString(choice) && choice->valuestring &&
        !strcmp(choice->valuestring, "direct") &&
        cJSON_IsNumber(p_direct) && p_direct->valuedouble >= 0.6)
        is_direct = true;
    cJSON_Delete(r);

    agent->reasoning_choice = is_direct ? "direct" : "think";
    return is_direct ? direct : think;
}

/* Decide once per human turn, never rank or hide individual capabilities.
 * Only a confident conversational answer omits the catalog; all other cases
 * preserve the profile's enabled tools. Recent context resolves follow-ups. */
static bool decide_turn_uses_tools(hola_agent_t *agent, const char *task,
                                   bool required) {
    agent->tool_routing_choice = "disabled";
    if (!agent->config.tools_enabled) return false;
    agent->tool_routing_choice = "full";
    const char *off = hola_env_get("HOLA_ADAPTIVE_TOOLS");
    if (required || agent->config.tool_call_parser != HOLA_TOOL_CALL_PARSER_OPENAI ||
        (off && (*off == '0' || *off == 'n' || *off == 'N' ||
                 *off == 'f' || *off == 'F')))
        return true;
    agent->tool_routing_choice = "unavailable";
    if (!hola_decision_available()) return true;
    agent->tool_routing_choice = "full";
    /* Do not classify a request whose instructions would be cut off. */
    if (strlen(task) > 2000) return true;

    cJSON *state = cJSON_CreateObject();
    if (!state) return true;
    cJSON_AddStringToObject(state, "request", task);
    cJSON *history = cJSON_AddArrayToObject(state, "recent_conversation");
    const hola_message_t *recent[6];
    unsigned count = 0;
    for (const hola_message_t *m = agent->messages; m; m = m->next) {
        if (m->role == HOLA_ROLE_SYSTEM || m->volatile_tail) continue;
        if (count == 6) {
            memmove(recent, recent + 1, 5 * sizeof(*recent));
            count--;
        }
        recent[count++] = m;
    }
    for (unsigned i = 0; i < count; i++) {
        const char *content = recent[i]->content ? recent[i]->content : "";
        size_t len = strlen(content);
        size_t n = hola_utf8_sanitize(content, len, len < 600 ? len : 600,
                                      HOLA_UTF_FLOOR);
        char snippet[601];
        memcpy(snippet, content, n);
        snippet[n] = '\0';
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "role", hola_role_str(recent[i]->role));
        cJSON_AddStringToObject(row, "content", snippet);
        cJSON_AddBoolToObject(row, "truncated", n < len);
        cJSON_AddItemToArray(history, row);
    }
    static const char *const criteria[] = {
        "tools", "Needs live/current information, account data, files, commands, edits, tool discovery, or retrieval of missing history; also choose this when uncertain",
        "no_tools", "A greeting or self-contained conversation, explanation, or rewrite that can be answered entirely from supplied text and recent conversation",
        NULL, NULL
    };
    cJSON *answer = hola_decision_question(state, "tool_use", "choice",
        "Does answering the latest request require tools? Resolve short follow-ups "
        "using recent conversation. Fresh balances or market conditions require tools. "
        "Requests about available tools require the catalog. A greeting alone does not "
        "resume earlier work. Choose tools for ambiguity or missing evidence; no_tools "
        "only when a complete answer needs no external action or retrieval.", criteria);
    const cJSON *choice = cJSON_GetObjectItemCaseSensitive(answer, "choice");
    const cJSON *probs = cJSON_GetObjectItemCaseSensitive(answer, "probabilities");
    const cJSON *prob = cJSON_GetObjectItemCaseSensitive(probs, "no_tools");
    bool conversational = cJSON_IsString(choice) && !strcmp(choice->valuestring, "no_tools");
    bool omit = conversational &&
                cJSON_IsNumber(prob) && prob->valuedouble >= 0.9 && prob->valuedouble <= 1.0;
    /* Laya's broad routing scores are conservative even for "Hi". A narrower
     * second opinion may exempt pure social messages, without lowering the
     * threshold for substantive questions or unresolved follow-ups. */
    if (!omit && conversational && cJSON_IsNumber(prob) &&
        prob->valuedouble >= 0.5 && prob->valuedouble < 0.9) {
        static const char *const greeting_criteria[] = {
            "tools", "A question or task, including requests about previous work or short follow-ups",
            "greeting", "Only a social greeting or thanks, with no question or task attached",
            NULL, NULL
        };
        cJSON *social = hola_decision_question(state, "greeting", "choice",
            "Is the latest message only a social greeting or thanks, or does it contain "
            "a question/task? Greeting examples: Hi, Hello, Thank you. "
            "Question/task examples: What are my balances?, What tools do you have?, "
            "Check it again. Do not treat a greeting attached to a request as greeting.",
            greeting_criteria);
        const cJSON *social_choice = cJSON_GetObjectItemCaseSensitive(social, "choice");
        const cJSON *social_probs = cJSON_GetObjectItemCaseSensitive(social, "probabilities");
        const cJSON *p = cJSON_GetObjectItemCaseSensitive(social_probs, "greeting");
        omit = cJSON_IsString(social_choice) && !strcmp(social_choice->valuestring, "greeting") &&
               cJSON_IsNumber(p) && p->valuedouble >= 0.8 && p->valuedouble <= 1.0;
        cJSON_Delete(social);
    }
    cJSON_Delete(state);
    agent->tool_routing_choice = omit ? "no_tools" : "full";
    cJSON_Delete(answer);
    return !omit;
}

static bool internal_retrieval_tool_name(const char *name) {
    return name && (strcmp(name, "context_search") == 0 ||
                    strcmp(name, "context_get") == 0 ||
                    strcmp(name, "tool_search") == 0);
}

/* HPL continuation frame: a fixed-size §state message (goal, plan position,
 * a bounded trail of recent actions, names of the tools holding older state)
 * attached to the tail of each provider request and detached afterwards, so it
 * is rebuilt every turn, never persisted, never spilled, and never grows. */
static bool frame_runtime_enabled(const hola_agent_t *agent) {
    if (!context_search_runtime_enabled(agent)) return false;
    const char *v = hola_env_get("HOLA_HPL_FRAME");
    return !(v && (*v == '0' || *v == 'n' || *v == 'N' || *v == 'f' || *v == 'F'));
}

static unsigned frame_token_budget(const hola_agent_t *agent) {
    unsigned share = request_token_budget(agent);
    if (!share) share = model_input_tokens(agent);
    unsigned def = clamp_unsigned(share / 40, HOLA_HPL_FRAME_DEFAULT_TOKENS, 4000);
    return hola_env_uint_range("HOLA_HPL_FRAME_TOKENS", def, 60, 4000);
}

static void frame_detach(hola_agent_t *agent) {
    hola_message_t *m = agent ? agent->frame_msg : NULL;
    if (!m) return;
    hola_message_t *prev = m->prev, *next = m->next;
    if (prev) prev->next = next; else agent->messages = next;
    if (next) next->prev = prev;
    m->prev = m->next = NULL;
    hola_message_free(m);
    agent->frame_msg = NULL;
}

static bool is_plan_tool_name(const char *name);

/* The newest earlier request in this conversation that led to real work (a
 * project/external write or a plan tool). A follow-up such as "fix it" or "you
 * are looping" says nothing about the task by itself; this names the task it
 * refers to. Judged from tool receipts, not wording. A user message that
 * follows a tool result is a mid-run nudge, not a request. Caller frees. */
static char *frame_earlier_request(const hola_agent_t *agent, const char *current) {
    const hola_message_t *cand = NULL, *worked = NULL;
    bool cand_worked = false;
    for (const hola_message_t *m = agent->messages; m; m = m->next) {
        if (m->role == HOLA_ROLE_USER) {
            bool nudge = m->prev && m->prev->role == HOLA_ROLE_TOOL;
            if (nudge || !is_human_request(m)) continue;
            if (cand && cand_worked) worked = cand;
            cand = m;
            cand_worked = false;
        } else if (m->role == HOLA_ROLE_ASSISTANT && cand) {
            for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                if (!tc->name) continue;
                const hola_tool_entry_t *e = hola_tool_registry_lookup(agent->registry, tc->name);
                if (is_plan_tool_name(tc->name) ||
                    (e && (e->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
                           e->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE)))
                    cand_worked = true;
            }
        }
    }
    if (!worked || (current && !strcmp(worked->content, current))) return NULL;
    return strdup(worked->content);
}

/* True when a real (non-control) user message with exactly this text is in
 * the hot message chain. */
static bool request_in_history(const hola_agent_t *agent, const char *request) {
    if (!agent || !request || !*request) return false;
    for (const hola_message_t *m = agent->messages; m; m = m->next)
        if (is_human_request(m) && strcmp(m->content, request) == 0)
            return true;
    return false;
}

static void frame_attach(hola_agent_t *agent, const char *goal, const cJSON *tools) {
    if (!agent || agent->frame_msg || !agent->messages || !frame_runtime_enabled(agent))
        return;
    if (!agent->frame) agent->frame = hola_hpl_frame_new();
    if (!agent->frame) return;

    const char *plan_tools[5] = {0}, *history_tools[3] = {0};
    int np = 0, nh = 0;
    static const char *const plan_names[] =
        { "create_plan", "next_task", "mark_task_done", "delegate", NULL };
    const cJSON *item;
    cJSON_ArrayForEach(item, tools) {
        const cJSON *fn = cJSON_GetObjectItemCaseSensitive(item, "function");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
        if (!cJSON_IsString(name) || !name->valuestring) continue;
        for (int i = 0; plan_names[i]; i++)
            if (!strcmp(name->valuestring, plan_names[i]) && np < 4)
                plan_tools[np++] = plan_names[i];
        if ((!strcmp(name->valuestring, "context_search") ||
             !strcmp(name->valuestring, "context_get")) && nh < 2)
            history_tools[nh++] = name->valuestring;
    }

    hola_task_plan_t *plan = NULL;
    if (agent->config.project_root) {
        if (agent->run_plan_id)
            plan = hola_task_plan_load(agent->config.project_root, agent->run_plan_id);
        else if (agent->plan_in_session)
            plan = hola_task_plan_load_current(agent->config.project_root, hola_agent_chat_id(agent));
    }
    /* The current request is the active objective.  A session may contain
     * several unrelated tasks; repeating its first request as "goal" made
     * later follow-ups compete with stale work on every provider call. */
    /* The request is already in the conversation (pinned there). Repeating it
     * as "goal:" in the frame, which is sent as the newest user message, read to
     * models as a fresh "continue" and made them restart their plan every turn.
     * Name the goal only when the request itself is no longer in the prompt. */
    const char *frame_goal = request_in_history(agent, goal) ? NULL : goal;
    char *text = hola_hpl_frame_render(agent->frame,
                                       frame_goal, NULL, plan,
                                       plan_tools, history_tools,
                                       frame_token_budget(agent));
    hola_task_plan_free(plan);
    if (!text) return;
    char *earlier = frame_earlier_request(agent, goal);
    if (earlier && strncmp(text, "§state\ngoal: ", 14) != 0) { free(earlier); earlier = NULL; }
    if (earlier) {
        char one[200];
        size_t k = 0;
        for (const char *c = earlier; *c && k < 160; c++)
            one[k++] = (*c == '\n' || *c == '\r') ? ' ' : *c;
        one[k] = 0;
        size_t size = strlen(text) + k + 24;
        char *extended = realloc(text, size);
        if (extended) {
            text = extended;
            /* directly after the goal line, before the plan/trail */
            char *nl = strchr(text, '\n');
            char *goal_end = nl ? strchr(nl + 1, '\n') : NULL;
            if (goal_end) {
                memmove(goal_end + 1 + 9 + k + 1, goal_end + 1, strlen(goal_end + 1) + 1);
                memcpy(goal_end + 1, "earlier: ", 9);
                memcpy(goal_end + 10, one, k);
                goal_end[10 + k] = '\n';
            }
        }
        free(earlier);
    }
    if (agent->runtime_issue) {
        const char *note = "\nverification: user-reported browser/runtime failure remains open. "
                           "A build or edit does not prove it fixed; reproduce it in a "
                           "browser test or report that runtime behavior is unverified.";
        size_t size = strlen(text) + strlen(note) + 1;
        char *extended = realloc(text, size);
        if (extended) {
            text = extended;
            strcat(text, note);
        }
    }
    const char *snapshot_note =
        "\nInternal status snapshot: this is not a new task or a request to resume. "
        "Use it to retain progress. When the requested work and checks are complete, "
        "report the result and stop. Reuse successful verification unless a later "
        "change invalidated it or the user requested another check.\n";
    size_t snapshot_size = strlen(text) + strlen(snapshot_note) + 1;
    char *snapshot = realloc(text, snapshot_size);
    if (snapshot) { text = snapshot; strcat(text, snapshot_note); }
    hola_message_t *m = hola_message_new(HOLA_ROLE_USER, text);
    free(text);
    if (!m) return;
    m->volatile_tail = true;    /* rewritten every turn: never a cache breakpoint */
    append_message(agent, m);   /* tail; deliberately not written to the session DB */
    agent->frame_msg = m;
}

/* A resumed session's frame is rebuilt from the stored conversation, so the
 * model still sees what it did and which files it changed instead of starting
 * from an empty trail.  Its goal comes from the current user request. */
/* The project's saved plan belongs to whichever session made it. A plan left
 * by an earlier or unrelated run (a stray .hola, another task) must not appear
 * in this session's state, or the model adopts it and starts executing it. The
 * plan is shown only once a plan tool has actually been used in this session. */
static bool is_plan_tool_name(const char *name) {
    return name && (!strcmp(name, "create_plan") || !strcmp(name, "next_task") ||
                    !strcmp(name, "mark_task_done") || !strcmp(name, "list_tasks"));
}

static void pin_run_plan(hola_agent_t *agent, const char *matching_goal) {
    if (!agent || !agent->config.project_root) return;
    hola_task_plan_t *plan = hola_task_plan_load_current(agent->config.project_root, hola_agent_chat_id(agent));
    if (plan && plan->id &&
        (!matching_goal || (plan->goal && strcmp(plan->goal, matching_goal) == 0))) {
        char *id = strdup(plan->id);
        if (id) { free(agent->run_plan_id); agent->run_plan_id = id; }
    }
    hola_task_plan_free(plan);
}

static void frame_seed_from_history(hola_agent_t *agent) {
    if (!agent || !agent->messages || !frame_runtime_enabled(agent)) return;
    if (!agent->frame) agent->frame = hola_hpl_frame_new();
    if (!agent->frame) return;
    hola_hpl_frame_reset(agent->frame);
    agent->plan_in_session = false;

    for (const hola_message_t *m = agent->messages; m; m = m->next) {
        if (m->role != HOLA_ROLE_ASSISTANT) continue;
        for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
            if (!tc->name || internal_retrieval_tool_name(tc->name)) continue;
            if (is_plan_tool_name(tc->name)) agent->plan_in_session = true;
            const hola_message_t *res = NULL;
            for (const hola_message_t *q = m->next; q; q = q->next) {
                if (q->role == HOLA_ROLE_TOOL && q->tool_call_id && tc->id &&
                    strcmp(q->tool_call_id, tc->id) == 0) { res = q; break; }
                if (q->role == HOLA_ROLE_ASSISTANT) break;
            }
            const hola_tool_entry_t *entry = hola_tool_registry_lookup(agent->registry, tc->name);
            bool writes = entry &&
                (entry->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
                 entry->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE);
            const char *text = res ? res->content : NULL;
            bool failed = !res || hola_message_tool_failed(res) ||
                          looks_like_wrapped_tool_error(text) ||
                          (text && strncmp(text, "Error", 5) == 0) ||
                          (text && strncmp(text, "Tool call invalid", 17) == 0);
            char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
            hola_hpl_frame_record(agent->frame, tc->name, args, !failed, text, writes,
                                  entry && entry->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC);
            free(args);
        }
    }
}

static void frame_record_call(hola_agent_t *agent, const hola_tool_call_t *tc,
                              const hola_tool_result_t *result, bool is_error,
                              bool changed_project, bool shell) {
    if (!agent || !tc || !tc->name) return;
    /* Only a plan this run creates, or one it continues (next_task and
     * mark_task_done act on the session's plan), becomes the run's plan.
     * A read-only list_tasks must not adopt an older plan. */
    if (!is_error && (!strcmp(tc->name, "create_plan") ||
                      !strcmp(tc->name, "next_task") ||
                      !strcmp(tc->name, "mark_task_done")))
        pin_run_plan(agent, NULL);
    if (!frame_runtime_enabled(agent)) return;
    if (internal_retrieval_tool_name(tc->name)) return;
    if (!is_error && is_plan_tool_name(tc->name)) agent->plan_in_session = true;
    if (!agent->frame) agent->frame = hola_hpl_frame_new();
    if (!agent->frame) return;
    char *args = tc->arguments ? cJSON_PrintUnformatted(tc->arguments) : NULL;
    hola_hpl_frame_record(agent->frame, tc->name, args, !is_error,
                          result ? result->content : NULL, changed_project, shell);
    free(args);
}

/* Plan progress of the plan this run touched. Open tasks are reported in the
 * run summary; they never keep a run going. next_open is a copy the caller
 * frees. Returns false when the run has no readable plan. */
static bool run_plan_counts(const hola_agent_t *agent, unsigned *total,
                            unsigned *done, char **next_open) {
    if (next_open) *next_open = NULL;
    if (!agent || !agent->run_plan_id) return false;
    hola_task_plan_t *plan = hola_task_plan_load(agent->config.project_root,
                                                 agent->run_plan_id);
    if (!plan) return false;
    unsigned t = 0, d = 0;
    const char *next = NULL;
    for (size_t i = 0; i < plan->task_count; i++) {
        t++;
        if (plan->tasks[i].status == HOLA_TASK_DONE) d++;
        else if (!next) next = plan->tasks[i].title;
    }
    if (total) *total = t;
    if (done) *done = d;
    if (next_open && next) *next_open = strdup(next);
    hola_task_plan_free(plan);
    return true;
}

/* True when a plan this run touched exists and has every task done. */
static bool run_plan_all_done(const hola_agent_t *agent) {
    unsigned total = 0, done = 0;
    return run_plan_counts(agent, &total, &done, NULL) && done == total;
}

/* Text of a run that a limit stopped: the model's last words, then the limit
 * that ended the run. The stop is reported, never worked around. */
static char *limit_stop_text(const char *last_text, const char *reason) {
    const char *why = reason ? reason : "a run limit was reached";
    size_t size = strlen(why) + (last_text ? strlen(last_text) : 0) + 64;
    char *out = malloc(size);
    if (!out) return NULL;
    if (last_text && *last_text)
        snprintf(out, size, "%s\n\nStopped: %s.", last_text, why);
    else
        snprintf(out, size, "Stopped: %s.", why);
    return out;
}

/* ---- run tool log -------------------------------------------------------
 * What the run did, recorded from the tool calls themselves: the basis of the
 * end-of-run summary line. Nothing here decides whether the run may end. */
static void run_log_reset(hola_agent_t *agent) {
    for (size_t i = 0; i < agent->run_changed_count; i++)
        free(agent->run_changed_paths[i]);
    agent->run_changed_count = 0;
    agent->run_unnamed_writes = 0;
    agent->run_commands = agent->run_commands_failed = 0;
    agent->run_side_effect = false;
    free(agent->run_next_open_task);
    agent->run_next_open_task = NULL;
    memset(&agent->run_summary, 0, sizeof(agent->run_summary));
}

static void run_changed_add(hola_agent_t *agent, const char *path) {
    for (size_t i = 0; i < agent->run_changed_count; i++)
        if (strcmp(agent->run_changed_paths[i], path) == 0) return;
    if (agent->run_changed_count == agent->run_changed_cap) {
        size_t cap = agent->run_changed_cap ? agent->run_changed_cap * 2 : 8;
        char **grown = realloc(agent->run_changed_paths, cap * sizeof(char *));
        if (!grown) { agent->run_unnamed_writes++; return; }
        agent->run_changed_paths = grown;
        agent->run_changed_cap = cap;
    }
    char *copy = strdup(path);
    if (!copy) { agent->run_unnamed_writes++; return; }
    agent->run_changed_paths[agent->run_changed_count++] = copy;
}

/* True when a shell result reports a non-zero exit ("exit: N"). */
static bool shell_result_failed_exit(const char *content) {
    const char *marker = content ? strstr(content, "exit: ") : NULL;
    if (!marker) return false;
    char *end = NULL;
    long code = strtol(marker + 6, &end, 10);
    return end != marker + 6 && code != 0;
}

static void record_run_effects(hola_agent_t *agent, const hola_tool_entry_t *entry,
                               const hola_tool_call_t *tc,
                               const hola_tool_result_t *result, bool is_error) {
    if (!agent || !entry || !result) return;
    bool ok = !is_error && result->status == HOLA_TOOL_STATUS_SUCCESS;
    if (entry->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC) {
        agent->run_commands++;
        if (!ok || shell_result_failed_exit(result->content)) agent->run_commands_failed++;
        else agent->run_side_effect = true;   /* exited 0, or started a job */
        return;
    }
    if (ok && (entry->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
               entry->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE)) {
        agent->run_side_effect = true;
        const cJSON *path = tc && tc->arguments
            ? cJSON_GetObjectItemCaseSensitive(tc->arguments, "path") : NULL;
        if (!cJSON_IsString(path) || !path->valuestring || !*path->valuestring)
            path = tc && tc->arguments
                ? cJSON_GetObjectItemCaseSensitive(tc->arguments, "file") : NULL;
        if (cJSON_IsString(path) && path->valuestring && *path->valuestring)
            run_changed_add(agent, path->valuestring);
        else
            agent->run_unnamed_writes++;
    }
}

/* Fill run_summary from the run's tool log and plan. Called once as the run
 * ends; the pointers it hands out stay valid until the next run starts. */
static void run_seal_summary(hola_agent_t *agent) {
    hola_run_summary_t *s = &agent->run_summary;
    memset(s, 0, sizeof(*s));
    s->files_changed = (unsigned)agent->run_changed_count + agent->run_unnamed_writes;
    s->changed_paths = (const char *const *)agent->run_changed_paths;
    s->changed_path_count = (unsigned)agent->run_changed_count;
    s->commands = agent->run_commands;
    s->commands_failed = agent->run_commands_failed;
    char *next = NULL;
    unsigned total = 0, done = 0;
    if (run_plan_counts(agent, &total, &done, &next)) {
        s->plan_tasks = total;
        s->plan_done = done;
        free(agent->run_next_open_task);
        agent->run_next_open_task = next;
        s->plan_next = next;
    } else {
        free(next);
    }
}

/* The model's text alone: is it a promise to act, not an answer? Only the
 * local decider judges it, and only a "promise" verdict at high confidence
 * counts. Without a decider, or when unsure, the reply is an answer. */
#define PROMISE_CONFIDENCE 0.85
static bool reply_is_promise_to_act(const char *content) {
    if (!content || !*content || !hola_decision_available()) return false;
    size_t len = strlen(content);
    if (len > 1500) len = hola_utf8_sanitize(content, len, 1500, HOLA_UTF_FLOOR);
    cJSON *state = cJSON_CreateObject();
    if (!state) return false;
    char *snippet = strndup(content, len);
    if (snippet) cJSON_AddStringToObject(state, "reply", snippet);
    free(snippet);
    static const char *const criteria[] = {
        "final", "The reply answers the user, reports a finished result, or asks the user something",
        "promise", "The reply only says the assistant is about to act (a next step it has not taken yet)",
        NULL, NULL
    };
    cJSON *answer = hola_decision_question(state, "promise", "choice",
        "Is this assistant reply a final answer to the user, or only an announcement "
        "that it is about to act?", criteria);
    cJSON_Delete(state);
    if (!answer) return false;
    const cJSON *choice = cJSON_GetObjectItemCaseSensitive(answer, "choice");
    const cJSON *probs = cJSON_GetObjectItemCaseSensitive(answer, "probabilities");
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(probs, "promise");
    bool promise = cJSON_IsString(choice) && !strcmp(choice->valuestring, "promise") &&
                   cJSON_IsNumber(p) && p->valuedouble >= PROMISE_CONFIDENCE;
    cJSON_Delete(answer);
    return promise;
}

static bool assistant_only_internal_retrievals(const hola_message_t *m) {
    if (!m || m->role != HOLA_ROLE_ASSISTANT || !m->tool_calls) return false;
    for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next)
        if (!internal_retrieval_tool_name(tc->name)) return false;
    return true;
}

/* Retrieval responses are working memory, not durable prompt history. Once a
 * later assistant response has consumed a retrieval call + its tool results,
 * the whole protocol group can be removed from the hot message chain. This runs
 * only when the history spills (spill_cold_history), because removing a group
 * rewrites the middle of the prompt and costs the provider's prefix cache. The
 * underlying context/tool catalog remains recoverable through
 * context_search/tool_search. */
static unsigned purge_consumed_internal_retrievals(hola_agent_t *agent) {
    if (!agent || !agent->messages) return 0;
    unsigned removed = 0;
    hola_message_t *m = agent->messages;
    while (m) {
        hola_message_t *next_scan = m->next;
        if (!assistant_only_internal_retrievals(m)) { m = next_scan; continue; }

        hola_message_t *end = m;
        unsigned expected = 0, got = 0;
        for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) expected++;
        hola_message_t *q = m->next;
        while (q && q->role == HOLA_ROLE_TOOL && got < expected) {
            if (!internal_retrieval_tool_name(q->name)) break;
            end = q;
            got++;
            q = q->next;
        }
        if (got != expected) { m = next_scan; continue; }

        bool consumed = false;
        for (hola_message_t *later = end->next; later; later = later->next) {
            if (later->role == HOLA_ROLE_ASSISTANT) { consumed = true; break; }
        }
        if (!consumed) { m = end->next; continue; }

        hola_message_t *prev = m->prev;
        hola_message_t *after = end->next;
        if (prev) prev->next = after; else agent->messages = after;
        if (after) after->prev = prev;
        m->prev = NULL;
        end->next = NULL;
        hola_message_chain_free(m);
        removed += expected + 1;
        m = after;
    }
    return removed;
}

static hola_tool_result_t *dispatch_context_meta_tool(hola_agent_t *agent,
                                                       const char *name,
                                                       const cJSON *arguments) {
    if (!context_search_runtime_enabled(agent))
        return hola_tool_result_new_error("Context search is not active for this task.", 0);
    if (strcmp(name, "context_search") == 0) {
        cJSON *q = arguments ? cJSON_GetObjectItemCaseSensitive(arguments, "query") : NULL;
        if (!cJSON_IsString(q) || !q->valuestring || !*q->valuestring)
            return hola_tool_result_new_error("context_search requires a non-empty query.", 0);
        unsigned limit = 5;
        cJSON *lj = cJSON_GetObjectItemCaseSensitive(arguments, "limit");
        if (cJSON_IsNumber(lj) && lj->valueint > 0) limit = (unsigned)lj->valueint;
        if (limit > 8) limit = 8;
        cJSON *sj = cJSON_GetObjectItemCaseSensitive(arguments, "scope");
        bool all = cJSON_IsString(sj) && strcmp(sj->valuestring, "all") == 0;
        const char *scope = all ? NULL : agent->context_scope_id;
        char *json = hola_context_store_search(agent->context_store, q->valuestring,
                                               scope, limit, 480);
        /* User requests remain in SQLite even when the hot conversation kept
         * them rather than spilling them to the cold store. Surface them in
         * the same result list so file pages cannot bury the actual ask. */
        if (json && agent->session_db) {
            char *history = hola_session_db_search_user_messages(agent->session_db,
                q->valuestring, all ? NULL : agent->session_id, 3);
            cJSON *base = cJSON_Parse(json);
            cJSON *prior = history ? cJSON_Parse(history) : NULL;
            cJSON *old = base ? cJSON_GetObjectItemCaseSensitive(base, "results") : NULL;
            if (base && cJSON_IsArray(old) && cJSON_IsArray(prior)) {
                cJSON *merged = cJSON_CreateArray();
                unsigned n = 0;
                const cJSON *item;
                cJSON_ArrayForEach(item, prior) {
                    if (n >= limit) break;
                    const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
                    const cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
                    if (!cJSON_IsNumber(id) || !cJSON_IsString(content)) continue;
                    cJSON *hit = cJSON_CreateObject();
                    char mid[40];
                    snprintf(mid, sizeof(mid), "msg-%lld", (long long)id->valuedouble);
                    cJSON_AddStringToObject(hit, "id", mid);
                    cJSON_AddStringToObject(hit, "kind", "user");
                    cJSON_AddStringToObject(hit, "source", "session_db");
                    cJSON_AddNumberToObject(hit, "score", 100);
                    char excerpt[481];
                    snprintf(excerpt, sizeof(excerpt), "%.480s", content->valuestring);
                    cJSON_AddStringToObject(hit, "excerpt", excerpt);
                    cJSON_AddItemToArray(merged, hit);
                    n++;
                }
                cJSON_ArrayForEach(item, old) {
                    if (n >= limit) break;
                    cJSON *copy = cJSON_Duplicate(item, 1);
                    if (copy) { cJSON_AddItemToArray(merged, copy); n++; }
                }
                cJSON_ReplaceItemInObjectCaseSensitive(base, "results", merged);
                cJSON_ReplaceItemInObjectCaseSensitive(base, "count", cJSON_CreateNumber(n));
                free(json);
                json = cJSON_PrintUnformatted(base);
            }
            cJSON_Delete(base);
            cJSON_Delete(prior);
            free(history);
        }
        hola_tool_result_t *r = hola_tool_result_new_success(json ? json : "{\"results\":[]}");
        free(json);
        return r;
    }
    if (strcmp(name, "context_get") == 0) {
        cJSON *id = arguments ? cJSON_GetObjectItemCaseSensitive(arguments, "id") : NULL;
        if (!cJSON_IsString(id) || !id->valuestring || !*id->valuestring)
            return hola_tool_result_new_error("context_get requires an id returned by context_search.", 0);
        if (agent->session_db && strncmp(id->valuestring, "msg-", 4) == 0) {
            char *end = NULL;
            long message_id = strtol(id->valuestring + 4, &end, 10);
            if (end && !*end && message_id > 0) {
                char *record = hola_session_db_get_user_message(agent->session_db, message_id);
                hola_tool_result_t *r = hola_tool_result_new_success(record ? record :
                    "{\"error\":\"context record not found\"}");
                free(record);
                return r;
            }
        }
        size_t max_bytes = 4096;
        cJSON *mj = cJSON_GetObjectItemCaseSensitive(arguments, "max_bytes");
        if (cJSON_IsNumber(mj) && mj->valuedouble > 0) max_bytes = (size_t)mj->valuedouble;
        if (max_bytes > 8192) max_bytes = 8192;
        char *json = hola_context_store_get(agent->context_store, id->valuestring, max_bytes);
        hola_tool_result_t *r = hola_tool_result_new_success(json ? json : "{\"error\":\"not found\"}");
        free(json);
        return r;
    }
    return NULL;
}

static void sanitize_artifact_component(const char *src, char *dst, size_t cap) {
    size_t o = 0;
    if (!src) src = "unknown";
    for (; *src && o + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        dst[o++] = (isalnum(c) || c == '-' || c == '_') ? (char)c : '_';
    }
    dst[o] = '\0';
}

/* Preserve the full result on disk but keep only high-signal head/tail
 * evidence in hot history. Callbacks still see the full result first. */
static char *tool_result_for_history(const hola_agent_t *agent,
                                     const hola_tool_call_t *tc,
                                     const hola_tool_result_t *result) {
    const char *content = result && result->content ? result->content : "";
    size_t len = strlen(content);
    size_t limit = hola_tool_result_inline_limit();
    if (!token_efficient_runtime_enabled() || len <= limit)
        return strdup(content);

    char relative[512] = {0};
    const char *root = agent ? agent->config.project_root : NULL;
    if (root && *root) {
        char hola_dir[PATH_MAX], artifacts_dir[PATH_MAX], full[PATH_MAX];
        snprintf(hola_dir, sizeof(hola_dir), "%s/.hola", root);
        mkdir(hola_dir, 0755);
        snprintf(artifacts_dir, sizeof(artifacts_dir), "%s/.hola/artifacts", root);
        mkdir(artifacts_dir, 0755);

        char sid[96], call[128];
        sanitize_artifact_component(agent->session_id, sid, sizeof(sid));
        sanitize_artifact_component(tc ? tc->id : NULL, call, sizeof(call));
        snprintf(relative, sizeof(relative), ".hola/artifacts/%s-%s.txt", sid, call);
        snprintf(full, sizeof(full), "%s/%s", root, relative);
        FILE *f = fopen(full, "wb");
        if (f) {
            fwrite(content, 1, len, f);
            fclose(f);
        } else {
            relative[0] = '\0';
        }
    }

    size_t marker_room = 512;
    size_t payload = limit > marker_room ? limit - marker_room : limit / 2;
    size_t head = hola_utf8_sanitize(content, len, payload * 2 / 3, HOLA_UTF_FLOOR);
    size_t tail_start = hola_utf8_sanitize(content, len, len - (payload - payload * 2 / 3),
                                          HOLA_UTF_CEIL);
    size_t tail = len - tail_start;
    if (head + tail > len) return strdup(content);

    size_t cap = head + tail + marker_room + 1;
    char *out = malloc(cap);
    if (!out) return strdup(content);
    snprintf(out, cap,
             "%.*s\n\n[... %zu bytes omitted from hot context%s%s ...]\n\n%.*s",
             (int)head, content, len - head - tail,
             relative[0] ? "; full result: " : "",
             relative[0] ? relative : "",
             (int)tail, content + tail_start);
    return out;
}

/* --- repeat stubs ---------------------------------------------------------
 * A model that re-reads a page it already has pays for the same bytes again on
 * every later request. When a tool result is byte-identical to an earlier
 * result of the same tool that is still in the hot chain, the new copy goes
 * into history as a short stub that names the earlier call. The earlier
 * message is never edited (the history stays append-only), and the full bytes
 * still reach the context store, the working set and the frame. */
#define REPEAT_STUB_MIN_BYTES 800

static bool repeat_stubs_enabled(void) {
    const char *v = hola_env_get("HOLA_REPEAT_STUBS");
    return !(v && (*v == '0' || *v == 'n' || *v == 'N' ||
                   *v == 'f' || *v == 'F'));
}

static const hola_tool_call_t *call_in_chain(const hola_agent_t *agent, const char *id) {
    if (!id) return NULL;
    for (const hola_message_t *m = agent->messages; m; m = m->next) {
        if (m->role != HOLA_ROLE_ASSISTANT) continue;
        for (const hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next)
            if (tc->id && strcmp(tc->id, id) == 0) return tc;
    }
    return NULL;
}

/* Walks the messages from the newest backwards while they lie within the
 * newest 60% of the hot-history budget (counted in estimated tokens from the
 * tail). A spill keeps roughly that newest share and drops the rest, so a
 * message found here is not about to leave the prompt. The window is the
 * budget, not the chain's own size: a short chain would otherwise rule out its
 * own first result. Returns the first message for which `match` holds, or NULL. */
typedef bool (*hot_match_fn)(const hola_message_t *m, const void *ctx);

static const hola_message_t *hot_window_find(const hola_agent_t *agent,
                                             hot_match_fn match, const void *ctx) {
    unsigned long long limit = (unsigned long long)hot_history_token_budget(agent) * 6 / 10;
    const hola_message_t *tail = agent->messages;
    while (tail && tail->next) tail = tail->next;
    unsigned long long acc = 0;
    for (const hola_message_t *m = tail; m; m = m->prev) {
        acc += hola_estimate_message_tokens(m);
        if (acc > limit) break;
        if (match(m, ctx)) return m;
    }
    return NULL;
}

typedef struct { const char *tool; const char *content; size_t len; } repeat_match_t;

static bool repeat_match(const hola_message_t *m, const void *vctx) {
    const repeat_match_t *c = vctx;
    return m->role == HOLA_ROLE_TOOL && m->name && strcmp(m->name, c->tool) == 0 &&
           m->content && strlen(m->content) == c->len &&
           memcmp(m->content, c->content, c->len) == 0 &&
           !(m->finish_reason && strcmp(m->finish_reason, "error") == 0);
}

/* The newest successful tool message of the same tool whose content is
 * byte-identical to `content`, inside the hot window. NULL otherwise. */
static const hola_message_t *repeat_source(const hola_agent_t *agent, const char *tool,
                                           const char *content, size_t len) {
    repeat_match_t c = { tool, content, len };
    return hot_window_find(agent, repeat_match, &c);
}

/* Malloc'd stub replacing `history_result`, or NULL to keep the full text.
 * Reads the record of the previous tool result (before the caller updates it). */
static char *repeat_stub_for(const hola_agent_t *agent, const hola_tool_call_t *tc,
                             const char *call_key, bool call_is_error,
                             const char *history_result) {
    if (!history_result || call_is_error || !repeat_stubs_enabled()) return NULL;
    size_t len = strlen(history_result);
    if (len < REPEAT_STUB_MIN_BYTES) return NULL;
    if (strcmp(tc->name, "context_search") == 0 || strcmp(tc->name, "context_get") == 0 ||
        strcmp(tc->name, "tool_search") == 0)
        return NULL;
    /* Escape hatch: a call whose previous result was already a stub gets the
     * full text, so a model that cannot see the earlier result is never stuck. */
    if (agent->repeat_last_stubbed && agent->repeat_last_key && call_key &&
        strcmp(agent->repeat_last_key, call_key) == 0)
        return NULL;
    const hola_message_t *src = repeat_source(agent, tc->name, history_result, len);
    if (!src) return NULL;

    const hola_tool_call_t *prev = call_in_chain(agent, src->tool_call_id);
    char *args = prev && prev->arguments ? cJSON_PrintUnformatted(prev->arguments) : NULL;
    if (!args) args = strdup("{}");
    if (!args) return NULL;
    size_t cut = hola_utf8_sanitize(args, strlen(args), 80, HOLA_UTF_FLOOR);
    args[cut] = '\0';

    size_t cap = strlen(src->tool_call_id) + strlen(tc->name) + cut + 256;
    char *stub = malloc(cap);
    if (stub)
        snprintf(stub, cap,
                 "[unchanged: identical to the output of the earlier call %s (%s %s) "
                 "which is still in this conversation; nothing new to read. If you need "
                 "different lines, call with a different offset/limit.]",
                 src->tool_call_id, tc->name, args);
    free(args);
    return stub;
}

/* --- read deltas ----------------------------------------------------------
 * Pages of one file overlap: a model that re-reads page 1 with a larger limit
 * pays for the same lines again on every later request. When the first lines
 * of a new read_file page are still visible in the hot history for the same,
 * unchanged file, the page goes into history as only the lines it has not
 * shown (a header with the shifted range and a one-line note), or as a stub
 * when every line was shown. The earlier messages are never edited. Coverage
 * is what each carrying message delivered, so a spilled or compressed result
 * never counts. HOLA_READ_DELTA=0 disables it. */

static bool read_delta_enabled(void) {
    const char *v = hola_env_get("HOLA_READ_DELTA");
    return !(v && strcmp(v, "0") == 0);
}

/* A read_file page as the plugin formats it:
 *   === path (lines A-B; bytes X-Y) ===\n<lines>(marker)
 * where the marker is "=== end of file ===", "=== more: read_file offset=N ===" or
 * "=== more: read_file byte_offset=N (continues this line) ===". */
typedef struct {
    unsigned first, last;            /* lines in the header */
    unsigned long long byte_first, byte_end;
    const char *body;                /* first byte of the lines */
    const char *marker;              /* the continuation or end-of-file line */
    bool partial;                    /* the page ends inside line `last` */
} read_page_t;

/* Parses an unsigned number followed by `sep`; returns the text after `sep`. */
static const char *read_num_then(const char *p, const char *sep, unsigned long long *out) {
    if (!isdigit((unsigned char)*p)) return NULL;
    char *end = NULL;
    *out = strtoull(p, &end, 10);
    if (!end || strncmp(end, sep, strlen(sep)) != 0) return NULL;
    return end + strlen(sep);
}

static bool read_page_parse(const char *content, const char *path, read_page_t *pg) {
    size_t plen = strlen(path);
    if (strncmp(content, "=== ", 4) != 0 || strncmp(content + 4, path, plen) != 0) return false;
    const char *p = content + 4 + plen;
    if (strncmp(p, " (lines ", 8) != 0) return false;
    p += 8;
    unsigned long long a = 0, b = 0, x = 0, y = 0;
    p = read_num_then(p, "-", &a);
    if (p) p = read_num_then(p, "; bytes ", &b);
    if (p) p = read_num_then(p, "-", &x);
    if (p) p = read_num_then(p, ") ===\n", &y);
    if (!p || a < 1 || b < a || y < x || b > UINT_MAX) return false;

    const char *body = p;
    const char *nl = strrchr(content, '\n');
    if (!nl || nl + 1 < body) return false;     /* the header line has its newline */
    const char *marker = nl + 1;
    bool partial = false;
    if (strcmp(marker, "=== end of file ===") != 0) {
        if (strncmp(marker, "=== more: read_file offset=", 27) == 0) {
            /* whole lines */
        } else if (strncmp(marker, "=== more: read_file byte_offset=", 32) == 0) {
            partial = true;
        } else {
            return false;
        }
    }
    unsigned long long lines = 0;
    for (const char *s = body; s < marker; s++) if (*s == '\n') lines++;
    if (lines != b - a + 1) return false;       /* the body is exactly lines A..B */

    pg->first = (unsigned)a;
    pg->last = (unsigned)b;
    pg->byte_first = x;
    pg->byte_end = y;
    pg->body = body;
    pg->marker = marker;
    pg->partial = partial;
    return true;
}

/* Bytes of body up to and including its n-th newline (n >= 1). */
static size_t read_body_prefix(const char *body, const char *end, unsigned n) {
    const char *p = body;
    while (p < end && n) if (*p++ == '\n') n--;
    return (size_t)(p - body);
}

static unsigned read_estimate_span(const char *from, const char *to) {
    size_t n = (size_t)(to - from);
    char *s = malloc(n + 1);
    if (!s) return 0;
    memcpy(s, from, n);
    s[n] = '\0';
    unsigned tokens = hola_estimate_tokens(s);
    free(s);
    return tokens;
}

static bool read_carrier_match(const hola_message_t *m, const void *vid) {
    return m->role == HOLA_ROLE_TOOL && m->tool_call_id &&
           strcmp(m->tool_call_id, (const char *)vid) == 0;
}

/* A range counts only while its call is still in the chain and its carrying
 * message is inside the hot window (the same window the repeat stubs use). */
static bool read_range_visible(const hola_agent_t *agent, const char *call_id) {
    return call_id && call_in_chain(agent, call_id) &&
           hot_window_find(agent, read_carrier_match, call_id) != NULL;
}

/* The last line K (at most `end`) such that lines first..K are all visible. */
static unsigned read_covered_through(const hola_agent_t *agent, const read_delta_file_t *cf,
                                     unsigned first, unsigned end) {
    unsigned k = first - 1;
    bool progress = true;
    while (progress && k < end) {
        progress = false;
        for (unsigned i = 0; i < cf->n; i++) {
            const read_delta_range_t *r = &cf->ranges[i];
            if (r->first <= k + 1 && r->last > k && read_range_visible(agent, r->call_id)) {
                k = r->last;
                progress = true;
            }
        }
    }
    return k < end ? k : end;
}

/* Comma-separated call ids of the visible ranges that overlap lines first..last.
 * Malloc'd; NULL on allocation failure. */
static char *read_carrier_ids(const hola_agent_t *agent, const read_delta_file_t *cf,
                              unsigned first, unsigned last) {
    size_t cap = 1;
    for (unsigned i = 0; i < cf->n; i++) cap += strlen(cf->ranges[i].call_id) + 2;
    char *out = calloc(cap, 1);
    if (!out) return NULL;
    size_t off = 0;
    for (unsigned i = 0; i < cf->n; i++) {
        const read_delta_range_t *r = &cf->ranges[i];
        if (r->first > last || r->last < first || !read_range_visible(agent, r->call_id))
            continue;
        off += (size_t)snprintf(out + off, cap - off, "%s%s", off ? ", " : "", r->call_id);
    }
    return out;
}

static void read_delta_drop_ranges(read_delta_file_t *cf) {
    for (unsigned r = 0; r < cf->n; r++) free(cf->ranges[r].call_id);
    cf->n = 0;
    cf->last_reduced = false;
}

/* The coverage slot for `path` at this stat version, created or reset as
 * needed (least recently used slot evicted). NULL on allocation failure. */
static read_delta_file_t *read_delta_touch(hola_agent_t *agent, const char *path,
                                           long long mtime_ns, long long size) {
    read_delta_file_t *slot = NULL, *victim = NULL;
    for (unsigned i = 0; i < READ_DELTA_FILES; i++) {
        read_delta_file_t *e = &agent->read_delta[i];
        if (e->path && strcmp(e->path, path) == 0) { slot = e; break; }
        if (!victim || (!e->path && victim->path) ||
            (e->path && victim->path && e->seq < victim->seq))
            victim = e;
    }
    if (!slot) {
        slot = victim;
        read_delta_drop_ranges(slot);
        free(slot->path);
        slot->path = strdup(path);
        if (!slot->path) { slot->path = NULL; return NULL; }
        slot->mtime_ns = mtime_ns;
        slot->size = size;
    } else if (slot->mtime_ns != mtime_ns || slot->size != size) {
        read_delta_drop_ranges(slot);   /* the file changed: its old lines are not the new ones */
        slot->mtime_ns = mtime_ns;
        slot->size = size;
    }
    slot->seq = ++agent->read_delta_seq;
    return slot;
}

static void read_delta_record(read_delta_file_t *cf, unsigned first, unsigned last,
                              const char *call_id) {
    if (last < first || !call_id) return;
    if (cf->n == READ_DELTA_RANGES) {
        free(cf->ranges[0].call_id);
        memmove(&cf->ranges[0], &cf->ranges[1], sizeof(cf->ranges[0]) * (READ_DELTA_RANGES - 1));
        cf->n--;
    }
    char *dup = strdup(call_id);
    if (!dup) return;
    cf->ranges[cf->n].first = first;
    cf->ranges[cf->n].last = last;
    cf->ranges[cf->n].call_id = dup;
    cf->n++;
}

/* Malloc'd replacement for `content` (a successful read_file page), or NULL to
 * keep the page. Records the lines the history message actually carries. The
 * caller sends the replacement only when no repeat stub applies, so the record
 * always matches the message that is kept. */
static char *read_delta_for(hola_agent_t *agent, const hola_tool_call_t *tc,
                            const char *content, bool call_is_error, unsigned *saved) {
    *saved = 0;
    if (call_is_error || !tc || !tc->name || strcmp(tc->name, "read_file") != 0 ||
        !tc->id || !tc->arguments || !content || !read_delta_enabled())
        return NULL;
    if (cJSON_HasObjectItem(tc->arguments, "byte_offset")) return NULL;
    const cJSON *pathj = cJSON_GetObjectItemCaseSensitive(tc->arguments, "path");
    if (!cJSON_IsString(pathj) || !pathj->valuestring || !*pathj->valuestring) return NULL;
    const char *path = pathj->valuestring;

    read_page_t pg;
    if (!read_page_parse(content, path, &pg)) return NULL;
    struct stat st;
    if (stat(path, &st) != 0) return NULL;   /* the plugin opens the path as given */
    long long mtime_ns = (long long)STAT_MTIM(st).tv_sec * 1000000000LL + STAT_MTIM(st).tv_nsec;
    read_delta_file_t *cf = read_delta_touch(agent, path, mtime_ns, (long long)st.st_size);
    if (!cf) return NULL;

    /* A partial last line is not delivered whole, so it is never covered. */
    unsigned end = pg.partial ? pg.last - 1 : pg.last;
    bool retry = cf->last_reduced && cf->last_first == pg.first && cf->last_last == pg.last;
    unsigned covered = retry ? pg.first - 1 : read_covered_through(agent, cf, pg.first, end);
    char *out = NULL;
    unsigned rec_first = pg.first, rec_last = end;   /* what this message delivers */

    if (!retry && covered >= pg.last) {
        /* Every line was shown: a stub that keeps the page's continuation line. */
        char *ids = read_carrier_ids(agent, cf, pg.first, covered);
        if (!ids) return NULL;
        size_t cap = strlen(path) + strlen(ids) + strlen(pg.marker) + 256;
        out = malloc(cap);
        if (out)
            snprintf(out, cap,
                     "[unchanged: lines %u-%u of %s were already returned by earlier call(s) %s "
                     "and are still in this conversation; nothing new here.]\n%s",
                     pg.first, pg.last, path, ids, pg.marker);
        free(ids);
        *saved = read_estimate_span(pg.body, pg.marker);
        rec_first = 1; rec_last = 0;                 /* a stub delivers nothing new */
    } else if (!retry && covered >= pg.first) {
        /* Lines first..covered were shown: send the rest under a shifted header. */
        unsigned k = covered;
        size_t cut = read_body_prefix(pg.body, pg.marker, k - pg.first + 1);
        char *ids = read_carrier_ids(agent, cf, pg.first, k);
        if (!ids) return NULL;
        size_t rest = strlen(pg.body + cut);
        size_t cap = strlen(path) + strlen(ids) + rest + 320;
        out = malloc(cap);
        if (out) {
            int h = snprintf(out, cap,
                             "=== %s (lines %u-%u; bytes %llu-%llu) ===\n"
                             "[lines %u-%u of this page were already returned by call %s and "
                             "are still above; showing %u-%u]\n",
                             path, k + 1, pg.last, pg.byte_first + cut, pg.byte_end,
                             pg.first, k, ids, k + 1, pg.last);
            if (h > 0) memcpy(out + h, pg.body + cut, rest + 1);
        }
        free(ids);
        *saved = read_estimate_span(pg.body, pg.body + cut);
        rec_first = k + 1;
    }
    /* Without a replacement the message carries the whole page (this is also
     * the escape hatch: a page that was just reduced is sent in full). */
    if (out) {
        read_delta_record(cf, rec_first, rec_last, tc->id);
        cf->last_reduced = true;
    } else {
        read_delta_record(cf, pg.first, end, tc->id);
        cf->last_reduced = false;
    }
    cf->last_first = pg.first;
    cf->last_last = pg.last;
    if (!out) *saved = 0;
    return out;
}

/* --- prompt trace dumping ------------------------------------------ */

/* End the current session row, if any. Called from all hola_agent_run exits. */
static void agent_end_session(hola_agent_t *agent, const char *reason) {
    if (!agent || !agent->session_db || !agent->session_id) return;
    hola_session_db_end_session(agent->session_db, agent->session_id, reason);
}

/* Compare shell evidence without treating the runner's changing runtime
 * measurement as new information. Keep exit status and output in the hash. */
/* ---- fuzzy repeat second opinion (nudge only) ----------------------------
 * The exact guard below catches a repeated command whose result is unchanged.
 * It cannot see paraphrases ("grep -rn TODO src" then "rg -n TODO src/"). When
 * a local decider (Laya) is installed, ask it whether the new command repeats a
 * recent one. The answer can only add a hint; it never stops a run, and any
 * failure or missing model means silence. A hint needs two consecutive flags.
 *
 * Measured on 344 local cases (Laya typed-decisions, noul question, object
 * state): paraphrased commands vs look-alikes with a changed target separate at
 * AUC 0.99. At the default 0.62 it flags 40% of paraphrases and 2.5% of
 * unrelated commands that passed the overlap gate, so two consecutive false
 * flags occur about 0.06% of the time. The scores are compressed and the model
 * is over-confident, so the threshold is tuned, not 0.5. Each question costs
 * about 1.6 s on CPU and is only asked for commands related to a recent one. */
static double repeat_nudge_threshold(void) {
    const char *v = getenv("HOLA_REPEAT_NUDGE_AT");
    if (v && *v) {
        char *end = NULL;
        double d = strtod(v, &end);
        if (end != v && *end == '\0' && d >= 0.05 && d <= 0.99) return d;
    }
    return 0.62;
}

enum { REPEAT_TOKENS = 96, REPEAT_TOKEN_LEN = 40, REPEAT_RECENT = 6 };

/* Split a command into its program name and its non-flag argument tokens
 * (trailing '/' and a leading "./" ignored), so that "grep -rn TODO src" and
 * "rg -n TODO src/" compare as the same {TODO, src}. */
static size_t repeat_args(const char *s, char (*args)[REPEAT_TOKEN_LEN], char *program) {
    size_t n = 0;
    bool first = true;
    program[0] = '\0';
    while (*s) {
        while (*s && !(isalnum((unsigned char)*s) || strchr("_./*-", *s))) s++;
        size_t len = 0;
        while (s[len] && (isalnum((unsigned char)s[len]) || strchr("_./*-", s[len]))) len++;
        if (!len) break;
        char tok[REPEAT_TOKEN_LEN];
        size_t copy = len < REPEAT_TOKEN_LEN - 1 ? len : REPEAT_TOKEN_LEN - 1;
        memcpy(tok, s, copy);
        tok[copy] = '\0';
        s += len;
        if (first) { memcpy(program, tok, copy + 1); first = false; continue; }
        if (tok[0] == '-') continue;                    /* a flag */
        size_t tl = strlen(tok);
        while (tl > 1 && tok[tl - 1] == '/') tok[--tl] = '\0';
        const char *t = tok;
        while (!strncmp(t, "./", 2) && t[2]) t += 2;
        bool dup = false;
        for (size_t i = 0; i < n && !dup; i++) dup = strcmp(args[i], t) == 0;
        if (!dup && n < REPEAT_TOKENS) snprintf(args[n++], REPEAT_TOKEN_LEN, "%s", t);
    }
    return n;
}

/* How related two commands are: overlap of their arguments, or 1 when neither
 * has arguments and they run the same program ("python3 --version" vs
 * "python3 -V"). A cheap gate so the model is only asked about calls that look
 * related to something recent. */
static double repeat_overlap(const char *a, const char *b) {
    char (*ta)[REPEAT_TOKEN_LEN] = malloc(REPEAT_TOKENS * REPEAT_TOKEN_LEN);
    char (*tb)[REPEAT_TOKEN_LEN] = malloc(REPEAT_TOKENS * REPEAT_TOKEN_LEN);
    double r = 0;
    if (ta && tb) {
        char pa[REPEAT_TOKEN_LEN], pb[REPEAT_TOKEN_LEN];
        size_t na = repeat_args(a, ta, pa), nb = repeat_args(b, tb, pb), common = 0;
        for (size_t i = 0; i < na; i++)
            for (size_t j = 0; j < nb; j++)
                if (strcmp(ta[i], tb[j]) == 0) { common++; break; }
        size_t uni = na + nb - common;
        if (uni) r = (double)common / (double)uni;
        else r = (pa[0] && strcmp(pa, pb) == 0) ? 1.0 : 0.0;
    }
    free(ta); free(tb);
    return r;
}

/* Probability (0..1) that the shell command in `key` repeats one in `window`
 * (oldest first starting at `next`), or -1 when not asked or no answer. */
static double shell_repeat_judgment(hola_agent_t *agent, char *const *window, unsigned n,
                                    unsigned next, const char *key) {
    if (!hola_decision_available()) return -1;
    const char *sep = strchr(key, '\x1e');
    const char *cmd = sep ? sep + 1 : key;
    const char *recent[REPEAT_RECENT];
    size_t nr = 0;
    for (unsigned i = 0; i < n; i++) {
        const char *k = window[(next + i) % n];
        if (!k) continue;
        const char *ks = strchr(k, '\x1e');
        const char *c = ks ? ks + 1 : k;
        if (strcmp(c, cmd) == 0) continue;   /* same command, different evidence: not a repeat */
        bool dup = false;
        for (size_t j = 0; j < nr && !dup; j++) dup = strcmp(recent[j], c) == 0;
        if (dup) continue;
        if (nr == REPEAT_RECENT) { memmove(recent, recent + 1, (REPEAT_RECENT - 1) * sizeof(*recent)); nr--; }
        recent[nr++] = c;
    }
    double best = 0;
    for (size_t j = 0; j < nr; j++) {
        double o = repeat_overlap(cmd, recent[j]);
        if (o > best) best = o;
    }
    if (nr == 0 || best < 0.3) return -1;

    cJSON *state = cJSON_CreateObject();
    if (!state) return -1;
    cJSON *arr = cJSON_AddArrayToObject(state, "recent_calls");
    for (size_t j = 0; arr && j < nr; j++) {
        char clipped[261];
        snprintf(clipped, sizeof(clipped), "%.260s", recent[j]);
        cJSON_AddItemToArray(arr, cJSON_CreateString(clipped));
    }
    char clipped[261];
    snprintf(clipped, sizeof(clipped), "%.260s", cmd);
    cJSON_AddStringToObject(state, "new_call", clipped);
    static const char *const criteria[] = {
        "true", "It repeats an earlier call and gathers no new information.",
        "false", "It does something different that can gather new information.",
        NULL, NULL
    };
    cJSON *a = hola_decision_question(state, "is_repeat", "noul",
        "Is new_call a repeat of one of recent_calls: the same action on the same target, "
        "gathering no new information, even if it is written differently?",
        criteria);
    cJSON_Delete(state);
    agent->run_repeat_asks++;
    if (!a) return -1;
    double p = -1;
    const cJSON *nv = cJSON_GetObjectItemCaseSensitive(a, "noul");
    if (cJSON_IsNumber(nv) && nv->valuedouble >= 0 && nv->valuedouble <= 1) p = nv->valuedouble;
    cJSON_Delete(a);
    return p;
}

/* Lines that carry no evidence: blank, separators ("---"), bare exit-code
 * echoes ("Exit: 0", "---EXIT: 0") appended by diagnostic tails. */
static bool evidence_noise_line(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) i++;
    if (i == n) return true;
    bool only_sep = true;
    for (size_t k = i; k < n; k++)
        if (!(s[k] == '-' || s[k] == '=' || s[k] == '_' || s[k] == '*' || s[k] == ' ' || s[k] == '\r'))
            { only_sep = false; break; }
    if (only_sep) return true;
    const char *t = s + i;
    size_t m = n - i;
    while (m && *t == '-') { t++; m--; }
    if (m >= 5 && strncasecmp(t, "exit:", 5) == 0) {
        size_t k = 5;
        while (k < m && t[k] == ' ') k++;
        if (k < m && t[k] == '-') k++;
        while (k < m && t[k] >= '0' && t[k] <= '9') k++;
        return k == m || (k < m && t[k] == '\r');
    }
    return false;
}

static void fnv_mix(uint64_t *h, const char *s, size_t n) {
    for (size_t k = 0; k < n; k++) {
        *h ^= (unsigned char)s[k];
        *h *= UINT64_C(1099511628211);
    }
}

/* Fingerprint of the *evidence* in a result: the process outcome (state and
 * exit code) plus the output body. The command echo, risk label, job id, pid
 * and runtime change on every call without meaning anything, and are ignored,
 * as are separator and exit-code-only lines. Both header layouts are handled:
 *   $ cmd / [risk: X, exit: 0, runtime: 5ms] / body
 *   $ cmd / [risk: X] / [job_id: J, state: S, pid: P, exit: E, runtime: R] / body
 * Results without a header (non-shell tools) hash their whole content. */
/* First wait for a waitable call that repeats with an unchanged result
 * (HOLA_REPEAT_BACKOFF_S, default 5; 0 turns waiting off and the guard then
 * stops on count alone). */
static unsigned evidence_backoff_base(void) {
    const char *v = getenv("HOLA_REPEAT_BACKOFF_S");
    if (v && *v) {
        char *end = NULL;
        unsigned long n = strtoul(v, &end, 10);
        if (end != v && *end == '\0') return n > 30 ? 30 : (unsigned)n;
    }
    return 5;
}

/* Wait before the next model call: base, 2x, 4x ... capped at 30 s. */
static unsigned evidence_backoff_seconds(int streak) {
    unsigned d = evidence_backoff_base();
    if (d == 0) return 0;
    for (int i = 1; i < streak && d < 30; i++) d *= 2;
    return d > 30 ? 30 : d;
}

/* How long a waitable call may keep returning the same result before the run
 * stops (HOLA_REPEAT_MAX_WAIT_S, default 180). */
static unsigned evidence_max_wait_seconds(void) {
    return hola_env_uint_positive("HOLA_REPEAT_MAX_WAIT_S", 180);
}

static void sleep_unless_interrupted(hola_agent_t *agent, unsigned seconds) {
    for (unsigned ms = 0; ms < seconds * 1000u && !agent->interrupted; ms += 200)
        usleep(200 * 1000);
}

/* Waits until the profile's requests_per_minute allows another model call. The
 * window is shared with every process using the same endpoint and key. */
static void pace_model_call(hola_agent_t *agent, const hola_agent_callbacks_t *callbacks, void *userdata) {
    unsigned rpm = hola_env_uint_range("HOLA_REQUESTS_PER_MINUTE", agent->config.requests_per_minute, 0, 100000);
    if (!rpm) return;
    char key[17];
    hola_rate_limit_key(agent->config.base_url, agent->config.api_key, key);
    unsigned wait_ms;
    while (!agent->interrupted && (wait_ms = hola_rate_limit_take(key, rpm)) > 0) {
        unsigned s = (wait_ms + 999) / 1000;
        if (callbacks && callbacks->on_rate_wait) callbacks->on_rate_wait(s, false, userdata);
        sleep_unless_interrupted(agent, s);
    }
}

/* Backoff after a 429: 10, 20, 40, then 60 s per try (HOLA_RATE_LIMIT_BACKOFF_S sets the first step). */
static unsigned rate_limit_backoff_s(unsigned attempt) {
    unsigned base = hola_env_uint_range("HOLA_RATE_LIMIT_BACKOFF_S", 10, 0, 60);
    unsigned s = base << (attempt < 3 ? attempt : 3);
    return s > 60 ? 60 : s;
}

static uint64_t shell_result_fingerprint(const hola_tool_result_t *result) {
    const char *content = result && result->content ? result->content : "";
    uint64_t hash = UINT64_C(14695981039346656037);
    bool first = true;
    for (const char *line = content; *line;) {
        const char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (first && n >= 2 && !strncmp(line, "$ ", 2)) {
            /* command echo: identity is carried by the call key */
        } else if ((n >= 7 && !strncmp(line, "[risk: ", 7)) ||
                   (n >= 9 && !strncmp(line, "[job_id: ", 9))) {
            const char *end = memchr(line, ']', n);
            size_t len = end ? (size_t)(end - line) : n;
            for (const char *key = line; key < line + len; key++) {
                bool is_state = key + 7 <= line + len && !strncmp(key, "state: ", 7);
                bool is_exit = key + 6 <= line + len && !strncmp(key, "exit: ", 6);
                if (is_state || is_exit) {
                    size_t k = 0;
                    while (key + k < line + len && key[k] != ',') k++;
                    fnv_mix(&hash, key, k);
                }
            }
        } else if (!evidence_noise_line(line, n)) {
            fnv_mix(&hash, line, n);
            fnv_mix(&hash, "\n", 1);
        }
        first = false;
        line += n + (nl ? 1 : 0);
        if (!nl) break;
    }
    hash ^= result ? (unsigned)result->status : 0;
    return hash;
}

/* the conversation loop */
int hola_agent_run(hola_agent_t *agent,
                     const char *user_input,
                     const hola_agent_callbacks_t *callbacks,
                     void *userdata,
                     char **out_result) {
    return hola_agent_run_with_images(agent, user_input, NULL, 0,
                                      callbacks, userdata, out_result);
}

int hola_agent_run_with_images(hola_agent_t *agent,
                               const char *user_input,
                               const hola_image_t *images,
                               size_t image_count,
                               const hola_agent_callbacks_t *callbacks,
                               void *userdata,
                               char **out_result) {
    if (!agent || !user_input || !out_result) return -1;
    if (image_count > 0 && !images) return -1;
    *out_result = NULL;
    /* Validate the images before any run state changes: the message
     * validator is the one that copies them, so a scratch message decides. */
    if (image_count > 0) {
        hola_message_t *probe = hola_message_new(HOLA_ROLE_USER, NULL);
        bool ok = probe != NULL;
        for (size_t i = 0; ok && i < image_count; i++)
            ok = hola_message_add_image(probe, images[i].mime, images[i].data_b64) == 0;
        hola_message_free(probe);
        if (!ok) return -1;
    }
    agent->interrupted = 0;
    int length_continues = 0;
    const int max_length_continues = 3;

    char *last_invalid_tool = NULL;
    int invalid_count = 0;
    const int max_repeated_invalid = 5;

    /* Repeated non-shell errors are tracked consecutively. Shell execution is
     * different: exploratory commands legitimately revisit old commands, so
     * counting total occurrences anywhere in a rolling window creates false
     * positives. For shell calls we instead track a *stagnation streak*: a
     * result only increments the streak when the same command+evidence was
     * already seen recently; any genuinely new shell evidence resets it. */
    char *last_call_key = NULL;
    int repeat_call_count = 0;
    const int max_repeated_identical_call = 3;
    enum { ERROR_OUTCOME_WINDOW = 16 };
    char *recent_error_outcomes[ERROR_OUTCOME_WINDOW] = {0};
    unsigned next_error_outcome = 0;
    enum { SHELL_REPEAT_WINDOW = 8 };
    char *recent_shell_calls[SHELL_REPEAT_WINDOW] = {0};
    uint64_t recent_shell_results[SHELL_REPEAT_WINDOW] = {0};
    unsigned next_shell_call = 0;
    int shell_stagnation_count = 0;
    unsigned fuzzy_repeat_streak = 0;
    unsigned evidence_wait_total_s = 0;  /* backoff spent waiting on unchanged results */

    /* A text reply that only announces a step gets one nudge per run, and only
     * before a side effect succeeded (see reply_is_promise_to_act). */
    unsigned promise_nudges = 0;
    /* The model's last non-empty text: the words a limit stop reports with. */
    char *last_text = NULL;
    /* Consecutive provider calls that returned nothing; a run with no turn cap
     * must not spin on a provider that keeps failing silently. */
    unsigned empty_responses = 0;
    /* Invalid tool calls in this run, whatever their names: alternating names
     * reset invalid_count, so this total is the hard stop. */
    unsigned invalid_total = 0;
    const unsigned max_invalid_total = 8;

    int result = -1;
    const char *end_reason = "error";
    char *result_text = NULL;

    /* Reset per-run summary exposed to callers. */
    agent->images_refused = false;
    agent->run_asked_user = false;
    agent->run_made_progress = false;
    agent->run_completed_action = false;
    agent->run_prompt_tokens = 0;
    agent->run_completion_tokens = 0;
    agent->run_cached_tokens = 0;
    agent->run_turns = 0;
    agent->run_context_spilled_records = 0;
    agent->run_context_spilled_bytes = 0;
    /* The working set is run-local: pins never outlive the run that earned them. */
    read_tracks_free(agent);
    agent->run_ws_promotions = agent->run_ws_evictions = agent->run_ws_peak_tokens = 0;
    agent->run_ws_decider_calls = agent->run_ws_decider_vetoes = 0;
    agent->run_ws_decider_answers = 0;
    agent->run_repeat_asks = agent->run_repeat_flags = 0;
    agent->run_repeat_stubs = 0;
    agent->run_repeat_tokens_saved = 0;
    agent->run_read_delta_hits = 0;
    agent->run_read_delta_tokens_saved = 0;
    agent->ws_decider_last[0] = '\0';
    agent->ws_decider_last_conf = 0;
    agent->run_project_changed = false;
    agent->run_verification_required = false;
    run_log_reset(agent);
    bool runtime_issue_in_scope = reports_runtime_failure(user_input) ||
        (agent->runtime_issue && continues_runtime_failure(user_input));
    if (confirms_runtime_fixed(user_input)) {
        set_runtime_issue(agent, NULL);
    } else if (reports_runtime_failure(user_input)) {
        set_runtime_issue(agent, user_input);
    }
    free(agent->run_plan_id);
    agent->run_plan_id = NULL;
    /* Auto-planning happens before agent creation, so no plan tool call exists.
     * Match the request goal before binding to avoid adopting an old plan. */
    if (agent->config.include_active_plan && user_input)
        pin_run_plan(agent, user_input);

    /* Start profile-driven convergence tracking. */
    hola_convergence_run_t *conv = hola_convergence_run_start(
        &agent->config.convergence_policy, &agent->config, user_input);
    hola_convergence_adopt_mcp_window(conv, (const char *const *)agent->mcp_window);
    route_tools_for_turn(agent, conv, user_input);
    if (runtime_issue_in_scope)
        hola_convergence_require_runtime_verification(conv);

    /* A previous run may have been interrupted mid-batch; close its dangling
     * tool calls so the history is valid before anything else touches it. */
    complete_incomplete_tool_groups(agent);

    frame_detach(agent);
    bool tools_allowed = decide_turn_uses_tools(agent, user_input, runtime_issue_in_scope);
    /* The action trail persists across requests; the goal comes from this
     * run's user input so an earlier session task cannot displace it. */

    /* Append user message */
    char *skill_expanded = hola_skills_expand_mentions(agent->config.skills, user_input);
    hola_message_t *user_msg = hola_message_new(HOLA_ROLE_USER,
                                                skill_expanded ? skill_expanded : user_input);
    free(skill_expanded);
    for (size_t i = 0; i < image_count; i++)
        hola_message_add_image(user_msg, images[i].mime, images[i].data_b64);
    append_message(agent, user_msg);
    if (agent->session_db)
        hola_session_db_append_message(agent->session_db, agent->session_id, user_msg);

    /* Keep task history on disk instead of monotonically growing the wire prompt. */
    spill_cold_history(agent, user_input);

    /* Pre-flight compression remains a fallback when pinned/hot context itself is large. */
    if (should_compress(agent)) {
        compress_context(agent, (hola_agent_callbacks_t *)callbacks, userdata);
    }

    cJSON *tools = NULL;

    hola_retry_state_t rs;
    unsigned rate_limit_tries = 0, rate_limit_waited_s = 0;   /* 429 waits for this model call */
    hola_retry_state_init(&rs, 3, agent->config.max_compression_attempts,
                             agent->config.fallback_chain
                                 ? (hola_failover_node_t *)agent->config.fallback_chain
                                 : NULL);

    for (unsigned turn = 0;
         agent->config.max_turns == 0 || turn < agent->config.max_turns;
         turn++) {
        if (agent->interrupted) {
            result_text = strdup("Interrupted.");
            end_reason = "interrupted";
            goto done;
        }

        if (callbacks && callbacks->on_turn_start)
            callbacks->on_turn_start(turn, userdata);
        /* A callback may interrupt (e.g. a worker's token budget); don't
         * spend a provider call that curl will only abort. */
        if (agent->interrupted) {
            result_text = strdup("Interrupted.");
            end_reason = "interrupted";
            goto done;
        }

        /* Tool results and nudges from the previous turn may have expanded hot
         * history. A spill also drops consumed discovery/retrieval groups. */
        spill_cold_history(agent, user_input);

        /* Rebuild tool list each turn so dynamic filtering follows phase. */
        cJSON_Delete(tools);
        /* A retry or continuation after a conversational first attempt restores
         * the catalog, so a mistaken routing verdict cannot strand the task. */
        if (turn > 0 && !tools_allowed && agent->config.tools_enabled) {
            tools_allowed = true;
            agent->tool_routing_choice = "recovery";
        }
        tools = tools_allowed
            ? hola_convergence_build_tools(
                  conv,
                  agent->registry,
                  (const char **)agent->config.enabled_toolsets,
                  (const char **)agent->config.disabled_toolsets)
            : NULL;

        /* Decide how hard to think for this step before the request is sized,
         * so the metrics line records the verdict that was actually used. */
        if (agent->provider)
            agent->provider->reasoning_effort =
                decide_reasoning_effort(agent, user_input, turn);
        if (agent->provider) {
            agent->provider->prompt_cache_key =
                hola_env_bool("HOLA_PROMPT_CACHE_KEY", agent->config.prompt_cache_key)
                    ? prompt_cache_key_for(agent) : NULL;
            agent->provider->extra_body = agent->config.extra_body;
        }

        if (tools_allowed) prepend_context_meta_tools(agent, &tools);
        frame_attach(agent, user_input, tools);
        unsigned frame_reserve = agent->frame_msg
            ? hola_estimate_message_tokens(agent->frame_msg) : 0;
        frame_detach(agent);
        request_budget_adjustment_t adjustment = enforce_request_budget(
            agent, conv, &tools, callbacks, userdata, frame_reserve, user_input,
            tools_allowed);

        /* Context from older buggy builds may already contain an orphan tool
         * result. Repair those defensively, then refuse to send any still
         * incomplete tool protocol group to the provider. */
        drop_orphan_tool_results(agent);
        complete_incomplete_tool_groups(agent);
        if (!tool_protocol_history_valid(agent->messages)) {
            result_text = strdup(
                "Internal context error: an incomplete assistant/tool-call group "
                "remained after context processing. The request was not sent to "
                "the provider; restart/resume the session or retry the task.");
            end_reason = "error";
            goto done;
        }

        hola_response_t *resp = NULL;
        int rc;

        char trace_path[PATH_MAX] = {0};
        if (agent->config.trace_dir) {
            /* Numbered per agent, not per run: in the REPL every prompt is
             * a fresh hola_agent_run() and a per-run counter overwrote the
             * previous prompt's traces. */
            snprintf(trace_path, sizeof(trace_path), "%s/turn-%03u.txt",
                     agent->config.trace_dir, agent->trace_seq++);
        }
        /* Try with failover */
        do {
            frame_attach(agent, user_input, tools);
            unsigned message_tokens = hola_estimate_chain_tokens(agent->messages);
            unsigned schema_tokens = tool_schema_tokens(agent, tools);
            unsigned budget = request_token_budget(agent);
            append_context_metric(agent, turn, message_tokens, schema_tokens,
                                  tools ? (unsigned)cJSON_GetArraySize(tools) : 0,
                                  budget, adjustment.compacted, adjustment.trimmed);
            if (!request_fits_budget(agent, agent->messages, tools)) {
                unsigned long long needed = (unsigned long long)message_tokens + schema_tokens;
                /* What is left after reduction is the part that cannot shrink: the system prompt, the tool schemas and the task
                 * itself. Over the built-in default ceiling but inside the model's window, send it: failing the task over a ceiling
                 * nobody chose helps no one (the cost stays bounded by the window, and history is still reduced every turn). A
                 * ceiling the user or profile set explicitly stays a hard limit. */
                if (!request_budget_is_explicit(agent) && needed <= model_input_tokens(agent)) {
                    if (getenv("HOLA_VERBOSE"))
                        fprintf(stderr, "hola: request needs about %llu tokens, over the default %u-token ceiling; sending it "
                                        "(set request_token_budget in the profile to choose a limit)\n", needed, budget);
                } else {
                    char error[420];
                    unsigned hard = model_input_tokens(agent);
                    snprintf(error, sizeof(error),
                             "Request needs approximately %llu input tokens, exceeding "
                             "the %u-token prompt budget after context reduction. "
                             "The request was not sent. Reduce the system prompt, "
                             "task input, or enabled tool schemas%s.",
                             needed, budget,
                             needed > hard ? " (it also exceeds the model's context window)"
                                           : ", or raise request_token_budget in the profile (or HOLA_REQUEST_TOKEN_BUDGET)");
                    result_text = limit_stop_text(NULL, "the request was not sent because it exceeds the token budget; reduce the prompt or raise request_token_budget");
                    end_reason = "stopped";
                    result = HOLA_AGENT_RUN_STOPPED;
                    goto done;
                }
            }
            pace_model_call(agent, callbacks, userdata);
            hola_provider_set_trace_path(agent->provider,
                                         trace_path[0] ? trace_path : NULL);
            rc = hola_provider_chat_stream(
                agent->provider,
                agent->config.model,
                agent->messages,
                tools,
                agent->config.temperature,
                agent->config.max_tokens,
                &resp,
                callbacks ? callbacks->on_stream_delta : NULL,
                callbacks ? callbacks->on_reasoning_delta : NULL,
                userdata);
            hola_provider_set_trace_path(agent->provider, NULL);

            if (agent->interrupted) {
                result_text = strdup("Interrupted.");
                end_reason = "interrupted";
                hola_response_free(resp);
                goto done;
            }

            if (rc == 0) {
                rate_limit_tries = 0;
                rate_limit_waited_s = 0;
                break;
            }

            long status = hola_provider_last_http_status(agent->provider);
            const char *body = hola_provider_last_error(agent->provider);
            hola_error_category_t err = hola_classify_error(status, body,
                agent->provider->provider_name);
            hola_recovery_action_t action = hola_recommend_recovery(err);

            if (err == HOLA_ERR_IMAGES_UNSUPPORTED) {
                /* Retrying cannot help: the model does not take image input. */
                agent->images_refused = true;
                result_text = strdup(HOLA_AGENT_IMAGES_REFUSED_TEXT);
                end_reason = "error";
                goto done;
            }

            if ((status == 400 || status == 422) && (err == HOLA_ERR_UNKNOWN || err == HOLA_ERR_IMAGE_TOO_LARGE)) {
                /* The provider rejected the request itself (content filter, bad image, invalid parameter): the same request
                 * fails the same way, so stop here and say why instead of retrying. */
                result_text = provider_error_text(body);
                end_reason = "error";
                goto done;
            }

            if (action == HOLA_RECOVER_COMPRESS) {
                frame_detach(agent);
                if (compress_context(agent, (hola_agent_callbacks_t *)callbacks, userdata) == 0)
                    continue; /* retry after compression */
            }

            /* Rate limited (not out of quota: that classifies as billing and stops). The
             * limit is per minute, so the quick retries below would all land in the same
             * window: wait it out instead, up to the profile's max_wait_seconds. */
            if (err == HOLA_ERR_RATE_LIMIT) {
                unsigned cap = agent->config.rate_limit_max_wait_s ? agent->config.rate_limit_max_wait_s : 300;
                unsigned s = rate_limit_backoff_s(rate_limit_tries);
                if (rate_limit_tries < 20 && rate_limit_waited_s + s <= cap) {
                    rate_limit_tries++;
                    rate_limit_waited_s += s;
                    if (callbacks && callbacks->on_rate_wait) callbacks->on_rate_wait(s, true, userdata);
                    sleep_unless_interrupted(agent, s);
                    if (agent->interrupted) {
                        result_text = strdup("Interrupted.");
                        end_reason = "interrupted";
                        goto done;
                    }
                    continue;
                }
            }

            if (!hola_retry_state_advance(&rs, err)) {
                result_text = provider_error_text(body);
                end_reason = "error";
                goto done;
            }

            /* If failover activated, switch provider params */
            if (rs.current_failover) {
                free(agent->config.provider_name);
                free(agent->config.model);
                free(agent->config.base_url);
                free(agent->config.api_key);
                agent->config.provider_name = strdup(rs.current_failover->provider_name);
                agent->config.model = strdup(rs.current_failover->model);
                agent->config.base_url = strdup(rs.current_failover->base_url);
                agent->config.api_key = strdup(rs.current_failover->api_key);
                if (callbacks && callbacks->on_fallback)
                    callbacks->on_fallback(rs.current_failover->provider_name,
                                           rs.current_failover->model, userdata);
            }

            unsigned delay = hola_backoff_delay_ms(rs.attempt, 1000, 30000);
            usleep(delay * 1000);
            if (agent->interrupted) {
                result_text = strdup("Interrupted.");
                end_reason = "interrupted";
                goto done;
            }
        } while (1);
        frame_detach(agent);
        /* The per-step level applies to this call only; summaries and recovery
         * calls use the profile default. */
        if (agent->provider) {
            agent->provider->reasoning_effort = NULL;
            agent->provider->prompt_cache_key = NULL;
            agent->provider->extra_body = NULL;
        }

        agent->api_call_count++;
        if (callbacks && callbacks->on_api_call)
            callbacks->on_api_call(userdata);

        if (!resp) {
            if (callbacks && callbacks->on_empty_response)
                callbacks->on_empty_response(userdata);
            if (++empty_responses >= 3) {
                result_text = strdup("Provider returned no response three times in a row; "
                                     "ending the run.");
                end_reason = "error";
                goto done;
            }
            continue;
        }
        empty_responses = 0;

        /* Inline thinking is separated first: only what the model said (not
         * what it thought) is searched for tool calls. */
        split_inline_thinking(resp);

        /* Local models often emit tool calls inside response content (XML
         * blocks, plain JSON objects, Qwen native <function> tags, etc.)
         * instead of the OpenAI tool_calls response field.  The profile's
         * tool_call_parser field selects the right extractor. */
        extract_content_tool_calls(resp, agent->config.tool_call_parser);

        /* If tools are disabled, ignore any tool calls the model produced.
         * This prevents persona modes like --suggest/--explain from running
         * tools when they are supposed to be fast and tool-free. */
        if (!agent->config.tools_enabled && resp->tools) {
            hola_tool_call_free(resp->tools);
            resp->tools = NULL;
        }

        /* Persist the call even if the provider reports zero usage. */
        if (agent->session_db) {
            hola_session_db_record_api_call(agent->session_db, agent->session_id,
                                            resp->prompt_tokens,
                                            resp->completion_tokens, 0,
                                            resp->cached_prompt_tokens);
        }
        /* Accumulate token usage into /budget.json */
        budget_json_update(agent, resp->prompt_tokens, resp->completion_tokens,
                           resp->cached_prompt_tokens);
        record_run_usage(agent, resp);
        agent->run_turns++;

        /* Append assistant message */
        hola_message_t *asst = hola_message_new(HOLA_ROLE_ASSISTANT,
                                                    resp->content ? resp->content : "");
        asst->finish_reason = resp->finish_reason ? strdup(resp->finish_reason) : strdup("stop");
        asst->reasoning = resp->reasoning ? strdup(resp->reasoning) : NULL;
        /* Copy tool calls into message for history */
        if (resp->tools) {
            hola_tool_call_t *tail = NULL;
            for (hola_tool_call_t *tc = resp->tools; tc; tc = tc->next) {
                hola_tool_call_t *cpy = hola_tool_call_new(tc->id, tc->name, tc->arguments);
                if (!asst->tool_calls) asst->tool_calls = cpy;
                if (tail) tail->next = cpy;
                tail = cpy;
            }
        }
        append_message(agent, asst);
        if (agent->session_db)
            hola_session_db_append_message(agent->session_db, agent->session_id, asst);

        if (resp->content && *resp->content) {
            free(last_text);
            last_text = strdup(resp->content);
        }

        /* Optional final-response sentinel (used by some local models): the
         * reply is final, as with any reply without tool calls. */
        if (agent->config.final_response_sentinel && resp->content &&
            strstr(resp->content, agent->config.final_response_sentinel)) {
            bool has_tools = resp->tools != NULL;
            if (!has_tools || agent->config.final_response_sentinel_preempts_tools) {
                result_text = strdup(resp->content);
                result = 0;
                end_reason = "completed";
                hola_response_free(resp);
                goto done;
            }
        }

        /* If the response was truncated (finish_reason == "length"), the
         * model ran out of output tokens before finishing - ask it to
         * continue rather than trusting whatever partial output it managed
         * to produce. This used to be checked only when resp->tools was
         * NULL, but a large tool call (e.g. a multi-level grid order) can
         * itself be what gets cut off mid-generation: the tool *name* had
         * already streamed before the limit hit, so resp->tools is non-NULL
         * and looks like a normal call, but its JSON arguments were
         * truncated - the streamed argument text force-parsed into an
         * empty/partial object instead of failing outright. Dispatching
         * that ran a real order with no grid levels attached, since the
         * validator only checks for missing required keys, not for "this
         * looks suspiciously empty because the model got cut off." Checked
         * before dispatch regardless of whether tools are present, so a
         * truncated tool call is discarded and retried rather than run with
         * whatever fragment of it survived. Reproduced live: a $50 ONDO
         * position was opened, then its grid-order call truncated into
         * new_batch_orders({}) - the position sat unhedged while the model
         * just kept narrating the same "now place the grid" intent instead
         * of getting the "you were cut off, retry" signal. */
        if (asst->finish_reason &&
            strcmp(asst->finish_reason, "length") == 0 &&
            length_continues < max_length_continues) {
            length_continues++;
            /* asst (with any tool_calls it has) is already in the
             * conversation history by this point - every provider expects
             * each tool_calls entry to be answered by a matching tool-role
             * message with the same id, or the next request is rejected
             * outright. Skipping dispatch here must not skip that; give
             * each one an explicit "not run, truncated" result instead of
             * leaving it dangling. */
            for (hola_tool_call_t *tc = asst->tool_calls; tc; tc = tc->next) {
                hola_message_t *skipped = hola_message_tool_result(tc->id, tc->name,
                    "Not run: the response containing this call was cut off "
                    "by the output token limit before it finished, so its "
                    "arguments may be incomplete or malformed.");
                append_message(agent, skipped);
                if (agent->session_db)
                    hola_session_db_append_message(agent->session_db, agent->session_id, skipped);
            }
            const char *continue_text = resp->tools
                ? "Your previous response was cut off by the output token "
                  "limit before it finished - any tool call in it may be "
                  "incomplete or malformed and was NOT run. Call the tool "
                  "again from scratch with the complete, correct arguments. "
                  "If the call is large (e.g. many items in one array), "
                  "consider splitting it into smaller calls that fit within "
                  "the token limit."
                : "Your previous response was cut off because you reached "
                  "the output token limit. Please continue from where you "
                  "left off. Do not repeat what you already said; just "
                  "complete the response. If you were about to make a tool "
                  "call, make it now.";
            hola_message_t *cont = hola_message_new(HOLA_ROLE_USER, continue_text);
            append_control_nudge(agent, cont);
            hola_response_free(resp);
            continue;
        }

        /* No tool calls: the reply is the answer and ends the run as completed.
         * Two exceptions, neither a completion gate:
         *  - an empty reply is asked once more for its answer, and a run that
         *    keeps returning nothing stops at the loop's nudge budget;
         *  - a reply that only announces a step, before any side effect
         *    succeeded, is nudged once to act (decided by the local decider). */
        if (!resp->tools) {
            /* Interactive turn that ends by asking the user something: a
             * clarifying question is the answer. */
            if (agent->allow_questions && resp->content &&
                hola_response_asks_user(resp->content)) {
                agent->run_asked_user = true;
                result_text = strdup(resp->content);
                result = 0;
                end_reason = "completed";
                hola_response_free(resp);
                goto done;
            }
            bool has_text = resp->content && !is_whitespace_only(resp->content);
            if (!has_text && agent->config.tools_enabled && !agent->config.plan_mode &&
                agent->config.convergence_policy.mode != HOLA_CONVERGENCE_OFF) {
                /* Never a "use tools" nudge: the wording only asks for the answer. */
                char *warn_text = hola_convergence_after_response(conv, resp);
                if (warn_text) {
                    hola_message_t *warn = hola_message_new(HOLA_ROLE_USER, warn_text);
                    append_control_nudge(agent, warn);
                    free(warn_text);
                    hola_response_free(resp);
                    continue;
                }
                result_text = limit_stop_text(last_text,
                    "the model returned empty replies after being asked for its answer");
                result = HOLA_AGENT_RUN_STOPPED;
                end_reason = "stopped";
                hola_response_free(resp);
                goto done;
            }
            if (has_text && agent->config.tools_enabled && !agent->config.plan_mode &&
                agent->config.convergence_policy.mode != HOLA_CONVERGENCE_OFF &&
                promise_nudges == 0 && !agent->run_side_effect &&
                reply_is_promise_to_act(resp->content)) {
                promise_nudges++;
                append_control_nudge(agent, hola_message_new(HOLA_ROLE_USER,
                    "You described the next step but did not take it. Call the tool "
                    "now, or give the final answer if the task is already done."));
                hola_response_free(resp);
                continue;
            }
            result_text = strdup(resp->content ? resp->content : "");
            result = 0;
            end_reason = "completed";
            hola_response_free(resp);
            goto done;
        }

        /* Tool-call loop */
        char *fatal_invalid = NULL;
        for (hola_tool_call_t *tc = resp->tools; tc; tc = tc->next) {
            if (agent->interrupted) break;

            if (callbacks && callbacks->on_tool_start) {
                char *args = cJSON_PrintUnformatted(tc->arguments);
                callbacks->on_tool_start(tc->name, args ? args : "{}", userdata);
                free(args);
            }

            /* Deferred tool search is synthetic. Hidden tools cannot be
             * dispatched until tool_search has loaded their schemas. */
            bool internal_tool_search =
                hola_convergence_tool_search_enabled(conv) &&
                strcmp(tc->name, "tool_search") == 0;
            bool internal_context_tool = context_search_runtime_enabled(agent) &&
                (strcmp(tc->name, "context_search") == 0 ||
                 strcmp(tc->name, "context_get") == 0);
            const hola_tool_entry_t *entry = NULL;
            hola_tool_result_t *result = NULL;
            char *err = NULL;
            bool dispatched = false;

            if (internal_context_tool) {
                result = dispatch_context_meta_tool(agent, tc->name, tc->arguments);
                dispatched = true;
                if (agent->session_db)
                    hola_session_db_record_tool_call(agent->session_db,
                                                    agent->session_id);
            } else if (internal_tool_search) {
                char *search_result = hola_convergence_tool_search(
                    conv, agent->registry,
                    (const char **)agent->config.enabled_toolsets,
                    (const char **)agent->config.disabled_toolsets,
                    tc->arguments);
                result = hola_tool_result_new_success(
                    search_result ? search_result : "Tool search completed.");
                free(search_result);
                dispatched = true;
                if (agent->session_db)
                    hola_session_db_record_tool_call(agent->session_db,
                                                    agent->session_id);
            } else {
                /* Exact deferred calls self-recover. The model already named a real
                 * tool and supplied arguments, so lease that exact schema and run it
                 * now instead of wasting another provider turn on tool_search. Fuzzy
                 * matches still require discovery to avoid executing the wrong hidden
                 * tool after a typo. */
                const hola_tool_entry_t *exact_entry =
                    hola_tool_registry_lookup(agent->registry, tc->name);
                if (!exact_entry && hola_convergence_tool_search_enabled(conv) &&
                    strncmp(tc->name, "mcp_", 4) == 0) {
                    /* A misspelled MCP name must not fuzzy-match another server tool:
                     * suggest the closest real names and dispatch nothing. */
                    char *suggest = hola_convergence_tool_suggest(
                        conv, agent->registry,
                        (const char **)agent->config.enabled_toolsets,
                        (const char **)agent->config.disabled_toolsets,
                        tc->name, 3);
                    char buf[512];
                    if (suggest)
                        snprintf(buf, sizeof(buf),
                                 "Unknown tool '%s'. Did you mean: %s? "
                                 "Call tool_search to load a tool, then call it by its exact name.",
                                 tc->name, suggest);
                    else
                        snprintf(buf, sizeof(buf),
                                 "No tool by that name. Call tool_search with capability keywords.");
                    free(suggest);
                    result = hola_tool_result_new_error(buf, 0);
                    entry = NULL;
                } else {
                    entry = exact_entry ? exact_entry : find_tool_fuzzy(agent->registry, tc->name);
                }
                if (entry && !hola_toolset_allowed(entry->toolset,
                        (const char **)agent->config.enabled_toolsets,
                        (const char **)agent->config.disabled_toolsets)) {
                    char buf[512];
                    if (entry->toolset && strncmp(entry->toolset, "mcp:", 4) == 0)
                        snprintf(buf, sizeof(buf),
                                 "Tool '%s' is switched off in this session. "
                                 "The user can turn it on with /mcp on %s.",
                                 entry->name, entry->toolset + 4);
                    else
                        snprintf(buf, sizeof(buf),
                                 "Tool '%s' is switched off in this session.", entry->name);
                    result = hola_tool_result_new_error(buf, 0);
                    entry = NULL;
                }
                if (entry && !hola_convergence_tool_is_loaded(conv, entry->name)) {
                    bool recovered = exact_entry &&
                        hola_convergence_tool_load_exact(conv, entry->name);
                    if (!recovered) {
                        char buf[512];
                        snprintf(buf, sizeof(buf),
                                 "Tool '%s' exists but its schema is deferred and not loaded. "
                                 "Call tool_search with capability keywords, then call the loaded tool.",
                                 entry->name);
                        result = hola_tool_result_new_error(buf, 0);
                        entry = NULL;
                    }
                }
                if (entry) {
                    char *validation_err = hola_tool_registry_validate_args(
                        agent->registry, entry->name, tc->arguments);
                    if (validation_err) {
                        /* The error tool result below is the model's feedback for
                         * this call; the call only counts toward the repair budget. */
                        free(hola_convergence_decide_nudge(conv, validation_err));
                        result = hola_tool_result_new_error(validation_err, 0);
                        free(validation_err);
                    } else {
                        result = hola_tool_registry_dispatch(agent->registry,
                                                            entry->name,
                                                            tc->arguments,
                                                            NULL, agent, &err);
                        dispatched = true;
                        if (agent->session_db)
                            hola_session_db_record_tool_call(agent->session_db,
                                                            agent->session_id);
                    }
                }
            }
            if (!result) {
                char buf[512];
                const char *suggestion = suggest_tool_name(agent->registry, tc->name);
                if (suggestion) {
                    snprintf(buf, sizeof(buf),
                             "Tool call invalid: '%s' is not a known tool. "
                             "Did you mean '%s'? Use the exact tool name from the tool list.",
                             tc->name, suggestion);
                } else {
                    snprintf(buf, sizeof(buf),
                             "Tool call invalid: '%s' is not a known tool. "
                             "Check the tool list and use an exact tool name with the required schema.",
                             tc->name);
                }
                result = hola_tool_result_new_error(buf, 0);
            }
            free(err);

            /* Retry escalation for repeated invalid tool calls */
            if (is_invalid_tool_result(result ? result->content : NULL)) {
                invalid_total++;
                if (invalid_total >= max_invalid_total && !fatal_invalid) {
                    char buf[256];
                    snprintf(buf, sizeof(buf),
                             "%u invalid tool calls in this run; the model is not "
                             "calling tools by their exact names with the required "
                             "parameters", invalid_total);
                    fatal_invalid = strdup(buf);
                }
                if (last_invalid_tool && strcmp(last_invalid_tool, tc->name) == 0) {
                    invalid_count++;
                } else {
                    free(last_invalid_tool);
                    last_invalid_tool = strdup(tc->name);
                    invalid_count = 1;
                }
                if (invalid_count >= 2 && result && result->content) {
                    size_t len = strlen(result->content);
                    const char *hint =
                        "\n\nHint: this is your repeated attempt. "
                        "Read the tool schema, include every required parameter, and try again. "
                        "If the call keeps failing, use a different tool.";
                    char *augmented = realloc(result->content, len + strlen(hint) + 1);
                    if (augmented) {
                        result->content = augmented;
                        strcat(result->content, hint);
                    }
                }
                if (invalid_count >= max_repeated_invalid && !fatal_invalid) {
                    char buf[512];
                    snprintf(buf, sizeof(buf),
                             "repeated invalid tool call '%s' after %d attempts; "
                             "the model is not providing the required schema parameters",
                             tc->name, invalid_count);
                    fatal_invalid = strdup(buf);
                }
            } else {
                free(last_invalid_tool);
                last_invalid_tool = NULL;
                invalid_count = 0;
            }

            /* Internal retrieval tools have no registry entry. Feed them through
             * the same read-side repeat accounting as a read tool, so a repeated
             * tool_search or context_get is seen by the loop guard. */
            if (dispatched && !entry && result &&
                result->status == HOLA_TOOL_STATUS_SUCCESS) {
                hola_tool_entry_t internal = {0};
                internal.name = tc->name;
                internal.metadata.effect = HOLA_TOOL_EFFECT_READ;
                hola_convergence_after_tool(conv, &internal, result, tc->arguments);
            }

            if (dispatched && entry && result &&
                result->status == HOLA_TOOL_STATUS_SUCCESS) {
                hola_convergence_after_tool(conv, entry, result, tc->arguments);
                if (agent->runtime_issue &&
                    hola_convergence_run_runtime_verified(conv))
                    set_runtime_issue(agent, NULL);
                if (entry->metadata.counts_as_progress &&
                    (entry->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
                     entry->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE)) {
                    /* A real edit makes repeated verification useful again. */
                    for (unsigned i = 0; i < SHELL_REPEAT_WINDOW; i++) {
                        free(recent_shell_calls[i]);
                        recent_shell_calls[i] = NULL;
                    }
                    next_shell_call = 0;
                    shell_stagnation_count = 0;
                    fuzzy_repeat_streak = 0;
                    evidence_wait_total_s = 0;
                    free(last_call_key);
                    last_call_key = NULL;
                    repeat_call_count = 0;
                    for (unsigned i = 0; i < ERROR_OUTCOME_WINDOW; i++) {
                        free(recent_error_outcomes[i]);
                        recent_error_outcomes[i] = NULL;
                    }
                    next_error_outcome = 0;
                }
            }

            /* Loop detection for two otherwise-invisible classes:
             *
             * 1. SHELL_EXEC: convergence cannot reliably infer whether an opaque
             *    command is a read or write. The old guard counted matching
             *    command+result pairs anywhere in the last eight shell calls and
             *    only reset after a file edit. That was too aggressive: a normal
             *    investigation could run A, discover B/C, then revisit A and be
             *    killed because two older A results were still in the window.
             *
             *    Instead, the rolling window now answers only one question: did
             *    this call produce *new evidence*? New command/result evidence
             *    resets the stagnation streak. Previously-seen evidence increments
             *    it. A/B/A/B/A still converges to a stop, while A/A/C/A/A does not
             *    because C supplied new information in between.
             *
             * 2. Dispatched tool errors outside the "Tool call invalid" family:
             *    these still use strict consecutive identical-call tracking. */
            bool call_is_error = result &&
                (result->status != HOLA_TOOL_STATUS_SUCCESS ||
                 looks_like_wrapped_tool_error(result->content));
            bool shell_call = entry &&
                entry->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC;
            if (call_is_error && !shell_call &&
                !is_invalid_tool_result(result->content)) {
                char *outcome = tool_error_outcome_key(tc, result);
                if (outcome) {
                    unsigned earlier = 0;
                    for (unsigned i = 0; i < ERROR_OUTCOME_WINDOW; i++)
                        if (recent_error_outcomes[i] &&
                            strcmp(recent_error_outcomes[i], outcome) == 0)
                            earlier++;
                    free(recent_error_outcomes[next_error_outcome]);
                    recent_error_outcomes[next_error_outcome] = outcome;
                    next_error_outcome = (next_error_outcome + 1) % ERROR_OUTCOME_WINDOW;
                    /* Leave an uninterrupted identical-call streak to the
                     * existing guard, which gives its more precise error. */
                    char *exact_key = evidence_call_key(tc, false);
                    bool identical_streak = exact_key && last_call_key &&
                        strcmp(exact_key, last_call_key) == 0 &&
                        repeat_call_count >= max_repeated_identical_call - 1;
                    free(exact_key);
                    if (earlier >= 2 && !identical_streak && !fatal_invalid) {
                        char buf[512];
                        snprintf(buf, sizeof(buf),
                                 "tool '%s' returned the same error three times for "
                                 "the same target, despite retries with different "
                                 "arguments or intervening calls",
                                 tc->name);
                        fatal_invalid = strdup(buf);
                    }
                }
            }
            /* Every successful call that changed nothing is judged by evidence:
             * the same call returning the same result is no new information,
             * whatever the tool (shell, MCP lookups and status polls, unknown
             * tools). Declared read tools and internal retrievals keep their own
             * convergence guard (re-reads are handled by read deltas); writes
             * reset the window above. */
            bool write_call = entry && entry->metadata.counts_as_progress &&
                (entry->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
                 entry->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE);
            bool evidence_call = !call_is_error && !write_call && entry &&
                entry->metadata.effect != HOLA_TOOL_EFFECT_READ;
            /* Results that can change over time (shell, external or unknown
             * tools) are worth waiting on; a local read cannot change by waiting. */
            bool waitable_call = entry &&
                (entry->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC ||
                 entry->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE ||
                 entry->metadata.effect == HOLA_TOOL_EFFECT_SUCCESS_NO_CHANGE ||
                 entry->metadata.effect == HOLA_TOOL_EFFECT_UNKNOWN);
            bool call_is_repeat_tracked = evidence_call || call_is_error;
            if (call_is_repeat_tracked &&
                !is_invalid_tool_result(result ? result->content : NULL)) {
                char *key = evidence_call_key(tc, shell_call);
                if (evidence_call && key) {
                    uint64_t fingerprint = shell_result_fingerprint(result);
                    bool seen_same_evidence = false;
                    for (unsigned i = 0; i < SHELL_REPEAT_WINDOW; i++) {
                        if (recent_shell_calls[i] &&
                            strcmp(recent_shell_calls[i], key) == 0 &&
                            recent_shell_results[i] == fingerprint) {
                            seen_same_evidence = true;
                            break;
                        }
                    }

                    if (seen_same_evidence) {
                        const hola_message_t *cur = hola_message_chain_tail(agent->messages);
                        while (cur && cur->role != HOLA_ROLE_ASSISTANT) cur = cur->prev;
                        /* Repeating a call that was spilled out of the prompt is
                         * context loss, not stagnation: leave the streak alone. */
                        if (evidence_key_visible(agent, key, cur)) {
                            shell_stagnation_count++;
                            if (waitable_call) {
                                /* Waiting on something (a job, a server): poll less
                                 * often instead of spending a model call per check. */
                                unsigned delay = evidence_backoff_seconds(shell_stagnation_count);
                                evidence_wait_total_s += delay;
                                sleep_unless_interrupted(agent, delay);
                            }
                        }
                        fuzzy_repeat_streak = 0;
                    } else {
                        shell_stagnation_count = 0;
                        evidence_wait_total_s = 0;
                        if (shell_call) {
                            /* Not an exact repeat: ask the local decider whether it is a
                             * paraphrase of a recent command (nudge only). */
                            double p = shell_repeat_judgment(agent, recent_shell_calls,
                                                             SHELL_REPEAT_WINDOW, next_shell_call, key);
                            if (p >= 0 && p >= repeat_nudge_threshold()) {
                                fuzzy_repeat_streak++;
                                agent->run_repeat_flags++;
                            } else if (p >= 0) {
                                fuzzy_repeat_streak = 0;
                            }
                        }
                    }

                    free(recent_shell_calls[next_shell_call]);
                    recent_shell_calls[next_shell_call] = strdup(key);
                    recent_shell_results[next_shell_call] = fingerprint;
                    next_shell_call = (next_shell_call + 1) % SHELL_REPEAT_WINDOW;

                    /* A shell call breaks any consecutive non-shell error run. */
                    free(last_call_key);
                    last_call_key = NULL;
                    repeat_call_count = 0;

                    if (shell_stagnation_count == max_repeated_identical_call - 1 &&
                        result && result->content) {
                        size_t len = strlen(result->content);
                        const char *hint =
                            "\n\nHint: this call returned the same result as before, so it added "
                            "no new information. Use the result you already have and move on. If "
                            "you are waiting on a job, hola now waits between identical checks; "
                            "do not call it in a tight loop. A different call or a changed result "
                            "resets this guard.";
                        char *augmented = realloc(result->content,
                                                  len + strlen(hint) + 1);
                        if (augmented) {
                            result->content = augmented;
                            strcat(result->content, hint);
                        }
                    }
                    if (fuzzy_repeat_streak >= 2 &&
                        (fuzzy_repeat_streak == 2 || fuzzy_repeat_streak % 3 == 0) &&
                        result && result->content) {
                        const char *hint =
                            "\n\nHint: this command looks like a repeat of one you already ran, "
                            "so its result is probably already in this conversation. Reuse that "
                            "evidence or take a different approach.";
                        char *augmented = realloc(result->content,
                                                  strlen(result->content) + strlen(hint) + 1);
                        if (augmented) {
                            result->content = augmented;
                            strcat(result->content, hint);
                        }
                    }
                    /* A waitable call (job status, server check) may legitimately
                     * repeat while the thing it watches is still running, so it stops
                     * on time waited, not on count. Anything else stops on count. */
                    bool waited_enough = !waitable_call ||
                        evidence_backoff_base() == 0 ||
                        evidence_wait_total_s >= evidence_max_wait_seconds();
                    if (shell_stagnation_count >= max_repeated_identical_call &&
                        waited_enough && !fatal_invalid) {
                        char buf[512];
                        if (waitable_call)
                            snprintf(buf, sizeof(buf),
                                     "'%s' returned the same result %d times over %u s of "
                                     "waiting; stopped polling",
                                     tc->name, shell_stagnation_count + 1, evidence_wait_total_s);
                        else
                            snprintf(buf, sizeof(buf),
                                     "'%s' returned the same result %d times with no new "
                                     "information",
                                     tc->name, shell_stagnation_count + 1);
                        fatal_invalid = strdup(buf);
                    }
                    free(key);
                } else {
                    if (key && last_call_key && strcmp(last_call_key, key) == 0)
                        repeat_call_count++;
                    else
                        repeat_call_count = 1;
                    free(last_call_key);
                    last_call_key = key;

                    if (repeat_call_count == max_repeated_identical_call - 1 &&
                        result && result->content) {
                        size_t len = strlen(result->content);
                        const char *hint =
                            "\n\nHint: you just repeated the same failing tool call with the "
                            "same arguments. Change the call or use a different tool before retrying.";
                        char *augmented = realloc(result->content,
                                                  len + strlen(hint) + 1);
                        if (augmented) {
                            result->content = augmented;
                            strcat(result->content, hint);
                        }
                    }
                    if (repeat_call_count >= max_repeated_identical_call &&
                        !fatal_invalid) {
                        char buf[512];
                        snprintf(buf, sizeof(buf),
                                 "repeated identical failing tool call '%s' %d times in a "
                                 "row with no new information",
                                 tc->name, repeat_call_count);
                        fatal_invalid = strdup(buf);
                    }
                }
            }

            record_run_effects(agent, entry, tc, result, call_is_error);

            if (callbacks && callbacks->on_tool_finish)
                callbacks->on_tool_finish(tc->name, result, userdata);

            if (context_search_runtime_enabled(agent) && result && result->content &&
                !internal_context_tool && !internal_tool_search) {
                char *ctx_id = hola_context_store_add(agent->context_store, "tool_result",
                                                      tc->name, agent->context_scope_id,
                                                      result->content);
                free(ctx_id);
            }

            /* Append compact hot-context evidence. Full oversized output is
             * retained under .hola/artifacts for explicit retrieval. */
            char *history_result = tool_result_for_history(agent, tc, result);
            char *call_key = evidence_call_key(tc, false);
            char *repeat_stub = call_key
                ? repeat_stub_for(agent, tc, call_key, call_is_error, history_result)
                : NULL;
            if (repeat_stub) {
                agent->run_repeat_stubs++;
                agent->run_repeat_tokens_saved += hola_estimate_tokens(history_result);
                free(history_result);
                history_result = repeat_stub;
            } else if (history_result) {
                unsigned read_saved = 0;
                char *read_delta = read_delta_for(agent, tc, history_result, call_is_error,
                                                  &read_saved);
                if (read_delta) {
                    agent->run_read_delta_hits++;
                    agent->run_read_delta_tokens_saved += read_saved;
                    free(history_result);
                    history_result = read_delta;
                }
            }
            if (call_key) {
                free(agent->repeat_last_key);
                agent->repeat_last_key = call_key;
                agent->repeat_last_stubbed = repeat_stub != NULL;
            }
            hola_message_t *tr = hola_message_tool_result(tc->id, tc->name,
                                                          history_result ? history_result : "");
            free(history_result);
            if (tr && call_is_error) {
                free(tr->finish_reason);
                tr->finish_reason = strdup("error");
            }
            append_message(agent, tr);
            if (agent->session_db)
                hola_session_db_append_message(agent->session_db, agent->session_id, tr);
            working_set_observe(agent, tc, result);
            frame_record_call(agent, tc, result, call_is_error,
                              entry && (entry->metadata.effect == HOLA_TOOL_EFFECT_PROJECT_WRITE ||
                                        entry->metadata.effect == HOLA_TOOL_EFFECT_EXTERNAL_WRITE),
                              entry && entry->metadata.effect == HOLA_TOOL_EFFECT_SHELL_EXEC);
            hola_tool_result_free(result);

            if (fatal_invalid) break;
        }

        /* Queued read_file images ride on the next provider turn: after the
         * tool results above, append a user message carrying them, then clear
         * the queue regardless so a failed append cannot resend them. */
        if (agent->pending_image_count > 0) {
            hola_message_t *im = hola_message_new(HOLA_ROLE_USER, NULL);
            bool im_ok = im != NULL;
            for (size_t i = 0; im_ok && i < agent->pending_image_count; i++)
                if (hola_message_add_image(im, agent->pending_images[i].mime,
                                           agent->pending_images[i].data_b64) != 0)
                    im_ok = false;
            pending_images_clear(agent);
            if (im_ok) {
                append_message(agent, im);
                if (agent->session_db)
                    hola_session_db_append_message(agent->session_db, agent->session_id, im);
            } else {
                hola_message_free(im);
            }
        }

        /* Sync agent-level run summary from convergence engine. */
        agent->run_made_progress = hola_convergence_run_made_progress(conv);
        agent->run_completed_action = hola_convergence_run_completed_action(conv);
        agent->run_project_changed = hola_convergence_run_project_changed(conv);
        agent->run_verification_required = hola_convergence_run_verification_required(conv);
        hola_convergence_set_plan_complete(conv, run_plan_all_done(agent));

        hola_response_free(resp);
        if (agent->interrupted) {
            /* Calls after the interrupt never ran: answer them so the history
             * stays valid, and end the run without a recovery nudge. */
            complete_incomplete_tool_groups(agent);
            free(fatal_invalid);
            result_text = strdup("Interrupted.");
            end_reason = "interrupted";
            goto done;
        }
        if (fatal_invalid) {
            /* A limit: the run stops and reports the reason. */
            result_text = limit_stop_text(last_text, fatal_invalid);
            free(fatal_invalid);
            result = HOLA_AGENT_RUN_STOPPED;
            end_reason = "stopped";
            goto done;
        }

        /* Check stop conditions before issuing another recovery nudge. This
         * guarantees that every configured nudge from the previous cycle was
         * actually seen by the model before Hola gives up. */
        const char *stop_reason = NULL;
        if (hola_convergence_should_stop(conv, &stop_reason)) {
            result_text = limit_stop_text(last_text, stop_reason);
            result = HOLA_AGENT_RUN_STOPPED;
            end_reason = "stopped";
            goto done;
        }

        /* Convergence nudge: repeated/non-novel reads, path drift, schema repair. */
        char *nudge_text = hola_convergence_decide_nudge(conv, NULL);
        if (nudge_text) {
            hola_message_t *nudge = hola_message_new(HOLA_ROLE_USER, nudge_text);
            append_control_nudge(agent, nudge);
            free(nudge_text);
        }

        /* Per-turn compression check */
        if (should_compress(agent)) {
            compress_context(agent, (hola_agent_callbacks_t *)callbacks, userdata);
        }
    }

    /* Turn limit reached: the run stops and reports it. */
    result_text = limit_stop_text(last_text, "the turn limit was reached before a final answer");
    result = HOLA_AGENT_RUN_STOPPED;
    end_reason = "stopped";
    goto done;

done:
    frame_detach(agent);
    run_seal_summary(agent);
    free(last_text);
    if (agent->run_plan_id && (!strcmp(end_reason, "interrupted") || !strcmp(end_reason, "error")))
        hola_task_plan_reset_active(agent->config.project_root, agent->run_plan_id);
    if (agent->runtime_issue) agent->run_verification_required = true;
    if (result_text) *out_result = result_text;
    agent_end_session(agent, end_reason);
    cJSON_Delete(tools);
    free(last_invalid_tool);
    free(last_call_key);
    for (unsigned i = 0; i < ERROR_OUTCOME_WINDOW; i++)
        free(recent_error_outcomes[i]);
    for (unsigned i = 0; i < SHELL_REPEAT_WINDOW; i++)
        free(recent_shell_calls[i]);
    char **mcp_window = hola_convergence_mcp_window(conv);
    if (mcp_window) {
        hola_str_array_free(agent->mcp_window);
        agent->mcp_window = mcp_window;
    }
    char **route_window = hola_convergence_route_window(conv);
    if (route_window) {
        hola_str_array_free(agent->route_window);
        agent->route_window = route_window;
    }
    hola_convergence_run_free(conv);
    return result;
}
