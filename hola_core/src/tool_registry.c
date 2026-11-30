/*
 * tool_registry.c — Self-registering tool registry.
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
 * tool_registry.c — Self-registering tool registry.
 */

#include "hola/tool_registry.h"
#include "hola/json_utils.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

hola_tool_registry_t g_hola_registry = {
    .lock = PTHREAD_RWLOCK_INITIALIZER,
    .head = NULL,
    .generation = 0
};

/* TTL cache for check_fn results */
#define CHECK_TTL_SECONDS 30.0
static pthread_mutex_t check_cache_lock = PTHREAD_MUTEX_INITIALIZER;

void hola_tool_registry_init(hola_tool_registry_t *reg) {
    pthread_rwlock_init(&reg->lock, NULL);
    reg->head = NULL;
    reg->generation = 0;
}

void hola_tool_registry_destroy(hola_tool_registry_t *reg) {
    if (!reg) return;
    hola_tool_entry_t *e = reg->head;
    while (e) {
        hola_tool_entry_t *next = e->next;
        hola_tool_entry_free(e);
        e = next;
    }
    reg->head = NULL;
    pthread_rwlock_destroy(&reg->lock);
}

int hola_tool_registry_register(hola_tool_registry_t *reg,
                                   const char *name,
                                   const char *toolset,
                                   const hola_tool_schema_t *schema,
                                   const hola_tool_metadata_t *metadata,
                                   hola_tool_handler_fn handler,
                                   hola_tool_check_fn check_fn,
                                   bool requires_env,
                                   const char *emoji,
                                   size_t max_result_size) {
    if (!reg || !name || !handler || !schema || !metadata) return -1;
    hola_tool_entry_t *e = calloc(1, sizeof(*e));
    if (!e) return -1;
    e->name = strdup(name);
    e->toolset = strdup(toolset ? toolset : "default");
    e->schema = hola_tool_schema_new(schema->name, schema->description, schema->parameters);
    e->metadata = *metadata;
    e->handler = handler;
    e->check_fn = check_fn;
    e->requires_env = requires_env;
    e->emoji = emoji ? strdup(emoji) : strdup("🔧");
    e->max_result_size_chars = max_result_size;

    if (!e->name || !e->toolset || !e->schema || !e->emoji) {
        free(e->name);
        free(e->toolset);
        hola_tool_schema_free(e->schema);
        free(e->emoji);
        free(e);
        return -1;
    }

    pthread_rwlock_wrlock(&reg->lock);
    /* The app may load both bundled and user copies of a plugin. Keep the
     * first registration so later copies cannot replace its handler or
     * consume additional slots in the model's visible-tool budget. */
    for (hola_tool_entry_t *existing = reg->head; existing; existing = existing->next) {
        if (strcmp(existing->name, name) == 0) {
            pthread_rwlock_unlock(&reg->lock);
            hola_tool_entry_free(e);
            return 0;
        }
    }
    e->next = reg->head;
    reg->head = e;
    reg->generation++;
    pthread_rwlock_unlock(&reg->lock);
    return 0;
}

void hola_tool_registry_deregister(hola_tool_registry_t *reg,
                                      const char *name) {
    if (!reg || !name) return;
    pthread_rwlock_wrlock(&reg->lock);
    hola_tool_entry_t **cur = &reg->head;
    while (*cur) {
        if (strcmp((*cur)->name, name) == 0) {
            hola_tool_entry_t *dead = *cur;
            *cur = dead->next;
            hola_tool_entry_free(dead);
            reg->generation++;
            break;
        }
        cur = &(*cur)->next;
    }
    pthread_rwlock_unlock(&reg->lock);
}

/* Some providers/models decorate a valid function name with a synthetic
 * namespace even though the OpenAI-style tool schema contains only the bare
 * registered name. Muse has been observed returning names such as
 * "default.mcp_binance_usdm_ticker_24h" after tool_search exposed the
 * canonical "mcp_binance_usdm_ticker_24h" name. Treat a small allow-list of
 * provider wrappers as transport decoration, never as fuzzy matching.
 *
 * Exact registered names are always checked first, so a real tool whose name
 * literally starts with one of these prefixes keeps its normal semantics. */
