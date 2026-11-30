/* profile.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/* profile.c — Per-agent profile loader.
 *
 * Profiles live in ~/.hola/profiles.json (or project_root/.hola/profiles.json)
 * and let users bundle model, endpoint, token budget, temperature, etc. under
 * a single name selected with --profile/-p.
 */

#include "hola/profile.h"
#include "hola/codex_auth.h"
#include "hola/claude_auth.h"
#include "hola/hola_dir.h"
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "hola/provider.h"
#include <unistd.h>
#include <sys/stat.h>
#include "hola/fs.h"
#include "hola/str.h"

static char *default_profiles_path(void) {
    const char *home = hola_home_dir();
    if (!home) return NULL;
    size_t len = strlen(home) + strlen("/.hola/profiles.json") + 1;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/.hola/profiles.json", home);
    return path;
}

static char *project_profiles_path(const char *project_root) {
    if (!project_root || !*project_root) return NULL;
    size_t len = strlen(project_root) + strlen("/.hola/profiles.json") + 2;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/.hola/profiles.json", project_root);
    return path;
}

static cJSON *read_json_file(const char *path, bool *parse_failed) {
    if (!path) return NULL;
    char *buf = hola_read_file(path, 0, NULL);
    if (!buf) return NULL;
    cJSON *root = cJSON_Parse(buf);
    if (!root) {
        /* Report the exact spot so a stray quote/comma is a 5-second fix
         * instead of a silent fallback to built-in defaults. */
        const char *err = cJSON_GetErrorPtr();
        int line = 1, col = 1;
        for (const char *c = buf; err && c < err && *c; c++) {
            if (*c == '\n') { line++; col = 1; } else col++;
        }
        fprintf(stderr, "Error: %s: invalid JSON at line %d, column %d\n", path, line, col);
        if (parse_failed) *parse_failed = true;
    }
    free(buf);
    return root;
}

static const char *json_string(cJSON *obj, const char *key) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

static char **json_string_array_dup(cJSON *obj) {
    if (!cJSON_IsArray(obj)) return NULL;
    int n = cJSON_GetArraySize(obj);
    char **out = calloc((size_t)n + 1, sizeof(char *));
    if (!out) return NULL;
    int j = 0;
    for (int i = 0; i < n; i++) {
        cJSON *item = cJSON_GetArrayItem(obj, i);
        if (cJSON_IsString(item) && item->valuestring) {
            out[j++] = strdup(item->valuestring);
        }
    }
    out[j] = NULL;
    if (j == 0) {
        free(out);
        return NULL;
    }
    return out;
}

static hola_convergence_mode_t parse_convergence_mode(const char *s) {
    if (!s) return HOLA_CONVERGENCE_LIGHT;
    if (strcmp(s, "off") == 0) return HOLA_CONVERGENCE_OFF;
    if (strcmp(s, "light") == 0) return HOLA_CONVERGENCE_LIGHT;
    if (strcmp(s, "balanced") == 0) return HOLA_CONVERGENCE_BALANCED;
    if (strcmp(s, "strict") == 0) return HOLA_CONVERGENCE_STRICT;
    return HOLA_CONVERGENCE_LIGHT;
}

static hola_tool_call_parser_t parse_tool_call_parser(const char *s) {
    if (!s) return HOLA_TOOL_CALL_PARSER_OPENAI;
    if (strcmp(s, "openai") == 0) return HOLA_TOOL_CALL_PARSER_OPENAI;
    if (strcmp(s, "xml") == 0) return HOLA_TOOL_CALL_PARSER_XML;
    if (strcmp(s, "json") == 0) return HOLA_TOOL_CALL_PARSER_JSON;
    if (strcmp(s, "hermes") == 0) return HOLA_TOOL_CALL_PARSER_HERMES;
    if (strcmp(s, "qwen") == 0) return HOLA_TOOL_CALL_PARSER_QWEN;
    return HOLA_TOOL_CALL_PARSER_OPENAI;
}

