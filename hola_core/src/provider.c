/*
 * provider.c — Provider factory + OpenAI chat.completions implementation.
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
 * provider.c — Provider factory + OpenAI chat.completions implementation.
 */

#include "hola/provider.h"
#include "hola/provider_capabilities.h"
#include "hola/json_utils.h"
#include "hola/http_ca.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include "hola/http_transport.h"
#include <stdbool.h>

static void trace_http_request(const hola_provider_t *p, const char *url,
                              const char *body) {
    if (!p || !p->trace_path || !*p->trace_path || !body) return;
    char dir[1024];
    size_t n = strlen(p->trace_path);
    if (n < sizeof(dir)) {
        memcpy(dir, p->trace_path, n + 1);
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = '\0';
            for (char *q = dir + 1; *q; q++) {
                if (*q == '/') {
                    *q = '\0';
                    if (mkdir(dir, 0755) != 0 && errno != EEXIST) { *q = '/'; break; }
                    *q = '/';
                }
            }
            if (mkdir(dir, 0755) != 0 && errno != EEXIST) return;
        }
    }
    FILE *f = fopen(p->trace_path, "wb");
    if (!f) return;
    fprintf(f, "=== Outbound API Request ===\n\nURL: %s\nMethod: POST\n"
               "Content-Type: application/json\n\n=== Request Body ===\n\n",
            url ? url : "(unknown)");
    fputs(body, f);
    fputs("\n", f);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* Response buffer                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t size;
} resp_buf_t;

/* Wired to CURLOPT_XFERINFOFUNCTION so an in-flight request can be aborted
 * (Ctrl-C -> hola_agent_interrupt) instead of blocking until the provider
 * responds or the fixed timeout elapses. Returning non-zero here makes
 * curl_easy_perform() fail with CURLE_ABORTED_BY_CALLBACK. clientp is the
 * hola_provider_t::cancel_flag pointer, or NULL if not cancellable. */
static int curl_abort_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                         curl_off_t ultotal, curl_off_t ulnow) {
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    const volatile sig_atomic_t *cancel = (const volatile sig_atomic_t *)clientp;
    return (cancel && *cancel) ? 1 : 0;
}

/* Register the abort callback on `curl` when `p` has a cancel_flag set.
 * No-op (request runs uninterruptible, as before) when p->cancel_flag is
 * NULL - e.g. one-shot suggest/explain calls that have no agent to cancel
 * from. */
static void curl_set_cancellable(CURL *curl, const hola_provider_t *p) {
    if (!p || !p->cancel_flag) return;
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_abort_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, p->cancel_flag);
}

static size_t write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    resp_buf_t *buf = (resp_buf_t *)userp;
    char *ptr = realloc(buf->data, buf->size + realsize + 1);
    if (!ptr) return 0;
    buf->data = ptr;
    memcpy(&buf->data[buf->size], contents, realsize);
    buf->size += realsize;
    buf->data[buf->size] = '\0';
    return realsize;
}

/* ------------------------------------------------------------------ */
/* OpenAI provider                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    hola_provider_t base;
    char *error_str;
    long last_status;
    bool use_responses_api;  /* Use OpenAI Responses API (/responses) instead of chat.completions */
    char *account_id;         /* ChatGPT account ID for Codex backend (optional, sent as ChatGPT-Account-ID header) */
    bool cache_control;       /* Send explicit cache_control breakpoints in chat.completions */
    bool anthropic_no_temperature; /* The model rejected `temperature`; omit it from now on */
} openai_provider_t;

static void openai_destroy(hola_provider_t *p) {
    openai_provider_t *op = (openai_provider_t *)p;
    free(op->base.provider_name);
    free(op->base.model);
    free(op->base.base_url);
    free(op->base.api_key);
    free(op->error_str);
    free(op->account_id);
    free(op);
}

static long openai_last_http_status(const hola_provider_t *p) {
    return ((openai_provider_t *)p)->last_status;
}

static const char *openai_last_error(const hola_provider_t *p) {
    const char *e = ((openai_provider_t *)p)->error_str;
    return e ? e : "";
}

/* Best-effort live discovery of the real context window from the server
 * itself, instead of relying solely on the static model-name table in
 * provider_capabilities.c (which can't know about arbitrary local/custom
 * model names like a fine-tuned Ollama model). Ollama's native API lives
 * one path segment up from its OpenAI-compatible /v1 endpoint.
 *
 * Silently leaves *caps untouched (keeping whatever the static table/
 * default already computed) if the server isn't Ollama-shaped or doesn't
 * answer quickly - this must never slow down or break agent startup
 * against a real cloud provider (OpenAI, Anthropic, etc.) that has no such
 * endpoint. Short timeouts are deliberate for that reason. */
static unsigned ollama_discover_context_length(const char *root, const char *model) {
    char url[1024];
    snprintf(url, sizeof(url), "%s/api/show", root);

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "name", model);
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return 0;

    resp_buf_t buf = {0};
    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(body_str); return 0; }

    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 800L);
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    free(body_str);

    unsigned found = 0;
    if (rc == CURLE_OK && buf.data) {
        cJSON *root_json = cJSON_Parse(buf.data);
        if (root_json) {
            cJSON *model_info = cJSON_GetObjectItemCaseSensitive(root_json, "model_info");
            if (cJSON_IsObject(model_info)) {
                cJSON *field;
                cJSON_ArrayForEach(field, model_info) {
                    if (field->string && strstr(field->string, ".context_length") &&
                        cJSON_IsNumber(field)) {
                        found = (unsigned)field->valuedouble;
                        break;
                    }
                }
            }
            cJSON_Delete(root_json);
        }
    }
    free(buf.data);
    return found;
}

/* /api/show only reports model_info once the model has been loaded at
 * least once (a freshly-pulled, never-run model can come back empty).
 * /api/ps (currently-loaded models) always reports the real active
 * context_length for anything actually running - fall back to it. */
static unsigned ollama_discover_context_length_from_ps(const char *root, const char *model) {
    char url[1024];
    snprintf(url, sizeof(url), "%s/api/ps", root);

    resp_buf_t buf = {0};
    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) return 0;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 800L);
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);

    unsigned found = 0;
    if (rc == CURLE_OK && buf.data) {
        cJSON *root_json = cJSON_Parse(buf.data);
        if (root_json) {
            cJSON *models = cJSON_GetObjectItemCaseSensitive(root_json, "models");
            cJSON *m;
            cJSON_ArrayForEach(m, models) {
                cJSON *name = cJSON_GetObjectItemCaseSensitive(m, "model");
                cJSON *ctx = cJSON_GetObjectItemCaseSensitive(m, "context_length");
                if (cJSON_IsString(name) && name->valuestring && model &&
                    strcmp(name->valuestring, model) == 0 && cJSON_IsNumber(ctx)) {
                    found = (unsigned)ctx->valuedouble;
                    break;
                }
            }
            cJSON_Delete(root_json);
        }
    }
    free(buf.data);
    return found;
}

static void openai_capabilities(hola_provider_t *p, hola_provider_capabilities_t *caps) {
    if (!p->base_url || !p->model) return;

    char root[900];
    snprintf(root, sizeof(root), "%s", p->base_url);
    size_t len = strlen(root);
    if (len >= 3 && strcmp(root + len - 3, "/v1") == 0) root[len - 3] = '\0';

    unsigned discovered = ollama_discover_context_length(root, p->model);
    if (discovered == 0) discovered = ollama_discover_context_length_from_ps(root, p->model);
    if (discovered > 0) caps->context_length = discovered;
}

/* Wrap a string `content` into [{"type":"text","text":...}], adding
 * "cache_control":{"type":"ephemeral"} when `mark` is set. Only for providers
 * that require explicit prompt-cache breakpoints on their OpenAI-compatible
 * endpoint (e.g. Alibaba Model Studio); plain OpenAI caches automatically and
 * is left untouched. */
static void openai_wrap_cache_control(cJSON *obj, const char *content, bool mark) {
    cJSON *part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "type", "text");
    cJSON_AddStringToObject(part, "text", content);
    if (mark) {
        cJSON *cc = cJSON_CreateObject();
        cJSON_AddStringToObject(cc, "type", "ephemeral");
        cJSON_AddItemToObject(part, "cache_control", cc);
    }
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, part);
    cJSON_ReplaceItemInObject(obj, "content", arr);
}

/* User message with images: content becomes a part array, the text part
 * first (omitted when empty), then one image_url part per image as a data:
 * URL. The prompt-cache breakpoint, when due, goes on the last part. */
static void openai_user_image_content(cJSON *obj, const hola_message_t *m, bool cache) {
    cJSON *arr = cJSON_CreateArray();
    if (m->content && *m->content) {
        cJSON *text = cJSON_CreateObject();
        cJSON_AddStringToObject(text, "type", "text");
        cJSON_AddStringToObject(text, "text", m->content);
        cJSON_AddItemToArray(arr, text);
    }
    for (size_t i = 0; i < m->image_count; i++) {
        cJSON *part = cJSON_CreateObject();
        cJSON_AddStringToObject(part, "type", "image_url");
        cJSON *iu = cJSON_CreateObject();
        char *url = hola_image_data_url(&m->images[i]);
        cJSON_AddStringToObject(iu, "url", url ? url : "");
        free(url);
        cJSON_AddItemToObject(part, "image_url", iu);
        cJSON_AddItemToArray(arr, part);
    }
    int n = cJSON_GetArraySize(arr);
    if (cache && n > 0) {
        cJSON *cc = cJSON_CreateObject();
        cJSON_AddStringToObject(cc, "type", "ephemeral");
        cJSON_AddItemToObject(cJSON_GetArrayItem(arr, n - 1), "cache_control", cc);
    }
    cJSON_AddItemToObject(obj, "content", arr);
}

/* How hard the model should think for one request, resolved in one place for
 * every wire API: the agent's per-step override (adaptive reasoning) wins, then
 * the profile's reasoning_strength (HOLA_REASONING_STRENGTH). Chat Completions
 * sends it as `reasoning_effort`, the Responses API as `reasoning.effort`.
 * Returns a validated literal, or NULL when no level is set (nothing is sent). */
const char *hola_reasoning_level_valid(const char *v) {
    static const char *const levels[] =
        { "none", "minimal", "low", "medium", "high", "xhigh", "max", NULL };
    if (!v) return NULL;
    for (int i = 0; levels[i]; i++)
        if (!strcmp(v, levels[i])) return levels[i];
    return NULL;
}

static const char *request_reasoning_level(const char *override_level) {
    const char *lvl = hola_reasoning_level_valid(override_level);
    return lvl ? lvl : hola_reasoning_level_valid(getenv("HOLA_REASONING_STRENGTH"));
}