static const char *provider_namespace_suffix(const char *name) {
    static const char *prefixes[] = {
        "default.",
        "functions.",
        "function.",
        "tools.",
        "tool.",
        NULL
    };
    if (!name) return NULL;
    for (size_t i = 0; prefixes[i]; i++) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(name, prefixes[i], n) == 0 && name[n] != '\0')
            return name + n;
    }
    return name;
}

const hola_tool_entry_t *hola_tool_registry_lookup(
    hola_tool_registry_t *reg, const char *name) {
    if (!reg || !name) return NULL;
    pthread_rwlock_rdlock(&reg->lock);

    /* Exact match first: namespace normalization must never shadow a real
     * registered tool name. */
    hola_tool_entry_t *e = reg->head;
    while (e) {
        if (strcmp(e->name, name) == 0) {
            pthread_rwlock_unlock(&reg->lock);
            return e;
        }
        e = e->next;
    }

    /* Fall back only for known provider-added wrappers. This intentionally
     * does not perform arbitrary suffix/fuzzy matching: tool execution must
     * remain deterministic when external-write tools are present. */
    const char *canonical = provider_namespace_suffix(name);
    if (canonical != name) {
        e = reg->head;
        while (e) {
            if (strcmp(e->name, canonical) == 0) {
                pthread_rwlock_unlock(&reg->lock);
                return e;
            }
            e = e->next;
        }
    }

    pthread_rwlock_unlock(&reg->lock);
    return NULL;
}

static bool check_fn_cached(hola_tool_check_fn fn) {
    if (!fn) return true;
    double now = (double)time(NULL);
    pthread_mutex_lock(&check_cache_lock);
    /* Simple linear search — fine for small registries */
    /* In a real implementation we'd use a hash table */
    pthread_mutex_unlock(&check_cache_lock);
    (void)now;
    /* Skip cache for simplicity; just call directly */
    return fn();
}

cJSON *hola_tool_registry_build_tools(hola_tool_registry_t *reg) {
    cJSON *arr = cJSON_CreateArray();
    pthread_rwlock_rdlock(&reg->lock);
    hola_tool_entry_t *e = reg->head;
    while (e) {
        bool ok = true;
        if (e->check_fn) ok = check_fn_cached(e->check_fn);
        if (ok) {
            cJSON *j = hola_tool_schema_to_json(e->schema);
            /* Preserve toolset metadata for filtering and UIs */
            cJSON_AddStringToObject(j, "x-toolset", e->toolset ? e->toolset : "default");
            /* Apply dynamic overrides */
            if (e->dynamic_schema_overrides) {
                cJSON *overrides = e->dynamic_schema_overrides();
                if (overrides) {
                    cJSON *func = cJSON_GetObjectItemCaseSensitive(j, "function");
                    if (func) {
                        cJSON *desc = cJSON_GetObjectItemCaseSensitive(overrides, "description");
                        if (desc && cJSON_IsString(desc))
                            cJSON_ReplaceItemInObject(func, "description", cJSON_Duplicate(desc, 1));
                    }
                    cJSON_Delete(overrides);
                }
            }
            cJSON_AddItemToArray(arr, j);
        }
        e = e->next;
    }
    pthread_rwlock_unlock(&reg->lock);
    return arr;
}

/* Toolset match: exact, or a list entry names the family of a namespaced
 * toolset ("mcp" matches "mcp:binance"). */
static bool string_in_list(const char *s, const char **list) {
    if (!s || !list) return false;
    for (const char **p = list; *p; p++) {
        size_t n = strlen(*p);
        if (strncmp(s, *p, n) == 0 && (s[n] == '\0' || s[n] == ':')) return true;
    }
    return false;
}

bool hola_toolset_allowed(const char *toolset,
                          const char **enabled_toolsets,
                          const char **disabled_toolsets) {
    if (!toolset) toolset = "default";
    if (disabled_toolsets && string_in_list(toolset, disabled_toolsets)) return false;
    if (enabled_toolsets && !string_in_list(toolset, enabled_toolsets)) return false;
    return true;
}