static void parse_convergence_policy(cJSON *prof, hola_convergence_policy_t *out,
                                     bool *has_policy) {
    cJSON *conv = cJSON_GetObjectItemCaseSensitive(prof, "convergence");
    if (!cJSON_IsObject(conv)) return;
    if (has_policy) *has_policy = true;

    cJSON *mode = cJSON_GetObjectItemCaseSensitive(conv, "mode");
    if (cJSON_IsString(mode)) out->mode = parse_convergence_mode(mode->valuestring);

    cJSON *item;
#define SET_UINT(f, k) \
    item = cJSON_GetObjectItemCaseSensitive(conv, k); \
    if (cJSON_IsNumber(item)) out->f = (unsigned)item->valuedouble;
    SET_UINT(max_visible_tools, "max_visible_tools");
    SET_UINT(max_discovery_turns, "max_discovery_turns");
    SET_UINT(max_consecutive_readonly_turns, "max_consecutive_readonly_turns");
    SET_UINT(max_convergence_nudges, "max_convergence_nudges");
    SET_UINT(max_schema_repair_attempts, "max_schema_repair_attempts");
    SET_UINT(max_unrelated_paths, "max_unrelated_paths");
#undef SET_UINT

#define SET_BOOL(f, k) \
    item = cJSON_GetObjectItemCaseSensitive(conv, k); \
    if (cJSON_IsBool(item)) out->f = cJSON_IsTrue(item);
    SET_BOOL(phase_enforcement, "phase_enforcement");
    SET_BOOL(dynamic_tool_filtering, "dynamic_tool_filtering");
    SET_BOOL(stable_tool_selection, "stable_tool_selection");
    SET_BOOL(defer_mcp_tools, "defer_mcp_tools");
    SET_BOOL(auto_schema_repair, "auto_schema_repair");
    SET_BOOL(project_grounding, "project_grounding");
    SET_BOOL(include_project_manifest, "include_project_manifest");
    SET_BOOL(restrict_unrelated_paths, "restrict_unrelated_paths");
    SET_BOOL(prefer_task_effect_tools, "prefer_task_effect_tools");
    SET_BOOL(allow_all_tools_when_relevant, "allow_all_tools_when_relevant");
    SET_BOOL(require_completing_action, "require_completing_action");
#undef SET_BOOL

}

static void set_string(char **dst, const char *src) {
    free(*dst);
    *dst = src ? strdup(src) : NULL;
}

/* Environment controls are process/task-level overrides. Profiles provide
 * reusable defaults, but must not undo an explicit caller override. */
static void reapply_explicit_convergence_env(hola_agent_config_t *cfg) {
    const char *v = getenv("HOLA_REQUIRE_COMPLETING_ACTION");
    if (!cfg || !v || !*v) return;
    if (*v == '0' || *v == 'n' || *v == 'N' || *v == 'f' || *v == 'F')
        cfg->convergence_policy.require_completing_action = false;
    else if (*v == '1' || *v == 'y' || *v == 'Y' || *v == 't' || *v == 'T')
        cfg->convergence_policy.require_completing_action = true;
}


/* Built-in profiles (codex, claude) never read profiles.json, but users
 * still need somewhere to attach `workers` / `delegate` to them. If the
 * file has an entry with the same name, take just those fields from it. */
static void parse_delegation(cJSON *prof, hola_profile_t *out) {
    if (!cJSON_IsObject(prof) || !out) return;
    cJSON *w = cJSON_GetObjectItemCaseSensitive(prof, "workers");
    if (cJSON_IsArray(w)) {
        hola_str_array_free(out->workers);
        out->workers = json_string_array_dup(w);
    }
    const char *role = json_string(prof, "role");
    if (role) set_string(&out->role, role);
    cJSON *dl = cJSON_GetObjectItemCaseSensitive(prof, "delegate");
    if (cJSON_IsObject(dl)) {
        cJSON *mt2 = cJSON_GetObjectItemCaseSensitive(dl, "max_turns");
        if (cJSON_IsNumber(mt2)) out->delegate_max_turns = (unsigned)mt2->valuedouble;
        cJSON *mk = cJSON_GetObjectItemCaseSensitive(dl, "max_tokens");
        if (cJSON_IsNumber(mk)) out->delegate_max_tokens = (unsigned)mk->valuedouble;
        const char *dm = json_string(dl, "default_mode");
        if (dm) set_string(&out->delegate_default_mode, dm);
    }
}