/* Prompt-cache routing key (opt-in, see AGENTS.md HOLA_PROMPT_CACHE_KEY).
 * OpenAI-compatible bodies only; the agent sets p->prompt_cache_key per step. */
/* Merges the profile's extra_body object into the request; its keys replace
 * any Hola set (a model's own sampling or thinking switches win). */
static void add_extra_body(cJSON *body, const hola_provider_t *p) {
    if (!p->extra_body || !*p->extra_body) return;
    cJSON *extra = cJSON_Parse(p->extra_body);
    if (cJSON_IsObject(extra)) {
        cJSON *item = extra->child;
        while (item) {
            cJSON *next = item->next;
            cJSON_DeleteItemFromObjectCaseSensitive(body, item->string);
            cJSON_AddItemToObject(body, item->string, cJSON_DetachItemViaPointer(extra, item));
            item = next;
        }
    }
    cJSON_Delete(extra);
}

static void add_prompt_cache_key(cJSON *body, const hola_provider_t *p) {
    if (p->prompt_cache_key && *p->prompt_cache_key) {
        cJSON_AddStringToObject(body, "prompt_cache_key", p->prompt_cache_key);
        /* OpenRouter routes a session to the provider holding its cache by
         * session_id (prompt_cache_key is only its fallback). Gemini there is
         * served by several Google endpoints, each with its own cache, so without
         * it calls scatter and miss. Other APIs may reject the unknown field. */
        if (p->base_url && strstr(p->base_url, "openrouter.ai"))
            cJSON_AddStringToObject(body, "session_id", p->prompt_cache_key);
    }
}

cJSON *hola_provider_build_chat_body(const char *model,
                                 const hola_message_t *messages,
                                 const cJSON *tools,
                                 float temperature,
                                 unsigned max_tokens,
                                 bool stream,
                                 bool cache_control,
                                 const char *reasoning_override) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", model);
    cJSON *msgs = cJSON_CreateArray();
    /* The conversation breakpoint goes on the last stable user/tool message, not
     * on a per-turn volatile tail (the state frame): a prefix that ends on a
     * message rewritten every turn is written to the cache and never read. */
    const hola_message_t *cache_at = NULL;
    for (const hola_message_t *m = messages; m; m = m->next)
        if ((m->role == HOLA_ROLE_USER || m->role == HOLA_ROLE_TOOL) && !m->volatile_tail)
            cache_at = m;
    for (const hola_message_t *m = messages; m; m = m->next) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "role", hola_role_str(m->role));
        if (m->role == HOLA_ROLE_TOOL) {
            cJSON_AddStringToObject(obj, "tool_call_id", m->tool_call_id ? m->tool_call_id : "");
            cJSON_AddStringToObject(obj, "name", m->name ? m->name : "");
        }
        if (m->role == HOLA_ROLE_USER && m->image_count > 0) {
            openai_user_image_content(obj, m, cache_control && m == cache_at);
        } else if (m->content) {
            cJSON_AddStringToObject(obj, "content", m->content);
            /* Breakpoints: the system prompt (stable prefix incl. tools) and the
             * last user/tool message (so the growing conversation is cached too).
             * Every user/tool/system message keeps the part-array form while
             * breakpoints are on: when the breakpoint moves to a newer message,
             * the old one loses only its marker, not its shape, so its bytes
             * stay the same apart from that key. */
            if (cache_control && m->role != HOLA_ROLE_ASSISTANT)
                openai_wrap_cache_control(obj, m->content,
                                          m->role == HOLA_ROLE_SYSTEM || m == cache_at);
        } else {
            cJSON_AddNullToObject(obj, "content");
        }
        if (m->tool_calls && m->role == HOLA_ROLE_ASSISTANT) {
            cJSON *tcs = cJSON_CreateArray();
            for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                cJSON *tc_obj = cJSON_CreateObject();
                cJSON_AddStringToObject(tc_obj, "id", tc->id);
                cJSON_AddStringToObject(tc_obj, "type", "function");
                cJSON *func = cJSON_CreateObject();
                cJSON_AddStringToObject(func, "name", tc->name);
                char *args = cJSON_PrintUnformatted(tc->arguments);
                cJSON_AddStringToObject(func, "arguments", args ? args : "{}");
                free(args);
                cJSON_AddItemToObject(tc_obj, "function", func);
                cJSON_AddItemToArray(tcs, tc_obj);
            }
            cJSON_AddItemToObject(obj, "tool_calls", tcs);
        }
        cJSON_AddItemToArray(msgs, obj);
    }
    cJSON_AddItemToObject(root, "messages", msgs);
    if (tools && cJSON_GetArraySize(tools) > 0) {
        cJSON_AddItemToObject(root, "tools", cJSON_Duplicate(tools, 1));
    }
    cJSON_AddNumberToObject(root, "temperature", temperature);
    if (max_tokens > 0) cJSON_AddNumberToObject(root, "max_tokens", max_tokens);
    const char *reasoning = request_reasoning_level(reasoning_override);
    if (reasoning)
        cJSON_AddStringToObject(root, "reasoning_effort", reasoning);
    if (stream) {
        cJSON_AddBoolToObject(root, "stream", true);
        /* Without this, streamed chat.completions responses carry no `usage`
         * object at all, so prompt/completion/cached token counts all read 0
         * and every downstream cache-hit metric is 0%. */
        cJSON *so = cJSON_CreateObject();
        cJSON_AddBoolToObject(so, "include_usage", true);
        cJSON_AddItemToObject(root, "stream_options", so);
    }
    return root;
}

/* Cached prompt tokens from a nested details object. *reported is true when the provider sent the field at all, so a
 * real 0 ("cache 0%") can be told apart from a provider that never reports caching. */
static unsigned usage_cached_tokens(const cJSON *usage, const char *details_key, bool *reported) {
    if (reported) *reported = false;
    if (!usage) return 0;
    const cJSON *details = cJSON_GetObjectItemCaseSensitive(usage, details_key);
    const cJSON *cached = details ? cJSON_GetObjectItemCaseSensitive(details, "cached_tokens") : NULL;
    if (!cJSON_IsNumber(cached)) return 0;
    if (reported) *reported = true;
    return (unsigned)cached->valuedouble;
}

/* Anthropic reports cache usage as flat fields on `usage`, not nested. */
static unsigned anthropic_cache_read_tokens(const cJSON *usage, bool *reported) {
    if (reported) *reported = false;
    if (!usage) return 0;
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(usage, "cache_read_input_tokens");
    if (!cJSON_IsNumber(r)) return 0;
    if (reported) *reported = true;
    return (unsigned)r->valuedouble;
}

/* Prompt-cache trace: the request was written to the trace file before the call, and the call's usage is appended
 * after the response arrived, so each turn-NNN.txt shows what the provider billed. `usage` is the provider's raw
 * usage object (NULL when it sent none). */
static void trace_usage(const char *trace_path, const cJSON *usage, const hola_response_t *resp) {
    if (!trace_path || !*trace_path || !resp) return;
    char *raw = usage ? cJSON_PrintUnformatted(usage) : NULL;
    FILE *f = fopen(trace_path, "ab");
    if (f) {
        fprintf(f, "\nUSAGE {\"prompt_tokens\":%u,\"cached_tokens\":%u,\"completion_tokens\":%u,\"usage\":%s}\n",
                resp->prompt_tokens, resp->cached_prompt_tokens, resp->completion_tokens, raw ? raw : "null");
        fclose(f);
    }
    free(raw);
}

static hola_response_t *parse_response(const cJSON *root) {
    hola_response_t *resp = hola_response_new();
    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    if (!choices || cJSON_GetArraySize(choices) == 0) {
        resp->finish_reason = strdup("error");
        return resp;
    }
    const cJSON *choice = cJSON_GetArrayItem(choices, 0);
    const cJSON *message = cJSON_GetObjectItemCaseSensitive(choice, "message");
    if (!message) message = cJSON_GetObjectItemCaseSensitive(choice, "delta");

    if (message) {
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(message, "content");
        if (cJSON_IsString(content)) resp->content = strdup(content->valuestring);
        const cJSON *reasoning = cJSON_GetObjectItemCaseSensitive(message, "reasoning_content");
        if (!cJSON_IsString(reasoning))
            reasoning = cJSON_GetObjectItemCaseSensitive(message, "reasoning");
        if (cJSON_IsString(reasoning)) resp->reasoning = strdup(reasoning->valuestring);

        const cJSON *tool_calls = cJSON_GetObjectItemCaseSensitive(message, "tool_calls");
        if (cJSON_IsArray(tool_calls)) {
            hola_tool_call_t *tail = NULL;
            cJSON *tc;
            cJSON_ArrayForEach(tc, tool_calls) {
                const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
                const cJSON *func = cJSON_GetObjectItemCaseSensitive(tc, "function");
                if (!func) continue;
                const cJSON *name = cJSON_GetObjectItemCaseSensitive(func, "name");
                const cJSON *args = cJSON_GetObjectItemCaseSensitive(func, "arguments");
                if (!name) continue;
                cJSON *parsed_args = NULL;
                if (cJSON_IsString(args)) {
                    parsed_args = cJSON_Parse(args->valuestring);
                    if (!parsed_args) {
                        char *repaired = hola_json_repair(args->valuestring);
                        if (repaired) {
                            parsed_args = cJSON_Parse(repaired);
                            free(repaired);
                        }
                    }
                } else if (cJSON_IsObject(args)) {
                    parsed_args = cJSON_Duplicate(args, 1);
                }
                if (!parsed_args) parsed_args = cJSON_CreateObject();
                hola_tool_call_t *node = hola_tool_call_new(
                    cJSON_IsString(id) ? id->valuestring : "call_0",
                    name->valuestring, parsed_args);
                cJSON_Delete(parsed_args);
                if (!resp->tools) resp->tools = node;
                if (tail) tail->next = node;
                tail = node;
            }
        }
    }
    const cJSON *finish = cJSON_GetObjectItemCaseSensitive(choice, "finish_reason");
    resp->finish_reason = strdup(cJSON_IsString(finish) ? finish->valuestring : "stop");

    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    if (usage) {
        const cJSON *pt = cJSON_GetObjectItemCaseSensitive(usage, "prompt_tokens");
        const cJSON *ct = cJSON_GetObjectItemCaseSensitive(usage, "completion_tokens");
        if (cJSON_IsNumber(pt)) resp->prompt_tokens = (unsigned)pt->valuedouble;
        if (cJSON_IsNumber(ct)) resp->completion_tokens = (unsigned)ct->valuedouble;
        resp->cached_prompt_tokens = usage_cached_tokens(usage, "prompt_tokens_details", &resp->cache_reported);
    }
    return resp;
}