cJSON *hola_tool_registry_build_tools_filtered(
    hola_tool_registry_t *reg,
    const char **enabled_toolsets,
    const char **disabled_toolsets) {
    cJSON *all = hola_tool_registry_build_tools(reg);
    if (!enabled_toolsets && !disabled_toolsets) return all;

    cJSON *filtered = cJSON_CreateArray();
    cJSON *item;
    cJSON_ArrayForEach(item, all) {
        cJSON *ts = cJSON_GetObjectItemCaseSensitive(item, "x-toolset");
        const char *toolset = cJSON_IsString(ts) ? ts->valuestring : "default";

        if (!hola_toolset_allowed(toolset, enabled_toolsets, disabled_toolsets))
            continue;

        cJSON_AddItemToArray(filtered, cJSON_Duplicate(item, 1));
    }
    cJSON_Delete(all);
    return filtered;
}

size_t hola_tool_registry_count(hola_tool_registry_t *reg) {
    size_t n = 0;
    pthread_rwlock_rdlock(&reg->lock);
    hola_tool_entry_t *e = reg->head;
    while (e) { n++; e = e->next; }
    pthread_rwlock_unlock(&reg->lock);
    return n;
}

hola_tool_entry_t **hola_tool_registry_snapshot(
    hola_tool_registry_t *reg, size_t *out_count) {
    size_t n = hola_tool_registry_count(reg);
    hola_tool_entry_t **snap = calloc(n + 1, sizeof(*snap));
    pthread_rwlock_rdlock(&reg->lock);
    size_t i = 0;
    hola_tool_entry_t *e = reg->head;
    while (e && i < n) {
        snap[i++] = e;
        e = e->next;
    }
    pthread_rwlock_unlock(&reg->lock);
    if (out_count) *out_count = n;
    return snap;
}

void hola_tool_registry_snapshot_free(hola_tool_entry_t **snap) {
    free(snap);
}

/* Some tools accept a synonym for a required parameter internally (e.g.
 * tool_edit_file()/tool_search_replace() both take either old_string/
 * new_string or search/replace via arg_str()) - but that fallback lives
 * inside the tool's own C function, which schema validation runs before
 * ever reaching. Without this table, a call using the accepted synonym
 * gets rejected here as "missing" before the tool gets a chance to
 * accept it, making the tool-level alias silently dead code. Keep this
 * table in sync with any tool that does its own arg_str()-style
 * fallback. */
static const char *required_param_alias(const char *tool_name, const char *param) {
    if (strcmp(tool_name, "edit_file") == 0) {
        if (strcmp(param, "old_string") == 0) return "search";
        if (strcmp(param, "new_string") == 0) return "replace";
    } else if (strcmp(tool_name, "search_replace") == 0) {
        if (strcmp(param, "search") == 0) return "old_string";
        if (strcmp(param, "replace") == 0) return "new_string";
    }
    return NULL;
}

static bool has_param(const cJSON *arguments, const char *key) {
    cJSON *val = cJSON_GetObjectItemCaseSensitive(arguments, key);
    return val && !cJSON_IsNull(val);
}

/* MCP tools: the server's JSON Schema is the only contract we get, so the
 * supplied arguments are checked against it before dispatch. Only the subset
 * below is understood. Any other construct (oneOf, anyOf, $ref, a missing
 * type, an unknown type name) accepts the value, so a schema we misread
 * can never block a valid call. */

/* Compact JSON of `v` into `buf`; a longer value is cut and ends in "...". */
static void json_compact(const cJSON *v, char *buf, size_t cap) {
    char *s = cJSON_PrintUnformatted(v);
    if (!s) {
        buf[0] = '\0';
        return;
    }
    size_t len = strlen(s);
    if (len < cap) {
        memcpy(buf, s, len + 1);
    } else {
        memcpy(buf, s, cap - 4);
        memcpy(buf + cap - 4, "...", 4);
    }
    free(s);
}

/* Append to a bounded buffer, silently stopping at capacity. */
static void buf_add(char *buf, size_t cap, const char *s) {
    size_t len = strlen(buf);
    if (len + 1 >= cap) return;
    snprintf(buf + len, cap - len, "%s", s);
}

static const char *json_kind(const cJSON *v) {
    if (cJSON_IsNull(v)) return "null";
    if (cJSON_IsBool(v)) return "boolean";
    if (cJSON_IsNumber(v)) return "number";
    if (cJSON_IsString(v)) return "string";
    if (cJSON_IsArray(v)) return "array";
    return "object";
}