static void merge_builtin_delegation(const char *name, const char *project_root, hola_profile_t *out) {
    char *project_path = project_profiles_path(project_root);
    char *user_path = default_profiles_path();
    cJSON *root = read_json_file(project_path, NULL);
    if (!root) root = read_json_file(user_path, NULL);
    free(project_path);
    free(user_path);
    if (!root) return;
    cJSON *profiles = cJSON_GetObjectItemCaseSensitive(root, "profiles");
    cJSON *prof = cJSON_IsObject(profiles) ? cJSON_GetObjectItemCaseSensitive(profiles, name) : NULL;
    if (!prof) prof = cJSON_GetObjectItemCaseSensitive(root, name);
    parse_delegation(prof, out);
    cJSON_Delete(root);
}

int hola_profile_load(const char *name, const char *project_root, hola_profile_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->convergence_policy = hola_convergence_policy_default();

    /* Built-in "codex" profile: read credentials from ~/.codex/auth.json.
     * `codex:<model>` selects and remembers a model for later `codex` runs. */
    const char *codex_model_override = NULL;
    if (name && strncmp(name, "codex:", 6) == 0 && name[6] && strcmp(name + 6, "help") != 0) {
        codex_model_override = name + 6;
    }
    if (name && (strcmp(name, "codex") == 0 || codex_model_override)) {
        hola_codex_auth_t auth;
        if (hola_codex_auth_load(&auth) != 0) {
            fprintf(stderr, "Error: codex profile requires ~/.codex/auth.json with a valid token.\n"
                            "       Run `codex` CLI to authenticate first.\n");
            return -1;
        }
        out->name = strdup("codex");
        out->provider_name = strdup("codex");
        out->api_mode = strdup("codex");
        if (codex_model_override) {
            out->model = strdup(codex_model_override);
            hola_codex_last_model_save(codex_model_override);
        } else {
            char *last_model = hola_codex_last_model_load();
            out->model = last_model ? last_model :
                (auth.model ? strdup(auth.model) : strdup("gpt-5.5"));
        }
        out->base_url = auth.base_url ? strdup(auth.base_url) : strdup("https://chatgpt.com/backend-api/codex");
        out->api_key = auth.access_token ? strdup(auth.access_token) : NULL;
        if (auth.account_id) {
            setenv("HOLA_CODEX_ACCOUNT_ID", auth.account_id, 1);
        }
        hola_codex_auth_free(&auth);
        merge_builtin_delegation("codex", project_root, out);
        return 0;
    }

    /* Built-in "claude" profile: use Anthropic Messages API credentials.
     * `claude:<model>` selects and remembers a model for later `claude` runs. */
    const char *claude_model_override = NULL;
    if (name && strncmp(name, "claude:", 7) == 0 && name[7] && strcmp(name + 7, "help") != 0) {
        claude_model_override = name + 7;
    }
    if (name && (strcmp(name, "claude") == 0 || claude_model_override)) {
        hola_claude_auth_t auth;
        if (hola_claude_auth_load(&auth) != 0) {
            fprintf(stderr, "Error: claude profile requires Anthropic credentials.\n"
                            "       Set ANTHROPIC_API_KEY, set ANTHROPIC_AUTH_TOKEN, or run `claude`/`claude auth login` first.\n");
            return -1;
        }
        out->name = strdup("claude");
        out->provider_name = strdup("anthropic");
        out->api_mode = strdup("anthropic");
        if (claude_model_override) {
            out->model = strdup(claude_model_override);
            hola_claude_last_model_save(claude_model_override);
        } else {
            out->model = auth.model ? strdup(auth.model) : strdup("sonnet");
        }
        out->base_url = auth.base_url ? strdup(auth.base_url) : strdup("https://api.anthropic.com/v1");
        if (auth.api_key && auth.uses_auth_token) {
            size_t len = strlen("auth-token:") + strlen(auth.api_key) + 1;
            out->api_key = malloc(len);
            if (out->api_key) snprintf(out->api_key, len, "auth-token:%s", auth.api_key);
        } else {
            out->api_key = auth.api_key ? strdup(auth.api_key) : NULL;
        }
        hola_claude_auth_free(&auth);
        merge_builtin_delegation("claude", project_root, out);
        return 0;
    }

    char *project_path = project_profiles_path(project_root);
    char *user_path = default_profiles_path();

    cJSON *root = NULL;
    const char *loaded_from = NULL;
    bool parse_failed = false;
    if (project_path) {
        root = read_json_file(project_path, &parse_failed);
        if (root) loaded_from = project_path;
    }
    if (!root && user_path) {
        root = read_json_file(user_path, &parse_failed);
        if (root) loaded_from = user_path;
    }
    free(project_path);
    free(user_path);
    if (!root) return parse_failed ? -2 : -1;

    const char *selected = name;
    if (!selected) {
        const char *def = json_string(root, "default");
        if (def) selected = def;
    }
    if (!selected) { cJSON_Delete(root); return -1; }

    cJSON *profiles = cJSON_GetObjectItemCaseSensitive(root, "profiles");
    cJSON *prof = NULL;
    if (cJSON_IsObject(profiles)) {
        prof = cJSON_GetObjectItemCaseSensitive(profiles, selected);
    }
    if (!prof && cJSON_IsObject(root)) {
        /* Allow top-level profile definitions as well. */
        prof = cJSON_GetObjectItemCaseSensitive(root, selected);
    }
    if (!prof || !cJSON_IsObject(prof)) {
        cJSON_Delete(root);
        return -1;
    }

    set_string(&out->name, selected);
    set_string(&out->model, json_string(prof, "model"));
    set_string(&out->provider_name, json_string(prof, "provider_name"));
    set_string(&out->base_url, json_string(prof, "base_url"));
    set_string(&out->api_key, json_string(prof, "api_key"));
    set_string(&out->api_mode, json_string(prof, "api_mode"));

    cJSON *mt = cJSON_GetObjectItemCaseSensitive(prof, "max_tokens");
    if (cJSON_IsNumber(mt)) {
        out->max_tokens = (unsigned)mt->valuedouble;
        out->has_max_tokens = true;
    }

    cJSON *temp = cJSON_GetObjectItemCaseSensitive(prof, "temperature");
    if (cJSON_IsNumber(temp)) {
        out->temperature = (float)temp->valuedouble;
        out->has_temperature = true;
    }

    cJSON *stream_timeout = cJSON_GetObjectItemCaseSensitive(prof, "stream_read_timeout");
    if (cJSON_IsNumber(stream_timeout) && stream_timeout->valuedouble > 0) {
        out->stream_read_timeout = (unsigned)stream_timeout->valuedouble;
        out->has_stream_read_timeout = true;
    }

    cJSON *use_hpl = cJSON_GetObjectItemCaseSensitive(prof, "use_hpl_prompt");
    if (cJSON_IsBool(use_hpl)) {
        out->use_hpl_prompt = cJSON_IsTrue(use_hpl);
        out->has_use_hpl_prompt = true;
    }
    out->enabled_toolsets = json_string_array_dup(
        cJSON_GetObjectItemCaseSensitive(prof, "enabled_toolsets"));
    out->disabled_toolsets = json_string_array_dup(
        cJSON_GetObjectItemCaseSensitive(prof, "disabled_toolsets"));

    cJSON *disable_think = cJSON_GetObjectItemCaseSensitive(prof, "disable_thinking");
    if (cJSON_IsBool(disable_think)) {
        out->disable_thinking = cJSON_IsTrue(disable_think);
        out->has_disable_thinking = true;
    }

    cJSON *rtb = cJSON_GetObjectItemCaseSensitive(prof, "request_token_budget");
    if (cJSON_IsNumber(rtb) && rtb->valuedouble >= 1000 && rtb->valuedouble <= 4000000)
        out->request_token_budget = (unsigned)rtb->valuedouble;

    cJSON *ctx_len = cJSON_GetObjectItemCaseSensitive(prof, "context_length");
    if (cJSON_IsNumber(ctx_len) && ctx_len->valuedouble >= 1024 &&
        ctx_len->valuedouble <= 100000000)
        out->context_length = (unsigned)ctx_len->valuedouble;

    cJSON *skip_ctx = cJSON_GetObjectItemCaseSensitive(prof, "skip_context_files");
    if (cJSON_IsBool(skip_ctx)) {
        out->skip_context_files = cJSON_IsTrue(skip_ctx);
        out->has_skip_context_files = true;
    }

    cJSON *loop = cJSON_GetObjectItemCaseSensitive(prof, "loop");
    if (cJSON_IsString(loop) && loop->valuestring)
        out->loop = strdup(loop->valuestring);
    cJSON *router = cJSON_GetObjectItemCaseSensitive(prof, "tool_router");
    if (cJSON_IsString(router) && router->valuestring && *router->valuestring)
        out->tool_router = strdup(router->valuestring);
    cJSON *rdirect = cJSON_GetObjectItemCaseSensitive(prof, "reasoning_direct");
    if (cJSON_IsString(rdirect) && rdirect->valuestring)
        out->reasoning_direct = strdup(rdirect->valuestring);

    cJSON *reasoning = cJSON_GetObjectItemCaseSensitive(prof, "reasoning_strength");
    if (cJSON_IsString(reasoning) && reasoning->valuestring)
        out->reasoning_strength = strdup(reasoning->valuestring);

    cJSON *l16 = cJSON_GetObjectItemCaseSensitive(prof, "local16g");
    if (cJSON_IsBool(l16)) {
        out->local16g = cJSON_IsTrue(l16);
        out->has_local16g = true;
    }
    cJSON *cc = cJSON_GetObjectItemCaseSensitive(prof, "cache_control");
    if (cJSON_IsBool(cc)) {
        out->cache_control = cJSON_IsTrue(cc);
        out->has_cache_control = true;
    }
    /* Model-specific request fields (top_p, chat_template_kwargs, enable_thinking,
     * provider routing, ...) that have no profile key of their own. */
    cJSON *xb = cJSON_GetObjectItemCaseSensitive(prof, "extra_body");
    if (cJSON_IsObject(xb)) {
        free(out->extra_body);
        out->extra_body = cJSON_PrintUnformatted(xb);
    }
    /* "rate_limit": {"requests_per_minute": 30, "max_wait_seconds": 300} */
    cJSON *rl = cJSON_GetObjectItemCaseSensitive(prof, "rate_limit");
    if (cJSON_IsObject(rl)) {
        cJSON *rpm = cJSON_GetObjectItemCaseSensitive(rl, "requests_per_minute");
        cJSON *mw = cJSON_GetObjectItemCaseSensitive(rl, "max_wait_seconds");
        if (cJSON_IsNumber(rpm) && rpm->valuedouble > 0) out->requests_per_minute = (unsigned)rpm->valuedouble;
        if (cJSON_IsNumber(mw) && mw->valuedouble > 0) out->rate_limit_max_wait_s = (unsigned)mw->valuedouble;
    }
    cJSON *pck = cJSON_GetObjectItemCaseSensitive(prof, "prompt_cache_key");
    if (cJSON_IsBool(pck)) {
        out->prompt_cache_key = cJSON_IsTrue(pck);
        out->has_prompt_cache_key = true;
    }

    parse_convergence_policy(prof, &out->convergence_policy,
                             &out->has_convergence_policy);

    cJSON *parser = cJSON_GetObjectItemCaseSensitive(prof, "tool_call_parser");
    if (cJSON_IsString(parser)) out->tool_call_parser = parse_tool_call_parser(parser->valuestring);

    parse_delegation(prof, out);

    cJSON_Delete(root);
    (void)loaded_from;
    return 0;
}