static int openai_chat(hola_provider_t *p,
                       const char *model,
                       const hola_message_t *messages,
                       const cJSON *tools,
                       float temperature,
                       unsigned max_tokens,
                       hola_response_t **out_resp) {
    openai_provider_t *op = (openai_provider_t *)p;
    *out_resp = NULL;
    free(op->error_str);
    op->error_str = NULL;
    op->last_status = 0;

    cJSON *body = hola_provider_build_chat_body(model, messages, tools, temperature, max_tokens, false,
                                     ((const openai_provider_t *)p)->cache_control,
                                     p->reasoning_effort);
    add_prompt_cache_key(body, p);
    add_extra_body(body, p);
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return -1;

    char url[1024];
    snprintf(url, sizeof(url), "%s/chat/completions", p->base_url);

    resp_buf_t buf = {0};
    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(body_str); return -1; }

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (p->api_key && *p->api_key) {
        size_t auth_len = strlen("Authorization: Bearer ") + strlen(p->api_key) + 1;
        char *auth = malloc(auth_len);
        if (auth) {
            snprintf(auth, auth_len, "Authorization: Bearer %s", p->api_key);
            headers = curl_slist_append(headers, auth);
            free(auth);
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    trace_http_request(p, url, body_str);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);  /* reduced from 300s (5min) to avoid long perceived hangs */
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_set_cancellable(curl, p);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &op->last_status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(body_str);

    if (res != CURLE_OK) {
        op->error_str = strdup(curl_easy_strerror(res));
        free(buf.data);
        return -1;
    }
    if (op->last_status < 200 || op->last_status >= 300) {
        op->error_str = buf.data ? buf.data : strdup("HTTP error");
        return -1;
    }

    cJSON *json = cJSON_Parse(buf.data);
    free(buf.data);
    if (!json) { op->error_str = strdup("JSON parse error"); return -1; }

    const cJSON *err = cJSON_GetObjectItemCaseSensitive(json, "error");
    if (err) {
        const cJSON *emsg = cJSON_GetObjectItemCaseSensitive(err, "message");
        op->error_str = strdup(cJSON_IsString(emsg) ? emsg->valuestring : "API error");
        cJSON_Delete(json);
        return -1;
    }

    *out_resp = parse_response(json);
    trace_usage(p->trace_path, cJSON_GetObjectItemCaseSensitive(json, "usage"), *out_resp);
    cJSON_Delete(json);
    return (*out_resp) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Streaming                                                          */
/* ------------------------------------------------------------------ */

typedef struct stream_state stream_state_t;
struct stream_state {
    hola_response_t *resp;
    void (*on_delta)(const char*, void*);
    void (*on_reasoning)(const char*, void*);
    void *userdata;
    resp_buf_t buf;
    bool failed;
    /* Incremental SSE parsing: `flush` parses the complete events in `buf`
     * (with `acc` as its tool-call accumulator). Called from the curl write
     * callback so deltas reach the UI as they arrive, not after the transfer. */
    void (*flush)(stream_state_t *st, void *acc, bool final);
    void *acc;
    const char *trace_path;   /* usage line is appended here when the final usage arrives */
};

static char *str_append(char *dst, const char *src) {
    if (!src || !*src) return dst;
    size_t dl = dst ? strlen(dst) : 0;
    size_t sl = strlen(src);
    char *out = realloc(dst, dl + sl + 1);
    if (!out) return dst;
    memcpy(out + dl, src, sl + 1);
    return out;
}

typedef struct {
    char *id;
    char *name;
    char *arguments;
} acc_tool_call_t;

typedef struct {
    acc_tool_call_t *calls;
    size_t count;
    size_t cap;
} acc_tools_t;

static void acc_ensure(acc_tools_t *acc, size_t idx) {
    if (idx < acc->count) return;
    if (idx >= acc->cap) {
        size_t new_cap = acc->cap ? acc->cap * 2 : 4;
        while (new_cap <= idx) new_cap *= 2;
        acc->calls = realloc(acc->calls, new_cap * sizeof(acc_tool_call_t));
        memset(acc->calls + acc->count, 0, (new_cap - acc->count) * sizeof(acc_tool_call_t));
        acc->cap = new_cap;
    }
    acc->count = idx + 1;
}

static void acc_free(acc_tools_t *acc) {
    if (!acc) return;
    for (size_t i = 0; i < acc->count; i++) {
        free(acc->calls[i].id);
        free(acc->calls[i].name);
        free(acc->calls[i].arguments);
    }
    free(acc->calls);
}

static void process_event_data(stream_state_t *st, acc_tools_t *acc,
                               const char *data, size_t data_len) {
    const char *p = data;
    while (data_len > 0 && (*p == ' ' || *p == '\t')) { p++; data_len--; }
    if (data_len == 0) return;
    if (data_len == strlen("[DONE]") && memcmp(p, "[DONE]", 6) == 0) return;

    cJSON *delta = cJSON_Parse(p);
    if (!delta) { st->failed = true; return; }

    /* The final chunk (when stream_options.include_usage is set) carries a
     * top-level `usage` object and an empty `choices` array. Read it before
     * the choices check below bails out. */
    cJSON *susage = cJSON_GetObjectItemCaseSensitive(delta, "usage");
    if (cJSON_IsObject(susage)) {
        const cJSON *pt = cJSON_GetObjectItemCaseSensitive(susage, "prompt_tokens");
        const cJSON *ct = cJSON_GetObjectItemCaseSensitive(susage, "completion_tokens");
        if (cJSON_IsNumber(pt)) st->resp->prompt_tokens = (unsigned)pt->valuedouble;
        if (cJSON_IsNumber(ct)) st->resp->completion_tokens = (unsigned)ct->valuedouble;
        st->resp->cached_prompt_tokens =
            usage_cached_tokens(susage, "prompt_tokens_details", &st->resp->cache_reported);
        trace_usage(st->trace_path, susage, st->resp);
    }

    cJSON *choices = cJSON_GetObjectItemCaseSensitive(delta, "choices");
    if (!cJSON_IsArray(choices) || cJSON_GetArraySize(choices) == 0) {
        cJSON_Delete(delta);
        return;
    }
    cJSON *choice = cJSON_GetArrayItem(choices, 0);
    cJSON *d = cJSON_GetObjectItemCaseSensitive(choice, "delta");
    if (!cJSON_IsObject(d)) { cJSON_Delete(delta); return; }

    cJSON *content = cJSON_GetObjectItemCaseSensitive(d, "content");
    if (cJSON_IsString(content) && content->valuestring) {
        st->resp->content = str_append(st->resp->content, content->valuestring);
        if (st->on_delta) st->on_delta(content->valuestring, st->userdata);
    }

    cJSON *reasoning = cJSON_GetObjectItemCaseSensitive(d, "reasoning_content");
    if (!cJSON_IsString(reasoning))
        reasoning = cJSON_GetObjectItemCaseSensitive(d, "reasoning");
    if (cJSON_IsString(reasoning) && reasoning->valuestring) {
        st->resp->reasoning = str_append(st->resp->reasoning, reasoning->valuestring);
        if (st->on_reasoning) st->on_reasoning(reasoning->valuestring, st->userdata);
    }

    cJSON *tool_calls = cJSON_GetObjectItemCaseSensitive(d, "tool_calls");
    if (cJSON_IsArray(tool_calls)) {
        cJSON *tc;
        cJSON_ArrayForEach(tc, tool_calls) {
            cJSON *idx = cJSON_GetObjectItemCaseSensitive(tc, "index");
            if (!cJSON_IsNumber(idx)) continue;
            size_t i = (size_t)idx->valuedouble;
            acc_ensure(acc, i);
            cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
            if (cJSON_IsString(id) && id->valuestring)
                acc->calls[i].id = str_append(acc->calls[i].id, id->valuestring);
            /* In streaming, the "type" field only appears in the first delta
             * chunk.  Subsequent chunks that carry argument fragments omit it.
             * We must process the "function" object on every chunk where it
             * is present, not just when type == "function". */
            cJSON *type = cJSON_GetObjectItemCaseSensitive(tc, "type");
            bool is_function = true;
            if (cJSON_IsString(type))
                is_function = (strcmp(type->valuestring, "function") == 0);
            if (is_function) {
                cJSON *func = cJSON_GetObjectItemCaseSensitive(tc, "function");
                if (cJSON_IsObject(func)) {
                    cJSON *name = cJSON_GetObjectItemCaseSensitive(func, "name");
                    if (cJSON_IsString(name) && name->valuestring)
                        acc->calls[i].name = str_append(acc->calls[i].name, name->valuestring);
                    cJSON *args = cJSON_GetObjectItemCaseSensitive(func, "arguments");
                    if (cJSON_IsString(args) && args->valuestring)
                        acc->calls[i].arguments = str_append(acc->calls[i].arguments, args->valuestring);
                }
            }
        }
    }

    cJSON *finish = cJSON_GetObjectItemCaseSensitive(choice, "finish_reason");
    if (cJSON_IsString(finish) && finish->valuestring && !st->resp->finish_reason) {
        st->resp->finish_reason = strdup(finish->valuestring);
    }

    cJSON_Delete(delta);
}

/* Parse SSE stream data.  If `final` is true, any accumulated data event is
 * processed even without a terminating blank line. */
static void flush_events(stream_state_t *st, acc_tools_t *acc, bool final) {
    char *data = st->buf.data;
    if (!data) return;

    char *line = data;
    char *event_data = NULL;
    size_t event_len = 0, event_cap = 0;

    while (*line) {
        char *eol = line;
        while (*eol && *eol != '\n') eol++;
        bool has_cr = eol > line && eol[-1] == '\r';
        size_t line_len = (size_t)(eol - line) - (has_cr ? 1 : 0);

        if (line_len == 0) {
            /* blank line terminates an event */
            if (event_len > 0) {
                process_event_data(st, acc, event_data, event_len);
                event_len = 0;
            }
        } else if (line_len > 5 && strncmp(line, "data:", 5) == 0) {
            const char *p = line + 5;
            while (p < line + line_len && (*p == ' ' || *p == '\t')) p++;
            size_t part_len = (size_t)(line + line_len - p);
            if (event_len + part_len + 1 > event_cap) {
                size_t new_cap = event_cap ? event_cap * 2 : 256;
                while (new_cap <= event_len + part_len + 1) new_cap *= 2;
                char *tmp = realloc(event_data, new_cap);
                if (!tmp) break;
                event_data = tmp;
                event_cap = new_cap;
            }
            memcpy(event_data + event_len, p, part_len);
            event_len += part_len;
            event_data[event_len] = '\0';
        }
        /* other SSE fields (event:, id:, etc.) are ignored */

        if (*eol == '\0') {
            /* trailing partial line */
            size_t remain = (size_t)(eol - line);
            if (remain > 0) {
                memmove(data, line, remain + 1);
                st->buf.size = remain;
            } else {
                st->buf.size = 0;
                data[0] = '\0';
            }
            break;
        }
        line = eol + 1;
    }

    if (final && event_len > 0)
        process_event_data(st, acc, event_data, event_len);

    free(event_data);

    if (*line == '\0') {
        st->buf.size = 0;
        data[0] = '\0';
    }
}

static void flush_events_cb(stream_state_t *st, void *acc, bool final) {
    flush_events(st, (acc_tools_t *)acc, final);
}

/* Parse every complete SSE event received so far and keep the unfinished tail.
 * Only for real event streams: an error body (plain JSON) is left untouched so
 * the caller can still report it. */
static void stream_flush_complete_events(stream_state_t *st) {
    char *d = st->buf.data;
    size_t n = st->buf.size;
    if (!st->flush || !d) return;
    size_t b = 0;
    while (b < n && (d[b] == ' ' || d[b] == '\t' || d[b] == '\r' || d[b] == '\n')) b++;
    if (b == n) return;
    if (strncmp(d + b, "data:", 5) != 0 && strncmp(d + b, "event:", 6) != 0 &&
        d[b] != ':')
        return;

    size_t cut = 0;                       /* end of the last blank-line boundary */
    for (size_t i = 0; i + 1 < n; i++) {
        if (d[i] == '\n' && d[i + 1] == '\n') { cut = i + 2; i++; }
        else if (i + 3 < n && d[i] == '\r' && d[i + 1] == '\n' &&
                 d[i + 2] == '\r' && d[i + 3] == '\n') { cut = i + 4; i += 3; }
    }
    if (!cut) return;

    size_t rest = n - cut;
    char *tail = rest ? malloc(rest + 1) : NULL;
    if (rest && !tail) return;
    if (rest) { memcpy(tail, d + cut, rest); tail[rest] = '\0'; }
    d[cut] = '\0';
    st->buf.size = cut;
    st->flush(st, st->acc, true);          /* resets buf to empty */
    if (rest) {
        char *nd = realloc(st->buf.data, rest + 1);
        if (nd) {
            st->buf.data = nd;
            memcpy(nd, tail, rest + 1);
            st->buf.size = rest;
        }
        free(tail);
    }
}

static size_t stream_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    stream_state_t *st = (stream_state_t *)userp;
    size_t realsize = size * nmemb;
    char *ptr = realloc(st->buf.data, st->buf.size + realsize + 1);
    if (!ptr) return 0;
    st->buf.data = ptr;
    memcpy(&st->buf.data[st->buf.size], contents, realsize);
    st->buf.size += realsize;
    st->buf.data[st->buf.size] = '\0';
    stream_flush_complete_events(st);
    return realsize;
}