static bool json_type_is(const cJSON *v, const char *type) {
    if (strcmp(type, "null") == 0) return cJSON_IsNull(v);
    if (strcmp(type, "string") == 0) return cJSON_IsString(v);
    if (strcmp(type, "boolean") == 0) return cJSON_IsBool(v);
    if (strcmp(type, "array") == 0) return cJSON_IsArray(v);
    if (strcmp(type, "object") == 0) return cJSON_IsObject(v);
    if (strcmp(type, "number") == 0) return cJSON_IsNumber(v);
    if (strcmp(type, "integer") == 0) {
        if (!cJSON_IsNumber(v) || v->valuedouble != v->valuedouble) return false;
        /* Doubles at or beyond 2^53 are always integer-valued. */
        double d = v->valuedouble;
        if (d >= 9007199254740992.0 || d <= -9007199254740992.0) return true;
        return d == (double)(long long)d;
    }
    return true; /* unknown type name: accept */
}

/* `type` is a type name or an array of names; a value passes if any matches. */
static bool json_matches_type(const cJSON *v, const cJSON *type) {
    if (cJSON_IsString(type)) return json_type_is(v, type->valuestring);
    if (cJSON_IsArray(type)) {
        bool saw_name = false;
        const cJSON *t;
        cJSON_ArrayForEach(t, type) {
            if (!cJSON_IsString(t)) continue;
            saw_name = true;
            if (json_type_is(v, t->valuestring)) return true;
        }
        return !saw_name;
    }
    return true;
}

static bool mcp_arg_violates(const cJSON *prop, const cJSON *val,
                             char *why, size_t cap);

/* A branch of anyOf/oneOf is simple when it has a type (name or list of
 * names) and uses only keys we check or ignore. Anything else ($ref, const,
 * patterns, nested combinators, no type) makes the branch opaque. */
static bool mcp_branch_is_simple(const cJSON *b) {
    static const char *const allowed[] = {
        "type", "enum", "minimum", "maximum", "items", "properties",
        "additionalProperties", "description", "title", "default", "format",
        NULL
    };
    if (!cJSON_IsObject(b)) return false;
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(b, "type");
    if (cJSON_IsArray(type)) {
        if (!type->child) return false;
        const cJSON *t;
        cJSON_ArrayForEach(t, type) {
            if (!cJSON_IsString(t)) return false;
        }
    } else if (!cJSON_IsString(type)) {
        return false;
    }
    const cJSON *key;
    for (key = b->child; key; key = key->next) {
        if (!key->string) return false;
        bool known = false;
        for (size_t i = 0; allowed[i]; i++) {
            if (strcmp(key->string, allowed[i]) == 0) {
                known = true;
                break;
            }
        }
        if (!known) return false;
    }
    return true;
}

/* anyOf/oneOf: `val` passes when at least one branch accepts it. If any
 * branch is opaque the value is accepted. A missing or empty array is
 * ignored. Returns true (with `why` set) only when every branch rejects. */
static bool mcp_combinator_violates(const cJSON *arr, const cJSON *val,
                                    char *why, size_t cap) {
    if (!cJSON_IsArray(arr) || !arr->child) return false;
    const cJSON *b;
    cJSON_ArrayForEach(b, arr) {
        if (!mcp_branch_is_simple(b)) return false;
    }
    cJSON_ArrayForEach(b, arr) {
        char scratch[512];
        if (!mcp_arg_violates(b, val, scratch, sizeof scratch)) return false;
    }

    /* Describe each branch: its enum list when it has one, else its type. */
    char got[128], list[256] = "";
    json_compact(val, got, sizeof got);
    cJSON_ArrayForEach(b, arr) {
        char part[128];
        const cJSON *enm = cJSON_GetObjectItemCaseSensitive(b, "enum");
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(b, "type");
        if (cJSON_IsArray(enm)) {
            json_compact(enm, part, sizeof part);
        } else if (cJSON_IsString(type)) {
            snprintf(part, sizeof part, "%s", type->valuestring);
        } else {
            json_compact(type, part, sizeof part);
        }
        if (list[0]) buf_add(list, sizeof list, " | ");
        buf_add(list, sizeof list, part);
    }
    snprintf(why, cap, "must match one of: %s (got %s %s)",
             list, json_kind(val), got);
    return true;
}

/* Returns true when `val` breaks one of the understood constraints of
 * property schema `prop`, writing the first failing reason into `why`. */