void hola_profile_apply_to_config(const hola_profile_t *p, hola_agent_config_t *cfg) {
    hola_profile_apply_to_config_ex(p, cfg, true);
}

void hola_profile_apply_to_config_ex(const hola_profile_t *p, hola_agent_config_t *cfg,
                                     bool export_env) {
    if (!p || !cfg) return;

    if (p->model) {
        free(cfg->model);
        cfg->model = strdup(p->model);
        if (export_env) setenv("HOLA_MODEL", p->model, 1);
    }
    if (p->base_url) {
        free(cfg->base_url);
        cfg->base_url = strdup(p->base_url);
        if (export_env) setenv("OPENAI_BASE_URL", p->base_url, 1);
    }
    if (p->api_key) {
        free(cfg->api_key);
        cfg->api_key = strdup(p->api_key);
        if (export_env) setenv("OPENAI_API_KEY", p->api_key, 1);
    }
    if (p->provider_name) {
        free(cfg->provider_name);
        cfg->provider_name = strdup(p->provider_name);
    }
    if (p->api_mode) {
        free(cfg->api_mode);
        cfg->api_mode = strdup(p->api_mode);
    }
    if (p->has_max_tokens) cfg->max_tokens = p->max_tokens;
    if (p->has_temperature) cfg->temperature = p->temperature;
    if (p->has_stream_read_timeout)
        cfg->stream_read_timeout = p->stream_read_timeout;
    if (p->has_use_hpl_prompt) cfg->use_hpl_prompt = p->use_hpl_prompt;
    if (p->enabled_toolsets) {
        if (cfg->enabled_toolsets) {
            for (char **ts = cfg->enabled_toolsets; *ts; ts++) free(*ts);
            free(cfg->enabled_toolsets);
        }
        cfg->enabled_toolsets = hola_str_array_dup((const char *const *)p->enabled_toolsets);
    }
    if (p->disabled_toolsets) {
        if (cfg->disabled_toolsets) {
            for (char **ts = cfg->disabled_toolsets; *ts; ts++) free(*ts);
            free(cfg->disabled_toolsets);
        }
        cfg->disabled_toolsets = hola_str_array_dup((const char *const *)p->disabled_toolsets);
    }
    if (p->has_skip_context_files) cfg->skip_context_files = p->skip_context_files;
    if (p->has_disable_thinking) cfg->disable_thinking = p->disable_thinking;
    if (p->has_prompt_cache_key) cfg->prompt_cache_key = p->prompt_cache_key;
    if (p->requests_per_minute) cfg->requests_per_minute = p->requests_per_minute;
    if (p->rate_limit_max_wait_s) cfg->rate_limit_max_wait_s = p->rate_limit_max_wait_s;
    if (p->extra_body) {
        free(cfg->extra_body);
        cfg->extra_body = strdup(p->extra_body);
    }
    if (p->context_length) cfg->context_length = p->context_length;
    if (p->request_token_budget) cfg->request_token_budget = p->request_token_budget;
    if (export_env) {
        if (p->reasoning_strength && !hola_reasoning_level_valid(p->reasoning_strength))
            fprintf(stderr, "hola: warning: unknown reasoning_strength \"%s\" in this profile; nothing is sent "
                    "(use none, minimal, low, medium, high, xhigh or max)\n", p->reasoning_strength);
        if (p->reasoning_direct && !hola_reasoning_level_valid(p->reasoning_direct))
            fprintf(stderr, "hola: warning: unknown reasoning_direct \"%s\" in this profile; minimal is used\n",
                    p->reasoning_direct);
        if (p->reasoning_strength)
            setenv("HOLA_REASONING_STRENGTH", p->reasoning_strength, 1);
        else
            unsetenv("HOLA_REASONING_STRENGTH");
        if (p->reasoning_direct)
            setenv("HOLA_REASONING_DIRECT", p->reasoning_direct, 1);
        else
            unsetenv("HOLA_REASONING_DIRECT");
        if (p->has_local16g)
            setenv("HOLA_LOCAL16G", p->local16g ? "1" : "0", 1);
        if (p->has_cache_control)
            setenv("HOLA_OPENAI_CACHE_CONTROL", p->cache_control ? "1" : "0", 1);
        else
            unsetenv("HOLA_OPENAI_CACHE_CONTROL");
    }
    /* A profile that does not mention convergence must not silently replace
     * process/project defaults. This is especially important for token-efficient
     * defaults configured before a provider profile is applied. */
    if (p->has_convergence_policy)
        cfg->convergence_policy = p->convergence_policy;
    reapply_explicit_convergence_env(cfg);
    cfg->tool_call_parser = p->tool_call_parser;

    if (p->workers) {
        if (cfg->workers) {
            for (char **w = cfg->workers; *w; w++) free(*w);
            free(cfg->workers);
        }
        cfg->workers = hola_str_array_dup((const char *const *)p->workers);
    }
    if (p->role) { free(cfg->agent_role); cfg->agent_role = strdup(p->role); }
    if (p->delegate_max_turns) cfg->delegate_max_turns = p->delegate_max_turns;
    if (p->delegate_max_tokens) cfg->delegate_max_tokens = p->delegate_max_tokens;
    if (p->delegate_default_mode) {
        free(cfg->delegate_default_mode);
        cfg->delegate_default_mode = strdup(p->delegate_default_mode);
    }
}