static int openai_chat_stream(hola_provider_t *p,
                              const char *model,
                              const hola_message_t *messages,
                              const cJSON *tools,
                              float temperature,
                              unsigned max_tokens,
                              hola_response_t **out_resp,
                              void (*on_delta)(const char*, void*),
                              void (*on_reasoning)(const char*, void*),
                              void *userdata) {
    openai_provider_t *op = (openai_provider_t *)p;
    *out_resp = NULL;
    free(op->error_str);
    op->error_str = NULL;
    op->last_status = 0;

    cJSON *body = hola_provider_build_chat_body(model, messages, tools, temperature, max_tokens, true,
                                     ((const openai_provider_t *)p)->cache_control,
                                     p->reasoning_effort);
    add_prompt_cache_key(body, p);
    add_extra_body(body, p);
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return -1;

    char url[1024];
    snprintf(url, sizeof(url), "%s/chat/completions", p->base_url);

    stream_state_t st = {0};
    st.resp = hola_response_new();
    st.trace_path = p->trace_path;
    st.on_delta = on_delta;
    st.on_reasoning = on_reasoning;
    st.userdata = userdata;
    acc_tools_t acc = {0};
    st.flush = flush_events_cb;
    st.acc = &acc;

    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(body_str); hola_response_free(st.resp); return -1; }

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (p->api_key && *p->api_key) {
        size_t auth_len = strlen("Authorization: Bearer ") + strlen(p->api_key) + 1;
        char *auth = malloc(auth_len);
        if (auth) {
            snprintf(auth, auth_len, "Authorization: Bearer %s", p->api_key);
            headers = curl_slist_append(headers, auth);
            free(auth);
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    trace_http_request(p, url, body_str);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L); /* use low-speed timeout for streams */
    unsigned read_timeout = p->stream_read_timeout > 0 ? p->stream_read_timeout : 300;
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, (long)read_timeout);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_set_cancellable(curl, p);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &op->last_status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(body_str);

    if (res == CURLE_OK && op->last_status >= 200 && op->last_status < 300 && !st.failed) {
        /* Flush any remaining event */
        flush_events(&st, &acc, true);
        /* Convert accumulated tool calls */
        hola_tool_call_t *tail = NULL;
        for (size_t i = 0; i < acc.count; i++) {
            if (!acc.calls[i].name) continue;
            cJSON *parsed_args = cJSON_CreateObject();
            if (acc.calls[i].arguments && *acc.calls[i].arguments) {
                cJSON *tmp = cJSON_Parse(acc.calls[i].arguments);
                if (!tmp) {
                    char *repaired = hola_json_repair(acc.calls[i].arguments);
                    if (repaired) {
                        tmp = cJSON_Parse(repaired);
                        free(repaired);
                    }
                }
                if (tmp) { cJSON_Delete(parsed_args); parsed_args = tmp; }
            }
            hola_tool_call_t *node = hola_tool_call_new(
                acc.calls[i].id && *acc.calls[i].id ? acc.calls[i].id : "call_0",
                acc.calls[i].name, parsed_args);
            cJSON_Delete(parsed_args);
            if (!st.resp->tools) st.resp->tools = node;
            if (tail) tail->next = node;
            tail = node;
        }
        if (!st.resp->finish_reason) st.resp->finish_reason = strdup("stop");
        *out_resp = st.resp;
        acc_free(&acc);
        free(st.buf.data);
        return 0;
    }

    /* Do not silently replay a failed streaming request as non-streaming.
     * A local model can spend longer than the read watchdog in prompt
     * evaluation without emitting a byte. Replaying here leaves the first
     * inference running upstream and multiplies queued work. Let the agent's
     * retry policy handle the reported transport/provider error once. */
    hola_response_free(st.resp);
    acc_free(&acc);
    if (res != CURLE_OK) {
        free(st.buf.data);
        op->error_str = strdup(curl_easy_strerror(res));
    } else if (op->last_status < 200 || op->last_status >= 300) {
        /* st.buf.data contains the HTTP error body */
        op->error_str = st.buf.data ? st.buf.data : strdup("HTTP error");
        st.buf.data = NULL;
    } else {
        free(st.buf.data);
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Responses API (OpenAI /responses endpoint)                         */
/* ------------------------------------------------------------------ */

static bool later_tool_output_exists(const hola_message_t *messages,
                                     const char *tool_call_id) {
    if (!tool_call_id || !*tool_call_id) return false;
    for (const hola_message_t *m = messages; m; m = m->next) {
        if (m->role == HOLA_ROLE_TOOL &&
            m->tool_call_id &&
            strcmp(m->tool_call_id, tool_call_id) == 0) {
            return true;
        }
    }
    return false;
}

/* Tiny growable set of call_ids, used below to remember which
 * function_call items actually got emitted so a later function_call_output
 * for the same call_id only gets emitted if its call is really there. */
typedef struct { char **ids; size_t count, cap; } call_id_set_t;

static void call_id_set_add(call_id_set_t *s, const char *id) {
    if (!id || !*id) return;
    if (s->count == s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 8;
        char **n = realloc(s->ids, ncap * sizeof(char *));
        if (!n) return;
        s->ids = n;
        s->cap = ncap;
    }
    s->ids[s->count++] = (char *)id; /* borrowed - tc->id outlives this pass */
}

static bool call_id_set_has(const call_id_set_t *s, const char *id) {
    if (!id || !*id) return false;
    for (size_t i = 0; i < s->count; i++)
        if (!strcmp(s->ids[i], id)) return true;
    return false;
}

/* Build the "input" array for the Responses API (see hola_provider.h for
 * the doc comment - this is the same function, just made non-static so
 * it's unit-testable). */
cJSON *hola_provider_build_responses_input(const hola_message_t *messages,
                                           char **out_instructions) {
    cJSON *input = cJSON_CreateArray();
    *out_instructions = NULL;
    char *instructions_buf = NULL;
    call_id_set_t emitted_calls = {0};

    for (const hola_message_t *m = messages; m; m = m->next) {
        if (m->role == HOLA_ROLE_SYSTEM) {
            /* Accumulate system messages into instructions */
            if (m->content) {
                if (instructions_buf) {
                    size_t old_len = strlen(instructions_buf);
                    size_t new_len = old_len + strlen(m->content) + 2;
                    char *tmp = realloc(instructions_buf, new_len);
                    if (tmp) {
                        snprintf(tmp + old_len, new_len - old_len, "\n%s", m->content);
                        instructions_buf = tmp;
                    }
                } else {
                    instructions_buf = strdup(m->content);
                }
            }
            continue;
        }

        if (m->role == HOLA_ROLE_TOOL) {
            /* Tool result → function_call_output, but only if its
             * function_call actually got emitted above (in this same
             * forward pass, since the owning assistant message always
             * precedes its tool results in the chain). A message list
             * that dropped the assistant call but kept the tool result -
             * e.g. context compression trimming by position instead of
             * by tool-call grouping - would otherwise send an orphaned
             * function_call_output, which the Responses API rejects
             * outright ("No tool call found for function call output
             * with call_id ..."), failing the whole turn. */
            if (!call_id_set_has(&emitted_calls, m->tool_call_id)) continue;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "type", "function_call_output");
            cJSON_AddStringToObject(item, "call_id", m->tool_call_id ? m->tool_call_id : "");
            cJSON_AddStringToObject(item, "output", m->content ? m->content : "");
            cJSON_AddItemToArray(input, item);
            continue;
        }

        /* User or assistant → message item */
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "type", "message");
        const char *role = (m->role == HOLA_ROLE_USER) ? "user" : "assistant";
        cJSON_AddStringToObject(item, "role", role);

        cJSON *content_arr = cJSON_CreateArray();
        if (m->content) {
            cJSON *text_obj = cJSON_CreateObject();
            cJSON_AddStringToObject(text_obj, "type",
                (m->role == HOLA_ROLE_USER) ? "input_text" : "output_text");
            cJSON_AddStringToObject(text_obj, "text", m->content);
            cJSON_AddItemToArray(content_arr, text_obj);
        }
        if (m->role == HOLA_ROLE_USER) {
            for (size_t i = 0; i < m->image_count; i++) {
                cJSON *img = cJSON_CreateObject();
                cJSON_AddStringToObject(img, "type", "input_image");
                char *url = hola_image_data_url(&m->images[i]);
                cJSON_AddStringToObject(img, "image_url", url ? url : "");
                free(url);
                cJSON_AddItemToArray(content_arr, img);
            }
        }
        cJSON_AddItemToObject(item, "content", content_arr);
        cJSON_AddItemToArray(input, item);

        /* If assistant has tool_calls, emit function_call items */
        if (m->role == HOLA_ROLE_ASSISTANT && m->tool_calls) {
            for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                if (!later_tool_output_exists(m->next, tc->id)) {
                    continue;
                }
                cJSON *fc = cJSON_CreateObject();
                cJSON_AddStringToObject(fc, "type", "function_call");
                cJSON_AddStringToObject(fc, "call_id", tc->id ? tc->id : "");
                cJSON_AddStringToObject(fc, "name", tc->name ? tc->name : "");
                char *args_str = cJSON_PrintUnformatted(tc->arguments);
                cJSON_AddStringToObject(fc, "arguments", args_str ? args_str : "{}");
                free(args_str);
                cJSON_AddItemToArray(input, fc);
                call_id_set_add(&emitted_calls, tc->id);
            }
        }
    }

    free(emitted_calls.ids);
    *out_instructions = instructions_buf;
    return input;
}