static bool mcp_arg_violates(const cJSON *prop, const cJSON *val,
                             char *why, size_t cap) {
    if (!cJSON_IsObject(prop)) return false;
    char got[128], lim[64];
    json_compact(val, got, sizeof got);

    if (mcp_combinator_violates(
            cJSON_GetObjectItemCaseSensitive(prop, "anyOf"), val, why, cap))
        return true;
    if (mcp_combinator_violates(
            cJSON_GetObjectItemCaseSensitive(prop, "oneOf"), val, why, cap))
        return true;

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(prop, "type");
    if (type && !json_matches_type(val, type)) {
        if (cJSON_IsString(type)) {
            snprintf(why, cap, "must be %s (got %s %s)",
                     type->valuestring, json_kind(val), got);
        } else {
            json_compact(type, lim, sizeof lim);
            snprintf(why, cap, "must be one of %s (got %s %s)",
                     lim, json_kind(val), got);
        }
        return true;
    }

    const cJSON *enm = cJSON_GetObjectItemCaseSensitive(prop, "enum");
    if (cJSON_IsArray(enm) && enm->child) {
        bool found = false;
        char list[256] = "";
        const cJSON *opt;
        cJSON_ArrayForEach(opt, enm) {
            if (cJSON_Compare(opt, val, true)) found = true;
            json_compact(opt, lim, sizeof lim);
            if (list[0]) buf_add(list, sizeof list, ", ");
            buf_add(list, sizeof list, lim);
        }
        if (!found) {
            snprintf(why, cap, "must be one of %s (got %s)", list, got);
            return true;
        }
    }

    if (cJSON_IsNumber(val)) {
        const cJSON *min = cJSON_GetObjectItemCaseSensitive(prop, "minimum");
        if (cJSON_IsNumber(min) && val->valuedouble < min->valuedouble) {
            json_compact(min, lim, sizeof lim);
            snprintf(why, cap, "must be >= %s (got %s)", lim, got);
            return true;
        }
        const cJSON *max = cJSON_GetObjectItemCaseSensitive(prop, "maximum");
        if (cJSON_IsNumber(max) && val->valuedouble > max->valuedouble) {
            json_compact(max, lim, sizeof lim);
            snprintf(why, cap, "must be <= %s (got %s)", lim, got);
            return true;
        }
    }
    return false;
}

/* Checks every supplied argument of an MCP tool against its schema and
 * reports all violations in one message. Returns NULL when none. */
static char *validate_mcp_args(const hola_tool_entry_t *e, const cJSON *params,
                               const cJSON *arguments) {
    if (!e->toolset || strncmp(e->toolset, "mcp:", 4) != 0) return NULL;

    cJSON *props = cJSON_GetObjectItemCaseSensitive(params, "properties");
    bool closed = cJSON_IsFalse(
        cJSON_GetObjectItemCaseSensitive(params, "additionalProperties"));

    char problems[768] = "";
    cJSON *offending = cJSON_CreateObject();
    const cJSON *arg;
    cJSON_ArrayForEach(arg, arguments) {
        /* JSON null means "not supplied" here, as has_param() treats it. */
        if (!arg->string || cJSON_IsNull(arg)) continue;
        const char *key = arg->string;
        cJSON *prop = props ? cJSON_GetObjectItemCaseSensitive(props, key) : NULL;

        char piece[600];
        if (!prop) {
            if (!closed) continue;
            snprintf(piece, sizeof piece,
                     "parameter '%s' is not in the tool's schema", key);
        } else {
            char why[512];
            if (!mcp_arg_violates(prop, arg, why, sizeof why)) continue;
            snprintf(piece, sizeof piece, "parameter '%s' %s", key, why);
            if (!cJSON_GetObjectItemCaseSensitive(offending, key))
                cJSON_AddItemReferenceToObject(offending, key, prop);
        }
        if (problems[0]) buf_add(problems, sizeof problems, "; ");
        buf_add(problems, sizeof problems, piece);
    }

    if (!problems[0]) {
        cJSON_Delete(offending);
        return NULL;
    }

    /* Show only the offending properties' schemas. For an unknown key there
     * is none, so show the whole property list instead. */
    cJSON *shown = cJSON_GetArraySize(offending) > 0 ? offending : props;
    char schema_txt[608] = "{}";
    if (shown) json_compact(shown, schema_txt, 601);
    cJSON_Delete(offending);

    char buf[2048];
    snprintf(buf, sizeof(buf),
             "Tool call invalid for '%s': %s. Parameter schema: %s "
             "Fix these values and call the tool again.",
             e->name, problems, schema_txt);
    return strdup(buf);
}