void hola_profile_free(hola_profile_t *p) {
    if (!p) return;
    free(p->name);
    free(p->model);
    free(p->provider_name);
    free(p->base_url);
    free(p->api_key);
    free(p->api_mode);
    free(p->reasoning_direct);
    free(p->loop);
    free(p->tool_router);
    free(p->reasoning_strength);
    free(p->extra_body);
    hola_str_array_free(p->enabled_toolsets);
    hola_str_array_free(p->disabled_toolsets);
    hola_str_array_free(p->workers);
    free(p->role);
    free(p->delegate_default_mode);
    memset(p, 0, sizeof(*p));
}

char **hola_profile_list(const char *project_root, const char **default_name) {
    if (default_name) *default_name = NULL;
    char *project_path = project_profiles_path(project_root);
    char *user_path = default_profiles_path();
    cJSON *root = read_json_file(project_path, NULL);
    if (!root) root = read_json_file(user_path, NULL);
    free(project_path);
    free(user_path);
    if (!root) return NULL;

    cJSON *profiles = cJSON_GetObjectItemCaseSensitive(root, "profiles");
    if (!cJSON_IsObject(profiles)) profiles = root;

    size_t count = 0;
    for (cJSON *it = profiles->child; it; it = it->next)
        if (cJSON_IsObject(it) && it->string) count++;

    /* The default name is stashed as an extra slot past the terminator so
     * it shares the array's lifetime. */
    char **names = calloc(count + 2, sizeof(char *));
    if (!names) { cJSON_Delete(root); return NULL; }
    size_t i = 0;
    for (cJSON *it = profiles->child; it; it = it->next)
        if (cJSON_IsObject(it) && it->string) names[i++] = strdup(it->string);
    names[i] = NULL;
    const char *def = json_string(root, "default");
    names[i + 1] = def ? strdup(def) : NULL;
    if (default_name) *default_name = names[i + 1];
    cJSON_Delete(root);
    return names;
}

char *hola_profile_decision_name(const char *project_root) {
    const char *env = getenv("HOLA_DECISION_PROFILE");
    if (env && *env) return strdup(env);
    char *project_path = project_profiles_path(project_root);
    char *user_path = default_profiles_path();
    cJSON *root = read_json_file(project_path, NULL);
    if (!root) root = read_json_file(user_path, NULL);
    free(project_path);
    free(user_path);
    const char *name = root ? json_string(root, "decision") : NULL;
    char *out = strdup(name && *name ? name : "qwen-decision");
    cJSON_Delete(root);
    return out;
}

void hola_profile_list_free(char **names) {
    if (!names) return;
    size_t i = 0;
    for (; names[i]; i++) free(names[i]);
    free(names[i + 1]);
    free(names);
}