/* Build Responses API request body */
static cJSON *build_responses_request_body(const char *model,
                                             const hola_message_t *messages,
                                             const cJSON *tools,
                                             float temperature,
                                             unsigned max_tokens,
                                             bool stream,
                                             bool codex_mode,
                                             const char *reasoning_override) {
    char *instructions = NULL;
    cJSON *input = hola_provider_build_responses_input(messages, &instructions);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", model);
    if (instructions && *instructions) {
        cJSON_AddStringToObject(root, "instructions", instructions);
        free(instructions);
    }
    cJSON_AddItemToObject(root, "input", input);

    /* Convert tools from chat.completions format to Responses API format.
     * chat.completions: {"type":"function","function":{"name":...,"parameters":...}}
     * Responses API:     {"type":"function","name":...,"parameters":...} */
    if (tools && cJSON_GetArraySize(tools) > 0) {
        cJSON *rtools = cJSON_CreateArray();
        cJSON *t;
        cJSON_ArrayForEach(t, tools) {
            cJSON *func = cJSON_GetObjectItemCaseSensitive(t, "function");
            if (func) {
                cJSON *rt = cJSON_CreateObject();
                cJSON_AddStringToObject(rt, "type", "function");
                const cJSON *name = cJSON_GetObjectItemCaseSensitive(func, "name");
                const cJSON *desc = cJSON_GetObjectItemCaseSensitive(func, "description");
                const cJSON *params = cJSON_GetObjectItemCaseSensitive(func, "parameters");
                if (cJSON_IsString(name)) cJSON_AddStringToObject(rt, "name", name->valuestring);
                if (cJSON_IsString(desc)) cJSON_AddStringToObject(rt, "description", desc->valuestring);
                if (params) cJSON_AddItemToObject(rt, "parameters", cJSON_Duplicate(params, 1));
                cJSON_AddBoolToObject(rt, "strict", false);
                cJSON_AddItemToArray(rtools, rt);
            } else {
                /* Already in Responses format or unknown — pass through */
                cJSON_AddItemToArray(rtools, cJSON_Duplicate(t, 1));
            }
        }
        cJSON_AddItemToObject(root, "tools", rtools);
    }

    if (!codex_mode) {
        cJSON_AddNumberToObject(root, "temperature", temperature);
        if (max_tokens > 0) cJSON_AddNumberToObject(root, "max_output_tokens", max_tokens);
    }
    const char *effort = request_reasoning_level(reasoning_override);
    if (effort) {
        cJSON *reasoning = cJSON_AddObjectToObject(root, "reasoning");
        cJSON_AddStringToObject(reasoning, "effort", effort);
    }
    cJSON_AddBoolToObject(root, "store", false);
    cJSON_AddStringToObject(root, "tool_choice", "auto");
    cJSON_AddBoolToObject(root, "parallel_tool_calls", false);
    if (stream) cJSON_AddBoolToObject(root, "stream", true);
    return root;
}

/* Parse a non-streaming Responses API response.
 * The response has an "output" array with items.  Message items have
 * content[].text (type "output_text").  function_call items have
 * call_id, name, arguments.  reasoning items have summary[].text. */
__attribute__((unused))
static hola_response_t *parse_responses_response(const cJSON *root) {
    hola_response_t *resp = hola_response_new();
    resp->finish_reason = strdup("stop");

    const cJSON *output = cJSON_GetObjectItemCaseSensitive(root, "output");
    if (!cJSON_IsArray(output)) {
        return resp;
    }

    hola_tool_call_t *tail = NULL;
    cJSON *item;
    cJSON_ArrayForEach(item, output) {
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(item, "type");
        if (!cJSON_IsString(type)) continue;

        if (strcmp(type->valuestring, "message") == 0) {
            const cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
            if (cJSON_IsArray(content)) {
                cJSON *span;
                cJSON_ArrayForEach(span, content) {
                    const cJSON *span_type = cJSON_GetObjectItemCaseSensitive(span, "type");
                    const cJSON *text = cJSON_GetObjectItemCaseSensitive(span, "text");
                    if (cJSON_IsString(text)) {
                        if (cJSON_IsString(span_type) &&
                            strcmp(span_type->valuestring, "output_text") == 0) {
                            resp->content = str_append(resp->content, text->valuestring);
                        }
                    }
                }
            }
        } else if (strcmp(type->valuestring, "function_call") == 0) {
            const cJSON *call_id = cJSON_GetObjectItemCaseSensitive(item, "call_id");
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
            const cJSON *args = cJSON_GetObjectItemCaseSensitive(item, "arguments");
            if (cJSON_IsString(name)) {
                cJSON *parsed_args = NULL;
                if (cJSON_IsString(args)) {
                    parsed_args = cJSON_Parse(args->valuestring);
                    if (!parsed_args) {
                        char *repaired = hola_json_repair(args->valuestring);
                        if (repaired) {
                            parsed_args = cJSON_Parse(repaired);
                            free(repaired);
                        }
                    }
                }
                if (!parsed_args) parsed_args = cJSON_CreateObject();
                hola_tool_call_t *node = hola_tool_call_new(
                    cJSON_IsString(call_id) ? call_id->valuestring : "call_0",
                    name->valuestring, parsed_args);
                cJSON_Delete(parsed_args);
                if (!resp->tools) resp->tools = node;
                if (tail) tail->next = node;
                tail = node;
            }
        } else if (strcmp(type->valuestring, "reasoning") == 0) {
            const cJSON *summary = cJSON_GetObjectItemCaseSensitive(item, "summary");
            if (cJSON_IsArray(summary)) {
                cJSON *entry;
                cJSON_ArrayForEach(entry, summary) {
                    const cJSON *text = cJSON_GetObjectItemCaseSensitive(entry, "text");
                    if (cJSON_IsString(text)) {
                        resp->reasoning = str_append(resp->reasoning, text->valuestring);
                    }
                }
            }
        }
    }

    /* If we got tool calls, set finish_reason to "tool_calls" */
    if (resp->tools) {
        free(resp->finish_reason);
        resp->finish_reason = strdup("tool_calls");
    }

    /* Parse usage */
    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    if (usage) {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(usage, "input_tokens");
        const cJSON *ot = cJSON_GetObjectItemCaseSensitive(usage, "output_tokens");
        if (cJSON_IsNumber(it)) resp->prompt_tokens = (unsigned)it->valuedouble;
        if (cJSON_IsNumber(ot)) resp->completion_tokens = (unsigned)ot->valuedouble;
        resp->cached_prompt_tokens = usage_cached_tokens(usage, "input_tokens_details", &resp->cache_reported);
    }

    return resp;
}