char *hola_tool_registry_validate_args(hola_tool_registry_t *reg,
                                         const char *name,
                                         const cJSON *arguments) {
    const hola_tool_entry_t *e = hola_tool_registry_lookup(reg, name);
    if (!e) return strdup("Tool not found");
    if (!arguments) return strdup("Tool arguments object is missing");

    cJSON *params = e->schema ? e->schema->parameters : NULL;
    if (!params) return NULL;

    cJSON *required = cJSON_GetObjectItemCaseSensitive(params, "required");
    if (!cJSON_IsArray(required)) return validate_mcp_args(e, params, arguments);

    /* Collect every still-missing required param (after alias check) in
     * one pass, so the model gets the complete picture in one message
     * instead of discovering missing fields one failed call at a time. */
    char missing[512] = {0};
    size_t missing_len = 0;
    cJSON *req;
    cJSON_ArrayForEach(req, required) {
        if (!cJSON_IsString(req)) continue;
        const char *key = req->valuestring;
        if (has_param(arguments, key)) continue;
        const char *alias = required_param_alias(e->name, key);
        if (alias && has_param(arguments, alias)) continue;

        int n = alias
            ? snprintf(missing + missing_len, sizeof(missing) - missing_len,
                       "%s'%s' (or '%s')", missing_len ? ", " : "", key, alias)
            : snprintf(missing + missing_len, sizeof(missing) - missing_len,
                       "%s'%s'", missing_len ? ", " : "", key);
        if (n > 0 && (size_t)n < sizeof(missing) - missing_len)
            missing_len += (size_t)n;
    }

    if (missing_len == 0) return validate_mcp_args(e, params, arguments);

    /* Sized well past GCC's own worst-case estimate for this snprintf (it
     * computed ~770 bytes against a 768-byte buffer with -Wformat-truncation
     * on GCC 9 - close enough to trip -Werror on the Ubuntu 20.04 release
     * build even though `missing` (max 511) can
     * never actually combine with the literal text past ~700 bytes; GCC
     * can't bound `name`'s length so it assumes worst case). Bump well
     * clear of that margin rather than fight the analysis further. */
    char buf[1536];
    snprintf(buf, sizeof(buf),
             "Tool call invalid for '%s': missing required parameter %s. "
             "Provide every required value in this single call and call the tool again "
             "with the exact parameter names shown.",
             e->name, missing);
    return strdup(buf);
}

hola_tool_result_t *hola_tool_registry_dispatch(hola_tool_registry_t *reg,
                                                   const char *name,
                                                   const cJSON *arguments,
                                                   const char *task_id,
                                                   void *userdata,
                                                   char **error_msg) {
    const hola_tool_entry_t *e = hola_tool_registry_lookup(reg, name);
    if (!e) {
        if (error_msg) {
            char buf[256];
            snprintf(buf, sizeof(buf), "Tool '%s' not found", name);
            *error_msg = strdup(buf);
        }
        return NULL;
    }
    if (e->check_fn && !check_fn_cached(e->check_fn)) {
        if (error_msg) {
            char buf[256];
            snprintf(buf, sizeof(buf), "Tool '%s' is unavailable", e->name);
            *error_msg = strdup(buf);
        }
        return NULL;
    }
    /* Always pass the registry's canonical name to the handler. This matters
     * for MCP dispatch, whose binding table is keyed by the canonical name;
     * passing a provider-decorated alias would make lookup succeed here and
     * then fail one layer later inside the MCP plugin. */
    hola_tool_result_t *result = e->handler(e->name, arguments, task_id, userdata);
    if (result && result->content && e->max_result_size_chars > 0) {
        size_t len = strlen(result->content);
        if (len > e->max_result_size_chars) {
            char *trunc = realloc(result->content, e->max_result_size_chars + 64);
            if (trunc) {
                result->content = trunc;
                result->content[hola_utf8_sanitize(trunc, len, e->max_result_size_chars,
                                                   HOLA_UTF_FLOOR)] = '\0';
                strcat(result->content, "\n\n[...output truncated...]");
            }
        }
    }
    return result;
}

void hola_tool_registry_invalidate_check_cache(void) {
    /* no-op for now */
}