/* Process a single SSE event's data JSON for the Responses API streaming format */
static void process_responses_event_data(stream_state_t *st, acc_tools_t *acc,
                                          const char *data, size_t data_len) {
    const char *p = data;
    while (data_len > 0 && (*p == ' ' || *p == '\t')) { p++; data_len--; }
    if (data_len == 0) return;
    if (data_len == strlen("[DONE]") && memcmp(p, "[DONE]", 6) == 0) return;

    cJSON *evt = cJSON_Parse(p);
    if (!evt) { st->failed = true; return; }

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(evt, "type");
    if (!cJSON_IsString(type)) { cJSON_Delete(evt); return; }
    const char *evt_type = type->valuestring;

    if (strcmp(evt_type, "response.output_text.delta") == 0) {
        const cJSON *delta = cJSON_GetObjectItemCaseSensitive(evt, "delta");
        if (cJSON_IsString(delta) && delta->valuestring) {
            st->resp->content = str_append(st->resp->content, delta->valuestring);
            if (st->on_delta) st->on_delta(delta->valuestring, st->userdata);
        }
    } else if (strcmp(evt_type, "response.reasoning_summary_text.delta") == 0) {
        const cJSON *delta = cJSON_GetObjectItemCaseSensitive(evt, "delta");
        if (cJSON_IsString(delta) && delta->valuestring) {
            st->resp->reasoning = str_append(st->resp->reasoning, delta->valuestring);
            if (st->on_reasoning) st->on_reasoning(delta->valuestring, st->userdata);
        }
    } else if (strcmp(evt_type, "response.output_item.done") == 0) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(evt, "item");
        if (cJSON_IsObject(item)) {
            const cJSON *item_type = cJSON_GetObjectItemCaseSensitive(item, "type");
            if (cJSON_IsString(item_type)) {
                if (strcmp(item_type->valuestring, "function_call") == 0) {
                    const cJSON *call_id = cJSON_GetObjectItemCaseSensitive(item, "call_id");
                    const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
                    const cJSON *args = cJSON_GetObjectItemCaseSensitive(item, "arguments");
                    if (cJSON_IsString(name)) {
                        size_t i = acc->count;
                        acc_ensure(acc, i);
                        acc->calls[i].id = strdup(cJSON_IsString(call_id) ? call_id->valuestring : "call_0");
                        acc->calls[i].name = strdup(name->valuestring);
                        acc->calls[i].arguments = strdup(cJSON_IsString(args) ? args->valuestring : "{}");
                    }
                } else if (strcmp(item_type->valuestring, "message") == 0) {
                    /* Final message item — extract any output_text content */
                    const cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
                    if (cJSON_IsArray(content)) {
                        cJSON *span;
                        cJSON_ArrayForEach(span, content) {
                            const cJSON *span_type = cJSON_GetObjectItemCaseSensitive(span, "type");
                            const cJSON *text = cJSON_GetObjectItemCaseSensitive(span, "text");
                            if (cJSON_IsString(text) && cJSON_IsString(span_type) &&
                                strcmp(span_type->valuestring, "output_text") == 0) {
                                /* If content not already accumulated via deltas, use it */
                                if (!st->resp->content) {
                                    st->resp->content = strdup(text->valuestring);
                                }
                            }
                        }
                    }
                } else if (strcmp(item_type->valuestring, "reasoning") == 0) {
                    const cJSON *summary = cJSON_GetObjectItemCaseSensitive(item, "summary");
                    if (cJSON_IsArray(summary) && !st->resp->reasoning) {
                        cJSON *entry;
                        cJSON_ArrayForEach(entry, summary) {
                            const cJSON *text = cJSON_GetObjectItemCaseSensitive(entry, "text");
                            if (cJSON_IsString(text)) {
                                st->resp->reasoning = str_append(st->resp->reasoning, text->valuestring);
                            }
                        }
                    }
                }
            }
        }
    } else if (strcmp(evt_type, "response.completed") == 0) {
        const cJSON *resp_obj = cJSON_GetObjectItemCaseSensitive(evt, "response");
        if (cJSON_IsObject(resp_obj)) {
            const cJSON *usage = cJSON_GetObjectItemCaseSensitive(resp_obj, "usage");
            if (cJSON_IsObject(usage)) {
                const cJSON *it = cJSON_GetObjectItemCaseSensitive(usage, "input_tokens");
                const cJSON *ot = cJSON_GetObjectItemCaseSensitive(usage, "output_tokens");
                if (cJSON_IsNumber(it)) st->resp->prompt_tokens = (unsigned)it->valuedouble;
                if (cJSON_IsNumber(ot)) st->resp->completion_tokens = (unsigned)ot->valuedouble;
                st->resp->cached_prompt_tokens = usage_cached_tokens(usage, "input_tokens_details", &st->resp->cache_reported);
                trace_usage(st->trace_path, usage, st->resp);
            }
        }
        if (!st->resp->finish_reason) st->resp->finish_reason = strdup("stop");
    }

    cJSON_Delete(evt);
}

/* Flush SSE events for Responses API streaming */
static void flush_responses_events(stream_state_t *st, acc_tools_t *acc, bool final) {
    char *data = st->buf.data;
    if (!data) return;

    char *line = data;
    char *event_data = NULL;
    size_t event_len = 0, event_cap = 0;

    while (*line) {
        char *eol = line;
        while (*eol && *eol != '\n') eol++;
        bool has_cr = eol > line && eol[-1] == '\r';
        size_t line_len = (size_t)(eol - line) - (has_cr ? 1 : 0);

        if (line_len == 0) {
            if (event_len > 0) {
                process_responses_event_data(st, acc, event_data, event_len);
                event_len = 0;
            }
        } else if (line_len > 5 && strncmp(line, "data:", 5) == 0) {
            const char *p = line + 5;
            while (p < line + line_len && (*p == ' ' || *p == '\t')) p++;
            size_t part_len = (size_t)(line + line_len - p);
            if (event_len + part_len + 1 > event_cap) {
                size_t new_cap = event_cap ? event_cap * 2 : 256;
                while (new_cap <= event_len + part_len + 1) new_cap *= 2;
                char *tmp = realloc(event_data, new_cap);
                if (!tmp) break;
                event_data = tmp;
                event_cap = new_cap;
            }
            memcpy(event_data + event_len, p, part_len);
            event_len += part_len;
            event_data[event_len] = '\0';
        }

        if (*eol == '\0') {
            size_t remain = (size_t)(eol - line);
            if (remain > 0) {
                memmove(data, line, remain + 1);
                st->buf.size = remain;
            } else {
                st->buf.size = 0;
                data[0] = '\0';
            }
            break;
        }
        line = eol + 1;
    }

    if (final && event_len > 0)
        process_responses_event_data(st, acc, event_data, event_len);

    free(event_data);

    if (*line == '\0') {
        st->buf.size = 0;
        data[0] = '\0';
    }
}

static void flush_responses_events_cb(stream_state_t *st, void *acc, bool final) {
    flush_responses_events(st, (acc_tools_t *)acc, final);
}

/* Non-streaming Responses API chat.
 * The ChatGPT codex backend always requires stream:true, even for
 * non-streaming usage.  So we send stream:true and collect all SSE
 * events internally without invoking user callbacks, then return the
 * assembled response.  This also serves as the fallback path for
 * responses_chat_stream when streaming fails. */
static int responses_chat(hola_provider_t *p,
                           const char *model,
                           const hola_message_t *messages,
                           const cJSON *tools,
                           float temperature,
                           unsigned max_tokens,
                           hola_response_t **out_resp) {
    openai_provider_t *op = (openai_provider_t *)p;
    *out_resp = NULL;
    free(op->error_str);
    op->error_str = NULL;
    op->last_status = 0;

    /* Always use stream:true — the codex backend requires it */
    bool codex_mode = p->provider_name && strcmp(p->provider_name, "codex") == 0;
    cJSON *body = build_responses_request_body(model, messages, tools, temperature, max_tokens, true, codex_mode,
                                            p->reasoning_effort);
    add_prompt_cache_key(body, p);
    add_extra_body(body, p);
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return -1;

    char url[1024];
    snprintf(url, sizeof(url), "%s/responses", p->base_url);

    stream_state_t st = {0};
    st.resp = hola_response_new();
    st.trace_path = p->trace_path;
    /* No callbacks — collect everything internally */
    acc_tools_t acc = {0};
    st.flush = flush_responses_events_cb;
    st.acc = &acc;

    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(body_str); hola_response_free(st.resp); return -1; }

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    if (p->api_key && *p->api_key) {
        size_t auth_len = strlen("Authorization: Bearer ") + strlen(p->api_key) + 1;
        char *auth = malloc(auth_len);
        if (auth) {
            snprintf(auth, auth_len, "Authorization: Bearer %s", p->api_key);
            hdrs = curl_slist_append(hdrs, auth);
            free(auth);
        }
    }
    if (op->account_id && *op->account_id) {
        char acct[512];
        snprintf(acct, sizeof(acct), "ChatGPT-Account-ID: %s", op->account_id);
        hdrs = curl_slist_append(hdrs, acct);
    }
    hdrs = curl_slist_append(hdrs, "originator: hola-coder");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    trace_http_request(p, url, body_str);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_set_cancellable(curl, p);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &op->last_status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(body_str);

    if (res != CURLE_OK) {
        op->error_str = strdup(curl_easy_strerror(res));
        hola_response_free(st.resp);
        acc_free(&acc);
        free(st.buf.data);
        return -1;
    }
    if (op->last_status < 200 || op->last_status >= 300) {
        op->error_str = st.buf.data ? st.buf.data : strdup("HTTP error");
        st.buf.data = NULL;
        hola_response_free(st.resp);
        acc_free(&acc);
        return -1;
    }

    /* Process all SSE events */
    flush_responses_events(&st, &acc, true);

    /* Convert accumulated tool calls */
    hola_tool_call_t *tail = NULL;
    for (size_t i = 0; i < acc.count; i++) {
        if (!acc.calls[i].name) continue;
        cJSON *parsed_args = cJSON_CreateObject();
        if (acc.calls[i].arguments && *acc.calls[i].arguments) {
            cJSON *tmp = cJSON_Parse(acc.calls[i].arguments);
            if (!tmp) {
                char *repaired = hola_json_repair(acc.calls[i].arguments);
                if (repaired) {
                    tmp = cJSON_Parse(repaired);
                    free(repaired);
                }
            }
            if (tmp) { cJSON_Delete(parsed_args); parsed_args = tmp; }
        }
        hola_tool_call_t *node = hola_tool_call_new(
            acc.calls[i].id && *acc.calls[i].id ? acc.calls[i].id : "call_0",
            acc.calls[i].name, parsed_args);
        cJSON_Delete(parsed_args);
        if (!st.resp->tools) st.resp->tools = node;
        if (tail) tail->next = node;
        tail = node;
    }
    if (!st.resp->finish_reason) st.resp->finish_reason = strdup("stop");
    if (st.resp->tools) {
        free(st.resp->finish_reason);
        st.resp->finish_reason = strdup("tool_calls");
    }

    *out_resp = st.resp;
    acc_free(&acc);
    free(st.buf.data);
    return 0;
}

/* Streaming Responses API chat */
static int responses_chat_stream(hola_provider_t *p,
                                  const char *model,
                                  const hola_message_t *messages,
                                  const cJSON *tools,
                                  float temperature,
                                  unsigned max_tokens,
                                  hola_response_t **out_resp,
                                  void (*on_delta)(const char*, void*),
                                  void (*on_reasoning)(const char*, void*),
                                  void *userdata) {
    openai_provider_t *op = (openai_provider_t *)p;
    *out_resp = NULL;
    free(op->error_str);
    op->error_str = NULL;
    op->last_status = 0;

    bool codex_mode = p->provider_name && strcmp(p->provider_name, "codex") == 0;
    cJSON *body = build_responses_request_body(model, messages, tools, temperature, max_tokens, true, codex_mode,
                                            p->reasoning_effort);
    add_prompt_cache_key(body, p);
    add_extra_body(body, p);
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return -1;

    char url[1024];
    snprintf(url, sizeof(url), "%s/responses", p->base_url);

    stream_state_t st = {0};
    st.resp = hola_response_new();
    st.trace_path = p->trace_path;
    st.on_delta = on_delta;
    st.on_reasoning = on_reasoning;
    st.userdata = userdata;
    acc_tools_t acc = {0};
    st.flush = flush_responses_events_cb;
    st.acc = &acc;

    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(body_str); hola_response_free(st.resp); return -1; }

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    if (p->api_key && *p->api_key) {
        size_t auth_len = strlen("Authorization: Bearer ") + strlen(p->api_key) + 1;
        char *auth = malloc(auth_len);
        if (auth) {
            snprintf(auth, auth_len, "Authorization: Bearer %s", p->api_key);
            hdrs = curl_slist_append(hdrs, auth);
            free(auth);
        }
    }
    if (op->account_id && *op->account_id) {
        char acct[512];
        snprintf(acct, sizeof(acct), "ChatGPT-Account-ID: %s", op->account_id);
        hdrs = curl_slist_append(hdrs, acct);
    }
    hdrs = curl_slist_append(hdrs, "originator: hola-coder");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    trace_http_request(p, url, body_str);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
    unsigned read_timeout = p->stream_read_timeout > 0 ? p->stream_read_timeout : 30;
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, (long)read_timeout);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_set_cancellable(curl, p);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &op->last_status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(body_str);

    if (res == CURLE_OK && op->last_status >= 200 && op->last_status < 300 && !st.failed) {
        flush_responses_events(&st, &acc, true);
        /* Convert accumulated tool calls */
        hola_tool_call_t *tail = NULL;
        for (size_t i = 0; i < acc.count; i++) {
            if (!acc.calls[i].name) continue;
            cJSON *parsed_args = cJSON_CreateObject();
            if (acc.calls[i].arguments && *acc.calls[i].arguments) {
                cJSON *tmp = cJSON_Parse(acc.calls[i].arguments);
                if (!tmp) {
                    char *repaired = hola_json_repair(acc.calls[i].arguments);
                    if (repaired) {
                        tmp = cJSON_Parse(repaired);
                        free(repaired);
                    }
                }
                if (tmp) { cJSON_Delete(parsed_args); parsed_args = tmp; }
            }
            hola_tool_call_t *node = hola_tool_call_new(
                acc.calls[i].id && *acc.calls[i].id ? acc.calls[i].id : "call_0",
                acc.calls[i].name, parsed_args);
            cJSON_Delete(parsed_args);
            if (!st.resp->tools) st.resp->tools = node;
            if (tail) tail->next = node;
            tail = node;
        }
        if (!st.resp->finish_reason) st.resp->finish_reason = strdup("stop");
        if (st.resp->tools) {
            free(st.resp->finish_reason);
            st.resp->finish_reason = strdup("tool_calls");
        }
        *out_resp = st.resp;
        acc_free(&acc);
        free(st.buf.data);
        return 0;
    }

    /* Never replay an indeterminate streaming request. See the equivalent
     * OpenAI chat-completions path above. */
    hola_response_free(st.resp);
    acc_free(&acc);
    if (res != CURLE_OK) {
        free(st.buf.data);
        op->error_str = strdup(curl_easy_strerror(res));
    } else if (op->last_status < 200 || op->last_status >= 300) {
        op->error_str = st.buf.data ? st.buf.data : strdup("HTTP error");
        st.buf.data = NULL;
    } else {
        free(st.buf.data);
    }
    return -1;
}

static const hola_provider_vtable_t openai_vtable = {
    .chat = openai_chat,
    .chat_stream = openai_chat_stream,
    .destroy = openai_destroy,
    .last_http_status = openai_last_http_status,
    .last_error = openai_last_error,
    .capabilities = openai_capabilities,
};

/* ------------------------------------------------------------------ */
/* Anthropic Messages API                                             */
/* ------------------------------------------------------------------ */

static cJSON *anthropic_content_text(const char *type, const char *text) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "type", type);
    cJSON_AddStringToObject(obj, "text", text ? text : "");
    return obj;
}

/* Mark a block as a prompt-cache breakpoint: "cache_control":{"type":"ephemeral"}. */
static void anthropic_mark_cache(cJSON *block) {
    if (!cJSON_IsObject(block)) return;
    if (cJSON_GetObjectItemCaseSensitive(block, "cache_control")) return;
    cJSON *cc = cJSON_CreateObject();
    cJSON_AddStringToObject(cc, "type", "ephemeral");
    cJSON_AddItemToObject(block, "cache_control", cc);
}

static cJSON *build_anthropic_tools(const cJSON *tools) {
    if (!tools || cJSON_GetArraySize(tools) <= 0) return NULL;
    cJSON *out = cJSON_CreateArray();
    cJSON *t;
    cJSON_ArrayForEach(t, tools) {
        cJSON *func = cJSON_GetObjectItemCaseSensitive(t, "function");
        if (!cJSON_IsObject(func)) continue;
        cJSON *name = cJSON_GetObjectItemCaseSensitive(func, "name");
        if (!cJSON_IsString(name) || !name->valuestring || !*name->valuestring) continue;
        cJSON *desc = cJSON_GetObjectItemCaseSensitive(func, "description");
        cJSON *params = cJSON_GetObjectItemCaseSensitive(func, "parameters");

        cJSON *at = cJSON_CreateObject();
        cJSON_AddStringToObject(at, "name", name->valuestring);
        if (cJSON_IsString(desc)) cJSON_AddStringToObject(at, "description", desc->valuestring);
        if (params) {
            cJSON_AddItemToObject(at, "input_schema", cJSON_Duplicate(params, 1));
        } else {
            cJSON *schema = cJSON_CreateObject();
            cJSON_AddStringToObject(schema, "type", "object");
            cJSON_AddItemToObject(at, "input_schema", schema);
        }
        cJSON_AddItemToArray(out, at);
    }
    if (cJSON_GetArraySize(out) == 0) {
        cJSON_Delete(out);
        return NULL;
    }
    return out;
}

cJSON *hola_provider_build_anthropic_body(const char *model,
                                           const hola_message_t *messages,
                                           const cJSON *tools,
                                           float temperature,
                                           unsigned max_tokens) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", model && *model ? model : "sonnet");
    cJSON_AddNumberToObject(root, "max_tokens", max_tokens > 0 ? max_tokens : 8192);
    if (temperature >= 0.0f) cJSON_AddNumberToObject(root, "temperature", temperature);

    char *system_buf = NULL;
    cJSON *msgs = cJSON_CreateArray();
    int cache_idx = -1;   /* last message that is not a per-turn volatile tail */

    for (const hola_message_t *m = messages; m; m = m->next) {
        if (m->role == HOLA_ROLE_SYSTEM) {
            if (m->content) {
                if (system_buf && *system_buf) system_buf = str_append(system_buf, "\n");
                system_buf = str_append(system_buf, m->content);
            }
            continue;
        }

        cJSON *msg = cJSON_CreateObject();
        cJSON *content = cJSON_CreateArray();

        if (m->role == HOLA_ROLE_TOOL) {
            cJSON_AddStringToObject(msg, "role", "user");
            cJSON *tr = cJSON_CreateObject();
            cJSON_AddStringToObject(tr, "type", "tool_result");
            cJSON_AddStringToObject(tr, "tool_use_id", m->tool_call_id ? m->tool_call_id : "");
            cJSON_AddStringToObject(tr, "content", m->content ? m->content : "");
            if (hola_message_tool_failed(m)) cJSON_AddBoolToObject(tr, "is_error", true);
            cJSON_AddItemToArray(content, tr);
        } else if (m->role == HOLA_ROLE_ASSISTANT) {
            cJSON_AddStringToObject(msg, "role", "assistant");
            if (m->content && *m->content) {
                cJSON_AddItemToArray(content, anthropic_content_text("text", m->content));
            }
            for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                cJSON *tu = cJSON_CreateObject();
                cJSON_AddStringToObject(tu, "type", "tool_use");
                cJSON_AddStringToObject(tu, "id", tc->id ? tc->id : "");
                cJSON_AddStringToObject(tu, "name", tc->name ? tc->name : "");
                cJSON_AddItemToObject(tu, "input",
                    tc->arguments ? cJSON_Duplicate(tc->arguments, 1) : cJSON_CreateObject());
                cJSON_AddItemToArray(content, tu);
            }
        } else {
            cJSON_AddStringToObject(msg, "role", "user");
            /* With images the text block is omitted when empty. */
            if (m->image_count == 0 || (m->content && *m->content))
                cJSON_AddItemToArray(content, anthropic_content_text("text", m->content ? m->content : ""));
            for (size_t i = 0; i < m->image_count; i++) {
                cJSON *source = cJSON_CreateObject();
                cJSON_AddStringToObject(source, "type", "base64");
                cJSON_AddStringToObject(source, "media_type", m->images[i].mime);
                cJSON_AddStringToObject(source, "data", m->images[i].data_b64);
                cJSON *block = cJSON_CreateObject();
                cJSON_AddStringToObject(block, "type", "image");
                cJSON_AddItemToObject(block, "source", source);
                cJSON_AddItemToArray(content, block);
            }
        }

        if (cJSON_GetArraySize(content) == 0) {
            cJSON_AddItemToArray(content, anthropic_content_text("text", ""));
        }
        cJSON_AddItemToObject(msg, "content", content);
        cJSON_AddItemToArray(msgs, msg);
        if (!m->volatile_tail) cache_idx = cJSON_GetArraySize(msgs) - 1;
    }

    if (system_buf && *system_buf) {
        /* Send system as a cacheable content block, not a bare string, so the
         * (large, stable) system prompt becomes a prompt-cache prefix. */
        cJSON *sys_arr = cJSON_CreateArray();
        cJSON *sys_block = anthropic_content_text("text", system_buf);
        anthropic_mark_cache(sys_block);
        cJSON_AddItemToArray(sys_arr, sys_block);
        cJSON_AddItemToObject(root, "system", sys_arr);
    }
    free(system_buf);

    /* Cache the conversation prefix: a breakpoint on the last stable message
     * means everything before it (system + tools + prior turns) can be reused
     * on the next request. */
    int nmsgs = cJSON_GetArraySize(msgs);
    if (nmsgs > 0) {
        /* Mark the last stable message, not a volatile tail such as the state
         * frame (rewritten every turn, so a prefix ending on it never hits). */
        cJSON *last_msg = cJSON_GetArrayItem(msgs, cache_idx >= 0 ? cache_idx : nmsgs - 1);
        cJSON *lc = last_msg ? cJSON_GetObjectItemCaseSensitive(last_msg, "content") : NULL;
        int nc = cJSON_GetArraySize(lc);
        if (nc > 0) anthropic_mark_cache(cJSON_GetArrayItem(lc, nc - 1));
    }
    cJSON_AddItemToObject(root, "messages", msgs);

    cJSON *atools = build_anthropic_tools(tools);
    if (atools) {
        /* Breakpoint on the last tool: tool definitions are stable across a
         * session and sit right after the system prompt in the cache prefix. */
        int nt = cJSON_GetArraySize(atools);
        if (nt > 0) anthropic_mark_cache(cJSON_GetArrayItem(atools, nt - 1));
        cJSON_AddItemToObject(root, "tools", atools);
        cJSON *choice = cJSON_CreateObject();
        cJSON_AddStringToObject(choice, "type", "auto");
        cJSON_AddBoolToObject(choice, "disable_parallel_tool_use", true);
        cJSON_AddItemToObject(root, "tool_choice", choice);
    }
    return root;
}

static hola_response_t *parse_anthropic_response(const cJSON *root) {
    hola_response_t *resp = hola_response_new();
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(root, "content");
    hola_tool_call_t *tail = NULL;
    if (cJSON_IsArray(content)) {
        cJSON *item;
        cJSON_ArrayForEach(item, content) {
            cJSON *type = cJSON_GetObjectItemCaseSensitive(item, "type");
            if (!cJSON_IsString(type)) continue;
            if (strcmp(type->valuestring, "text") == 0) {
                cJSON *text = cJSON_GetObjectItemCaseSensitive(item, "text");
                if (cJSON_IsString(text)) resp->content = str_append(resp->content, text->valuestring);
            } else if (strcmp(type->valuestring, "tool_use") == 0) {
                cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
                cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
                cJSON *input = cJSON_GetObjectItemCaseSensitive(item, "input");
                if (!cJSON_IsString(name)) continue;
                cJSON *empty = NULL;
                if (!input) empty = cJSON_CreateObject();
                hola_tool_call_t *node = hola_tool_call_new(
                    cJSON_IsString(id) ? id->valuestring : "call_0",
                    name->valuestring,
                    input ? input : empty);
                cJSON_Delete(empty);
                if (!resp->tools) resp->tools = node;
                if (tail) tail->next = node;
                tail = node;
            }
        }
    }

    cJSON *stop = cJSON_GetObjectItemCaseSensitive(root, "stop_reason");
    if (resp->tools) {
        resp->finish_reason = strdup("tool_calls");
    } else if (cJSON_IsString(stop) && strcmp(stop->valuestring, "max_tokens") == 0) {
        resp->finish_reason = strdup("length");
    } else {
        resp->finish_reason = strdup(cJSON_IsString(stop) ? stop->valuestring : "stop");
    }

    cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    if (usage) {
        cJSON *it = cJSON_GetObjectItemCaseSensitive(usage, "input_tokens");
        cJSON *ot = cJSON_GetObjectItemCaseSensitive(usage, "output_tokens");
        /* Anthropic's input_tokens counts only the uncached remainder: tokens
         * read from or written to the prompt cache are reported separately.
         * The prompt is all three (as with OpenAI, where prompt_tokens includes
         * the cached part), or a fully cached request would be recorded as a
         * handful of tokens. */
        const cJSON *cw = cJSON_GetObjectItemCaseSensitive(usage, "cache_creation_input_tokens");
        unsigned prompt = cJSON_IsNumber(it) ? (unsigned)it->valuedouble : 0;
        if (cJSON_IsNumber(cw)) prompt += (unsigned)cw->valuedouble;
        resp->cached_prompt_tokens = anthropic_cache_read_tokens(usage, &resp->cache_reported);
        resp->prompt_tokens = prompt + resp->cached_prompt_tokens;
        if (cJSON_IsNumber(ot)) resp->completion_tokens = (unsigned)ot->valuedouble;
    }
    return resp;
}

static int anthropic_chat(hola_provider_t *p,
                          const char *model,
                          const hola_message_t *messages,
                          const cJSON *tools,
                          float temperature,
                          unsigned max_tokens,
                          hola_response_t **out_resp) {
    openai_provider_t *op = (openai_provider_t *)p;
    *out_resp = NULL;
    free(op->error_str);
    op->error_str = NULL;
    op->last_status = 0;

    cJSON *body = hola_provider_build_anthropic_body(model, messages, tools,
                                               op->anthropic_no_temperature ? -1.0f : temperature, max_tokens);
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return -1;

    char url[1024];
    snprintf(url, sizeof(url), "%s/messages", p->base_url);

    resp_buf_t buf = {0};
    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(body_str); return -1; }

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    if (p->api_key && *p->api_key) {
        const char *auth_token_prefix = "auth-token:";
        if (strncmp(p->api_key, auth_token_prefix, strlen(auth_token_prefix)) == 0) {
            const char *token = p->api_key + strlen(auth_token_prefix);
            size_t auth_len = strlen("Authorization: Bearer ") + strlen(token) + 1;
            char *auth = malloc(auth_len);
            if (auth) {
                snprintf(auth, auth_len, "Authorization: Bearer %s", token);
                headers = curl_slist_append(headers, auth);
                free(auth);
            }
        } else {
            size_t key_len = strlen("x-api-key: ") + strlen(p->api_key) + 1;
            char *key = malloc(key_len);
            if (key) {
                snprintf(key, key_len, "x-api-key: %s", p->api_key);
                headers = curl_slist_append(headers, key);
                free(key);
            }
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    trace_http_request(p, url, body_str);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_set_cancellable(curl, p);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &op->last_status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(body_str);

    if (res != CURLE_OK) {
        op->error_str = strdup(curl_easy_strerror(res));
        free(buf.data);
        return -1;
    }
    if (op->last_status < 200 || op->last_status >= 300) {
        op->error_str = buf.data ? buf.data : strdup("HTTP error");
        /* Newer models reject `temperature`; drop it and retry once. */
        if (op->last_status == 400 && !op->anthropic_no_temperature && op->error_str &&
            strstr(op->error_str, "temperature") && strstr(op->error_str, "deprecated")) {
            op->anthropic_no_temperature = true;
            return anthropic_chat(p, model, messages, tools, temperature, max_tokens, out_resp);
        }
        return -1;
    }

    cJSON *json = cJSON_Parse(buf.data);
    free(buf.data);
    if (!json) { op->error_str = strdup("JSON parse error"); return -1; }
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(json, "error");
    if (err) {
        const cJSON *emsg = cJSON_GetObjectItemCaseSensitive(err, "message");
        op->error_str = strdup(cJSON_IsString(emsg) ? emsg->valuestring : "API error");
        cJSON_Delete(json);
        return -1;
    }
    *out_resp = parse_anthropic_response(json);
    trace_usage(p->trace_path, cJSON_GetObjectItemCaseSensitive(json, "usage"), *out_resp);
    cJSON_Delete(json);
    return (*out_resp) ? 0 : -1;
}

static int anthropic_chat_stream(hola_provider_t *p,
                                 const char *model,
                                 const hola_message_t *messages,
                                 const cJSON *tools,
                                 float temperature,
                                 unsigned max_tokens,
                                 hola_response_t **out_resp,
                                 void (*on_delta)(const char *text, void *ud),
                                 void (*on_reasoning)(const char *text, void *ud),
                                 void *userdata) {
    (void)on_reasoning;
    int rc = anthropic_chat(p, model, messages, tools, temperature, max_tokens, out_resp);
    if (rc == 0 && on_delta && out_resp && *out_resp && (*out_resp)->content) {
        on_delta((*out_resp)->content, userdata);
    }
    return rc;
}

static const hola_provider_vtable_t anthropic_vtable = {
    .chat = anthropic_chat,
    .chat_stream = anthropic_chat_stream,
    .destroy = openai_destroy,
    .last_http_status = openai_last_http_status,
    .last_error = openai_last_error,
};

static const hola_provider_vtable_t responses_vtable = {
    .chat = responses_chat,
    .chat_stream = responses_chat_stream,
    .destroy = openai_destroy,
    .last_http_status = openai_last_http_status,
    .last_error = openai_last_error,
};

/* ------------------------------------------------------------------ */
/* Factory                                                            */
/* ------------------------------------------------------------------ */

hola_provider_t *hola_provider_create(const char *provider_name,
                                          const char *model,
                                          const char *base_url,
                                          const char *api_key,
                                          const char *api_mode) {
    openai_provider_t *op = calloc(1, sizeof(*op));
    if (!op) return NULL;

    /* Detect API mode from api_mode or provider_name */
    bool use_responses = false;
    bool use_anthropic = false;
    if (api_mode && (strcmp(api_mode, "responses") == 0 ||
                     strcmp(api_mode, "codex") == 0)) {
        use_responses = true;
    }
    if (api_mode && strcmp(api_mode, "anthropic") == 0) {
        use_anthropic = true;
    }
    if (provider_name && strcmp(provider_name, "codex") == 0) {
        use_responses = true;
    }
    if (provider_name &&
        (strcmp(provider_name, "anthropic") == 0 || strcmp(provider_name, "claude") == 0)) {
        use_anthropic = true;
    }

    op->base.vt = use_anthropic ? &anthropic_vtable :
        (use_responses ? &responses_vtable : &openai_vtable);
    op->use_responses_api = use_responses;
    op->base.provider_name = provider_name ? strdup(provider_name) : strdup("openai");
    op->base.model = model ? strdup(model) : strdup("gpt-4o-mini");
    op->base.base_url = base_url ? strdup(base_url) : strdup("https://api.openai.com/v1");
    op->base.api_key = api_key ? strdup(api_key) : NULL;
    op->base.stream_read_timeout = 0;
    op->error_str = strdup("");
    /* Explicit prompt-cache breakpoints: auto-detected from the endpoint
     * (Alibaba Model Studio / DashScope never cache implicitly), overridable
     * via HOLA_OPENAI_CACHE_CONTROL=0|1 (set from the profile's cache_control). */
    const char *cc_env = getenv("HOLA_OPENAI_CACHE_CONTROL");
    if (cc_env && *cc_env)
        op->cache_control = strcmp(cc_env, "0") != 0;
    else
        op->cache_control = strstr(op->base.base_url, "aliyuncs.com") ||
                            strstr(op->base.base_url, "dashscope");
    return &op->base;
}

const char *hola_provider_api_name(const hola_provider_t *provider) {
    if (!provider || !provider->vt) return NULL;
    if (provider->vt == &openai_vtable) return "chat completions";
    if (provider->vt == &responses_vtable) return "responses";
    if (provider->vt == &anthropic_vtable) return "anthropic messages";
    return NULL;
}

void hola_provider_set_account_id(hola_provider_t *provider, const char *account_id) {
    if (!provider || !account_id) return;
    openai_provider_t *op = (openai_provider_t *)provider;
    free(op->account_id);
    op->account_id = strdup(account_id);
}
