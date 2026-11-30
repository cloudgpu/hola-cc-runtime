/*
 * plugin.c — basic file and execution tools for the coder agent.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/hola.h"
#include "hola/json_utils.h"
#include "hola/user_input.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>
#include <time.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include "hola/fs.h"
#include "hola/env.h"

static bool check_always(void) { return true; }

#define META_READ \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_READ, HOLA_TOOL_RISK_LOW, false, false, false)

#define META_PROJECT_WRITE \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_PROJECT_WRITE, HOLA_TOOL_RISK_MEDIUM, true, true, true)

#define META_SHELL_EXEC \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_SHELL_EXEC, HOLA_TOOL_RISK_MEDIUM, true, false, false)

#define META_MONITOR \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_READ, HOLA_TOOL_RISK_LOW, true, false, false)

#define META_PLAN_READ \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_READ, HOLA_TOOL_RISK_LOW, false, false, false)

#define META_PLAN_WRITE \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_PLAN_WRITE, HOLA_TOOL_RISK_LOW, true, false, false)

/* Bounded append: never write past cap and never let off exceed cap,
 * so subsequent cap - off calculations stay safe. */
static size_t appendf(char *out, size_t cap, size_t off, const char *fmt, ...) {
    if (off >= cap) return off;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + off, cap - off, fmt, ap);
    va_end(ap);
    if (n > 0) off += (size_t)n;
    if (off > cap) off = cap;
    return off;
}

/* ------------------------------------------------------------------ */
/* Environment-backed safety options                                  */
/* ------------------------------------------------------------------ */

static hola_command_options_t coder_command_options(hola_command_risk_t risk) {
    hola_command_options_t opt = hola_command_options_default();
    opt.risk = risk;
    opt.block_dangerous = hola_env_bool("HOLA_BLOCK_DANGEROUS", true);
    opt.require_approval = hola_env_bool("HOLA_REQUIRE_APPROVAL", false);
    opt.timeout_ms = hola_env_uint_range("HOLA_COMMAND_TIMEOUT_MS", 30u * 60u * 1000u, 0u, UINT_MAX);
    opt.max_output_bytes = hola_env_uint_range("HOLA_COMMAND_MAX_OUTPUT_BYTES", 128 * 1024, 0u, UINT_MAX);
    return opt;
}

/* ------------------------------------------------------------------ */
/* Path safety helpers                                                */
/* ------------------------------------------------------------------ */

static bool path_confinement_enabled(void) {
    return hola_env_bool("HOLA_CONFINE_TO_PROJECT_ROOT", true);
}

static char *get_project_root(void) {
    const char *env_root = getenv("HOLA_PROJECT_ROOT");
    if (env_root && *env_root) return strdup(env_root);
    char root[PATH_MAX];
    if (hola_path_find_project_root(NULL, root, sizeof(root)) == 0) return strdup(root);
    return NULL;
}

/* Read-only exploration may legitimately cross the repo boundary when the
 * user names an input directory such as ~/screenshots. Writes remain confined.
 * Set HOLA_CONFINE_READS_TO_PROJECT_ROOT=1 to restore strict read confinement.
 * The .git directory remains protected in either mode. */
static bool read_path_confinement_enabled(void) {
    return hola_env_bool("HOLA_CONFINE_READS_TO_PROJECT_ROOT", false);
}

static char *safe_path_message(const char *path, bool write_access) {
    char *rootp = NULL;

    if (path_confinement_enabled() &&
        (write_access || read_path_confinement_enabled())) {
        rootp = get_project_root();
        /* If confinement is on but we can't find a project root, fall back
         * to the current working directory so we still confine to *something*. */
        if (!rootp) {
            char cwd[PATH_MAX];
            if (getcwd(cwd, sizeof(cwd))) rootp = strdup(cwd);
        }
    }

    char err[512];
    if (!hola_path_is_safe(path, rootp, err, sizeof(err))) {
        char *msg = malloc(strlen(err) + strlen(path) + 32);
        sprintf(msg, "Path safety error for '%s': %s", path, err);
        free(rootp);
        return msg;
    }
    free(rootp);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Snapshot helpers                                                   */
/* ------------------------------------------------------------------ */

static char *snapshot_take_file(const char *project_root, const char *action,
                                const char *path, const char *diff) {
    hola_snapshot_options_t opt = {0};
    opt.project_root = project_root;
    opt.action = action;
    opt.diff = diff;
    return hola_snapshot_take(&opt, &path, 1);
}

/* ------------------------------------------------------------------ */
/* File helpers                                                       */
/* ------------------------------------------------------------------ */

static char *read_file_or_empty(const char *path) {
    char *c = hola_read_file(path, 0, NULL);
    return c ? c : strdup("");
}

static bool write_file(const char *path, const char *data, size_t len,
                       char *errbuf, size_t errbuf_sz) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        if (errbuf) snprintf(errbuf, errbuf_sz, "%s", strerror(errno));
        return false;
    }
    size_t w = fwrite(data, 1, len, f);
    if (w != len && errbuf) snprintf(errbuf, errbuf_sz, "short write (%zu of %zu bytes)", w, len);
    fclose(f);
    return w == len;
}

/* Reject directory paths early for write-type tools, with an actionable
 * message - fopen(dir, "wb") fails with EISDIR and no useful diagnostic
 * otherwise, and a model that guesses a project directory instead of a
 * specific file inside it needs to be told exactly what's wrong rather
 * than seeing an opaque "failed to write file". Only rejects existing
 * directories; a nonexistent path (new file) passes through untouched.
 * `tool_name` tailors the recovery hint: apply_patch/write_file are how
 * a brand-new file actually gets created (edit_file/search_replace need
 * existing content to match against, so they can't create one). */
static char *check_not_directory(const char *path, const char *tool_name) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return NULL;

    bool can_create = strcmp(tool_name, "apply_patch") == 0 ||
                       strcmp(tool_name, "write_file") == 0;
    const char *hint = can_create
        ? "To create a new file inside it, call write_file with the exact new "
          "file path (e.g. 'plan/master.md'), not the directory itself. Use "
          "run_command with 'mkdir -p <dir>' first if the directory doesn't exist yet."
        : "Specify the exact existing file to edit inside it (use list_dir "
          "first if you're not sure which file, or write_file to create a new one).";
    size_t need = strlen(path) + strlen(hint) + 48;
    char *msg = malloc(need);
    if (msg) snprintf(msg, need, "Error: '%s' is a directory, not a file. %s", path, hint);
    return msg;
}

/* Keep edit confirmations small. The assistant message immediately before a
 * write_file call already contains the complete new file, so echoing a large
 * creation diff back into history duplicates thousands of prompt tokens and
 * makes local models re-evaluate them on the next turn. Small diffs remain
 * useful for precise edits; large ones can be inspected explicitly. */
#define EDIT_RESULT_DIFF_LIMIT 2048

static hola_tool_result_t *format_edit_result(const char *path, const char *snapshot_id,
                                              const char *diff, bool ok, const char *err) {
    size_t diff_len = diff ? strlen(diff) : 0;
    bool include_diff = diff_len > 0 && diff_len <= EDIT_RESULT_DIFF_LIMIT;
    size_t cap = 1024 + (include_diff ? diff_len : 0) + (err ? strlen(err) : 0);
    char *out = malloc(cap);
    if (ok) {
        if (include_diff) {
            snprintf(out, cap,
                     "Successfully updated %s\n"
                     "Snapshot: %s\n"
                     "Diff:\n%s",
                     path, snapshot_id ? snapshot_id : "none", diff);
        } else if (diff_len > 0) {
            snprintf(out, cap,
                     "Successfully updated %s\n"
                     "Snapshot: %s\n"
                     "Diff omitted (%zu bytes; exceeds %d-byte tool-result limit). "
                     "Use read_file or git_diff if inspection is needed.",
                     path, snapshot_id ? snapshot_id : "none", diff_len,
                     EDIT_RESULT_DIFF_LIMIT);
        } else {
            snprintf(out, cap,
                     "Successfully updated %s\n"
                     "Snapshot: %s\n"
                     "(no diff generated)",
                     path, snapshot_id ? snapshot_id : "none");
        }
    } else {
        snprintf(out, cap, "Failed to update %s: %s", path, err ? err : "unknown error");
    }
    hola_tool_result_t *res = ok
        ? hola_tool_result_new_success(out)
        : hola_tool_result_new_error(out, 0);
    free(out);
    return res;
}

/* ------------------------------------------------------------------ */
/* Tools                                                              */
/* ------------------------------------------------------------------ */

/* hola-coder's own session state (.hola/, hola-coder.db and its -shm/-wal
 * companions) lives in the project directory alongside real project files,
 * so it shows up in every list_dir call unless filtered - pure noise that
 * eats context budget and never has a legitimate reason to be part of the
 * agent's view of the project. */
static bool is_hola_internal_entry(const char *entry_name) {
    if (strcmp(entry_name, ".hola") == 0) return true;
    return strncmp(entry_name, "hola-coder.db", 13) == 0;
}

static hola_tool_result_t *tool_list_dir(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj = cJSON_GetObjectItemCaseSensitive(args, "path");
    const cJSON *recur = cJSON_GetObjectItemCaseSensitive(args, "recursive");
    const char *path = cJSON_IsString(pathj) ? pathj->valuestring : ".";
    bool recursive = cJSON_IsTrue(recur);

    char *err = safe_path_message(path, false);
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }

    DIR *d = opendir(path);
    if (!d) {
        char err2[256];
        snprintf(err2, sizeof(err2), "Error: cannot open directory '%s': %s", path, strerror(errno));
        return hola_tool_result_new_error(err2, 0);
    }
    size_t cap = 4096 + strlen(path);
    char *out = malloc(cap);
    size_t off = 0;
    off = appendf(out, cap, off, "Directory listing for %s:\n", path);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (is_hola_internal_entry(ent->d_name)) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        const char *type = S_ISDIR(st.st_mode) ? "dir" : "file";
        off = appendf(out, cap, off, "  [%s] %s\n", type, ent->d_name);
        if (recursive && S_ISDIR(st.st_mode) && off < cap - 512) {
            DIR *sub = opendir(full);
            if (sub) {
                struct dirent *subent;
                while ((subent = readdir(sub)) != NULL && off < cap - 256) {
                    if (strcmp(subent->d_name, ".") == 0 || strcmp(subent->d_name, "..") == 0) continue;
                    if (is_hola_internal_entry(subent->d_name)) continue;
                    off = appendf(out, cap, off, "    %s/%s\n", ent->d_name, subent->d_name);
                }
                closedir(sub);
            }
        }
        if (off > cap - 256) {
            off = appendf(out, cap, off, "  ... (truncated)\n");
            break;
        }
    }
    closedir(d);
    hola_tool_result_t *res = hola_tool_result_new_success(out);
    free(out);
    return res;
}

static hola_tool_result_t *tool_read_file(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj = cJSON_GetObjectItemCaseSensitive(args, "path");
    if (!cJSON_IsString(pathj)) return hola_tool_result_new_error("Error: 'path' string required", 0);
    const char *path = pathj->valuestring;
    const char *fields[] = { "offset", "limit", "max_bytes", "byte_offset" };
    size_t values[] = { 1, 200, 8192, 0 };
    for (size_t i = 0; i < 4; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, fields[i]);
        if (!v) continue;
        double min = i == 3 ? 0 : 1;
        if (!cJSON_IsNumber(v) || !(v->valuedouble >= min) ||
            v->valuedouble > INT_MAX || v->valuedouble != (double)(size_t)v->valuedouble)
            return hola_tool_result_new_error("offset, limit and max_bytes must be positive integers; byte_offset must be non-negative", 0);
        values[i] = (size_t)v->valuedouble;
    }
    bool bytes_requested = cJSON_HasObjectItem(args, "byte_offset");
    if (bytes_requested && cJSON_HasObjectItem(args, "offset")) {
        /* Strict-schema APIs (Responses, Codex) make the model fill every field,
         * so both arrive with their defaults. Only a real value in both is a
         * conflict: byte_offset 0 means line mode, offset 1 means byte mode. */
        if (values[3] == 0) bytes_requested = false;
        else if (values[0] != 1)
            return hola_tool_result_new_error(
                "Use offset or byte_offset, not both: send byte_offset alone to continue "
                "a long line, or offset alone to read from a line", 0);
    }

    char *err = safe_path_message(path, false);
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }
    if (hola_path_is_binary(path)) {
        hola_agent_t *agent = (hola_agent_t *)userdata;
        char *mime = NULL, *b64 = NULL;
        char load_err[256];
        if (agent && hola_image_load_file(path, &mime, &b64, load_err, sizeof(load_err)) == 0) {
            const hola_agent_config_t *cfg = hola_agent_config(agent);
            hola_provider_capabilities_t caps;
            hola_provider_capabilities_by_model(cfg ? cfg->provider_name : NULL,
                                               cfg ? cfg->model : NULL, &caps);
            if (caps.supports_vision && hola_agent_queue_image(agent, mime, b64) == 0) {
                struct stat img_st;
                long img_bytes = (stat(path, &img_st) == 0) ? (long)img_st.st_size : 0;
                size_t cap = strlen(path) + strlen(mime) + 128;
                char *out = malloc(cap);
                if (!out) { free(mime); free(b64); return hola_tool_result_new_error("Error: out of memory", 0); }
                snprintf(out, cap, "Image attached: %s (%s, %ld bytes); it is shown in the next message.",
                         path, mime, img_bytes);
                free(mime);
                free(b64);
                hola_tool_result_t *res = hola_tool_result_new_success(out);
                free(out);
                return res;
            }
            free(mime);
            free(b64);
        }
        return hola_tool_result_new_error("File appears to be binary; read_file supports text files", 0);
    }

    size_t overhead = strlen(path) + 512;
    size_t inline_limit = hola_tool_result_inline_limit();
    if (overhead >= inline_limit)
        return hola_tool_result_new_error("File path is too long for the inline page budget", 0);
    size_t ceiling = inline_limit - overhead;
    size_t maxb = values[2] < ceiling ? values[2] : ceiling;
    FILE *f = fopen(path, "rb");
    if (!f) return hola_tool_result_new_error("Error: cannot open file for reading", 0);
    size_t position = 0, line = 1;
    int ch;
    while ((bytes_requested ? position < values[3] : line < values[0]) &&
           (ch = fgetc(f)) != EOF) {
        position++;
        if (ch == '\n') line++;
    }
    size_t start = position, first = line;
    char *body = malloc(maxb + 2);
    if (!body) { fclose(f); return hola_tool_result_new_error("Error: out of memory", 0); }
    size_t used = 0, completed_lines = 0;
    while (used < maxb && completed_lines < values[1] && (ch = fgetc(f)) != EOF) {
        body[used++] = (char)ch;
        if (ch == '\n') completed_lines++;
    }
    int next = fgetc(f);
    bool eof = next == EOF;
    if (ferror(f)) {
        free(body); fclose(f);
        return hola_tool_result_new_error("Error: failed while reading file", 0);
    }
    fclose(f);
    if (!eof) body[used] = (char)next;
    size_t safe = eof ? used : hola_utf8_sanitize(body, used + 1, used, HOLA_UTF_FLOOR);
    if (safe < used) { used = safe; eof = false; }
    if (!used && !eof) {
        free(body);
        return hola_tool_result_new_error("max_bytes is too small for the next UTF-8 character; increase it", 0);
    }
    body[used] = '\0';
    completed_lines = 0;
    for (size_t i = 0; i < used; i++) if (body[i] == '\n') completed_lines++;
    bool boundary = !used || body[used - 1] == '\n';
    size_t last = used ? first + completed_lines - (boundary ? 1 : 0) : 0;

    size_t cap = used + strlen(path) + 512;
    char *out = malloc(cap);
    if (!out) { free(body); return hola_tool_result_new_error("Error: out of memory", 0); }
    size_t off;
    if (eof && start == 0 && !cJSON_HasObjectItem(args, "offset") &&
        !cJSON_HasObjectItem(args, "limit") && !bytes_requested)
        off = appendf(out, cap, 0, "=== %s (%zu bytes) ===\n", path, used);
    else
        off = appendf(out, cap, 0, "=== %s (lines %zu-%zu; bytes %zu-%zu) ===\n",
                      path, used ? first : 0, last, start, start + used);
    off = appendf(out, cap, off, "%s%s", body, used && !boundary ? "\n" : "");
    if (eof) appendf(out, cap, off, "=== end of file ===");
    else if (boundary)
        appendf(out, cap, off, "=== more: read_file offset=%zu ===", first + completed_lines);
    else
        appendf(out, cap, off, "=== more: read_file byte_offset=%zu (continues this line) ===", start + used);
    free(body);
    hola_tool_result_t *result = hola_tool_result_new_success(out);
    free(out);
    return result;
}

static hola_tool_result_t *tool_search_code(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *patternj = cJSON_GetObjectItemCaseSensitive(args, "pattern");
    const cJSON *pathj    = cJSON_GetObjectItemCaseSensitive(args, "path");
    if (!cJSON_IsString(patternj)) return hola_tool_result_new_error("Error: 'pattern' required", 0);
    const char *pattern = patternj->valuestring;
    const char *root = cJSON_IsString(pathj) ? pathj->valuestring : ".";

    char *err = safe_path_message(root, false);
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }

    char *pattern_q = hola_shell_quote(pattern);
    char *root_q = hola_shell_quote(root);
    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "tmp=$(mktemp) || exit 2; "
             "if command -v rg >/dev/null 2>&1; then "
             "rg --line-number --with-filename --no-heading --color never -- %s %s >\"$tmp\"; "
             "else "
             "grep -E -n -r -I -H --exclude-dir=.git --exclude-dir=node_modules "
             "--exclude-dir=.hola -- %s %s >\"$tmp\"; "
             "fi; status=$?; head -100 \"$tmp\"; "
             "rm -f \"$tmp\"; exit $status",
             pattern_q, root_q, pattern_q, root_q);
    free(pattern_q);
    free(root_q);

    hola_command_options_t opt = coder_command_options(HOLA_RISK_SAFE);
    hola_command_result_t *res = hola_command_run(cmd, &opt);
    if (!res) return hola_tool_result_new_error("Error: failed to run search", 0);

    size_t cap = 8192 + strlen(pattern) + strlen(root) +
                 (res->output_len > 0 ? res->output_len : 0);
    char *out = malloc(cap);
    size_t off = 0;
    off = appendf(out, cap, off, "Search results for '%s' under %s (exit %d):\n",
                  pattern, root, res->exit_code);
    if (res->output && res->output_len > 0)
        off = appendf(out, cap, off, "%s", res->output);
    if (res->truncated)
        off = appendf(out, cap, off, "\n[output truncated]\n");
    if (res->exit_code == 1 && res->output_len == 0)
        off = appendf(out, cap, off, "(no matches)\n");
    bool failed = res->exit_code > 1 || res->exit_code < 0;
    hola_command_result_free(res);
    hola_tool_result_t *result = failed ? hola_tool_result_new_error(out, 0)
                                      : hola_tool_result_new_success(out);
    free(out);
    return result;
}

static hola_tool_result_t *do_edit(const char *path, const char *old_text, const char *new_text,
                                   const char *action) {
    char errbuf[128] = {0};
    char *root = get_project_root();
    if (!root) {
        /* If no project root, still allow edits but without snapshot */
        if (!write_file(path, new_text, strlen(new_text), errbuf, sizeof(errbuf))) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Error: failed to write file '%s': %s", path, errbuf);
            return hola_tool_result_new_error(msg, 0);
        }
        return hola_tool_result_new_success("File updated (no project root; snapshot skipped).");
    }

    char *diff = hola_diff_text(old_text, new_text, path, path);
    char *snapshot_id = snapshot_take_file(root, action, path, diff);

    if (!write_file(path, new_text, strlen(new_text), errbuf, sizeof(errbuf))) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Error: failed to write file '%s': %s", path, errbuf);
        free(diff);
        free(snapshot_id);
        free(root);
        return hola_tool_result_new_error(msg, 0);
    }

    hola_tool_result_t *result = format_edit_result(path, snapshot_id, diff, true, NULL);
    free(diff);
    free(snapshot_id);
    free(root);
    return result;
}

/* Some models carry the old_string/new_string convention from other coding
 * tools over onto search_replace's search/replace schema (and vice versa);
 * both name pairs describe the same thing, so accept either rather than
 * hard-failing the call on a naming mismatch. */
static const cJSON *arg_str(const cJSON *args, const char *name, const char *alias) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, name);
    if (cJSON_IsString(v)) return v;
    return cJSON_GetObjectItemCaseSensitive(args, alias);
}

static hola_tool_result_t *tool_search_replace(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj   = cJSON_GetObjectItemCaseSensitive(args, "path");
    const cJSON *searchj = arg_str(args, "search", "old_string");
    const cJSON *replacej= arg_str(args, "replace", "new_string");
    if (!cJSON_IsString(pathj) || !cJSON_IsString(searchj) || !cJSON_IsString(replacej))
        return hola_tool_result_new_error("Error: 'path', 'search', and 'replace' strings are required", 0);
    const char *path = pathj->valuestring;
    const char *search = searchj->valuestring;
    const char *repl   = replacej->valuestring;

    char *err = safe_path_message(path, true);
    if (!err) err = check_not_directory(path, "search_replace");
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }

    char *content = read_file_or_empty(path);
    char *match = strstr(content, search);
    if (!match) {
        free(content);
        char err2[1024];
        snprintf(err2, sizeof(err2), "Error: search string not found exactly in %s. Be precise - the agent must use an exact contiguous match. Consider reading the file first.", path);
        return hola_tool_result_new_error(err2, 0);
    }
    size_t before = match - content;
    size_t search_len = strlen(search);
    size_t old_len = strlen(content);
    size_t new_len = before + strlen(repl) + (old_len - before - search_len) + 1;
    char *new_content = malloc(new_len);
    if (!new_content) { free(content); return hola_tool_result_new_error("Error: out of memory", 0); }
    memcpy(new_content, content, before);
    strcpy(new_content + before, repl);
    strcpy(new_content + before + strlen(repl), content + before + search_len);

    hola_tool_result_t *result = do_edit(path, content, new_content, "search_replace");
    free(content);
    free(new_content);
    return result;
}

static hola_tool_result_t *tool_edit_file(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj   = cJSON_GetObjectItemCaseSensitive(args, "path");
    const cJSON *oldj    = arg_str(args, "old_string", "search");
    const cJSON *newj    = arg_str(args, "new_string", "replace");
    if (!cJSON_IsString(pathj) || !cJSON_IsString(oldj) || !cJSON_IsString(newj))
        return hola_tool_result_new_error("Error: 'path', 'old_string', and 'new_string' strings are required", 0);
    const char *path = pathj->valuestring;
    const char *old_s = oldj->valuestring;
    const char *new_s = newj->valuestring;

    char *err = safe_path_message(path, true);
    if (!err) err = check_not_directory(path, "edit_file");
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }

    char *content = read_file_or_empty(path);
    char *match = strstr(content, old_s);
    if (!match) {
        free(content);
        char err2[1024];
        snprintf(err2, sizeof(err2), "Error: old_string not found exactly in %s. Read the file first and use an exact contiguous match.", path);
        return hola_tool_result_new_error(err2, 0);
    }
    size_t before = match - content;
    size_t old_len_s = strlen(old_s);
    size_t old_len = strlen(content);
    size_t new_len = before + strlen(new_s) + (old_len - before - old_len_s) + 1;
    char *new_content = malloc(new_len);
    memcpy(new_content, content, before);
    strcpy(new_content + before, new_s);
    strcpy(new_content + before + strlen(new_s), content + before + old_len_s);

    hola_tool_result_t *result = do_edit(path, content, new_content, "edit_file");
    free(content);
    free(new_content);
    return result;
}

static hola_tool_result_t *tool_write_file(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj = cJSON_GetObjectItemCaseSensitive(args, "path");
    const cJSON *contj = cJSON_GetObjectItemCaseSensitive(args, "content");
    if (!cJSON_IsString(pathj) || !cJSON_IsString(contj))
        return hola_tool_result_new_error("Error: 'path' and 'content' required", 0);
    const char *path = pathj->valuestring;
    const char *content = contj->valuestring;

    char *err = safe_path_message(path, true);
    if (!err) err = check_not_directory(path, "write_file");
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }

    char *old = read_file_or_empty(path);
    hola_tool_result_t *result = do_edit(path, old, content, "write_file");
    free(old);
    return result;
}

static hola_tool_result_t *tool_apply_patch(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj = cJSON_GetObjectItemCaseSensitive(args, "path");
    const cJSON *diffj = cJSON_GetObjectItemCaseSensitive(args, "diff");
    if (!cJSON_IsString(pathj) || !cJSON_IsString(diffj))
        return hola_tool_result_new_error("Error: 'path' and 'diff' strings are required", 0);
    const char *path = pathj->valuestring;
    const char *diff = diffj->valuestring;

    char *err = safe_path_message(path, true);
    if (!err) err = check_not_directory(path, "apply_patch");
    if (err) {
        hola_tool_result_t *res = hola_tool_result_new_error(err, 0);
        free(err);
        return res;
    }

    char *old = read_file_or_empty(path);
    size_t fail_line = 0;
    char *new_text = hola_patch_apply(old, diff, &fail_line);
    if (!new_text) {
        free(old);
        char msg[256];
        snprintf(msg, sizeof(msg), "Error: patch could not be applied (failed around diff line %zu).", fail_line);
        return hola_tool_result_new_error(msg, 0);
    }

    hola_tool_result_t *result = do_edit(path, old, new_text, "apply_patch");
    free(old);
    free(new_text);
    return result;
}

static hola_tool_result_t *tool_list_snapshots(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)args; (void)task_id; (void)userdata;
    char *root = get_project_root();
    if (!root) return hola_tool_result_new_error("Error: no project root found; cannot list snapshots.", 0);
    char *list = hola_snapshot_list(root);
    free(root);
    if (list) {
        hola_tool_result_t *res = hola_tool_result_new_success(list);
        free(list);
        return res;
    }
    return hola_tool_result_new_success("No snapshots found.");
}

static hola_tool_result_t *tool_rollback_snapshot(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *idj = cJSON_GetObjectItemCaseSensitive(args, "snapshot_id");
    if (!cJSON_IsString(idj)) return hola_tool_result_new_error("Error: 'snapshot_id' required", 0);
    char *root = get_project_root();
    if (!root) return hola_tool_result_new_error("Error: no project root found; cannot rollback.", 0);
    char *msg = hola_snapshot_rollback(root, idj->valuestring);
    free(root);
    if (!msg) return hola_tool_result_new_error("Error: rollback failed", 0);
    hola_tool_result_t *res;
    if (strncmp(msg, "Error:", 6) == 0) {
        res = hola_tool_result_new_error(msg, 0);
    } else {
        res = hola_tool_result_new_success(msg);
    }
    free(msg);
    return res;
}

/* ------------------------------------------------------------------ */
/* Managed command jobs                                               */
/* ------------------------------------------------------------------ */

/* A long build is not an error merely because the foreground tool call has
 * waited long enough.  Commands are therefore launched under a tiny detached
 * monitor process.  The tool can yield a durable job id while the original
 * process keeps running, and job_status incrementally consumes its output.
 * This is especially important for ssh + CUDA/CMake builds: restarting the
 * same command after a 30 second tool timeout wastes work and can corrupt the
 * agent's understanding of what is actually running. */
typedef struct managed_job_status {
    char state[24];
    pid_t pid;
    int exit_code;
    bool timed_out;
    unsigned long long started_ms;
    unsigned long long hard_timeout_ms;
    unsigned long long runtime_ms;
} managed_job_status_t;

static unsigned managed_job_serial = 0;

static unsigned long long managed_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (unsigned long long)ts.tv_sec * 1000ULL +
               (unsigned long long)ts.tv_nsec / 1000000ULL;
    return (unsigned long long)time(NULL) * 1000ULL;
}

static void managed_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static bool managed_job_id_valid(const char *id) {
    if (!id || strncmp(id, "job-", 4) != 0) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (!(isalnum(*p) || *p == '-' || *p == '_')) return false;
    }
    return true;
}

static char *managed_job_dir(void) {
    const char *override = getenv("HOLA_JOB_DIR");
    if (override && *override) {
        if (mkdir(override, 0700) != 0 && errno != EEXIST) return NULL;
        return strdup(override);
    }

    char *root = get_project_root();
    if (root) {
        char hola[PATH_MAX];
        char jobs[PATH_MAX];
        if (snprintf(hola, sizeof(hola), "%s/.hola", root) >= (int)sizeof(hola) ||
            snprintf(jobs, sizeof(jobs), "%s/.hola/jobs", root) >= (int)sizeof(jobs)) {
            free(root);
            return NULL;
        }
        free(root);
        if (mkdir(hola, 0700) != 0 && errno != EEXIST) return NULL;
        if (mkdir(jobs, 0700) != 0 && errno != EEXIST) return NULL;
        return strdup(jobs);
    }

    char fallback[PATH_MAX];
    snprintf(fallback, sizeof(fallback), "/tmp/hola-jobs-%ld", (long)getuid());
    if (mkdir(fallback, 0700) != 0 && errno != EEXIST) return NULL;
    return strdup(fallback);
}

static bool managed_job_paths(const char *job_id,
                              char *status_path, size_t status_sz,
                              char *log_path, size_t log_sz,
                              char *cursor_path, size_t cursor_sz) {
    if (!managed_job_id_valid(job_id)) return false;
    char *dir = managed_job_dir();
    if (!dir) return false;
    int a = snprintf(status_path, status_sz, "%s/%s.status", dir, job_id);
    int b = snprintf(log_path, log_sz, "%s/%s.log", dir, job_id);
    int c = snprintf(cursor_path, cursor_sz, "%s/%s.cursor", dir, job_id);
    free(dir);
    return a > 0 && b > 0 && c > 0 &&
           (size_t)a < status_sz && (size_t)b < log_sz && (size_t)c < cursor_sz;
}

static bool managed_write_status(const char *path, const managed_job_status_t *st) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp))
        return false;
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    fprintf(f, "state=%s\n", st->state);
    fprintf(f, "pid=%ld\n", (long)st->pid);
    fprintf(f, "exit_code=%d\n", st->exit_code);
    fprintf(f, "timed_out=%d\n", st->timed_out ? 1 : 0);
    fprintf(f, "started_ms=%llu\n", st->started_ms);
    fprintf(f, "hard_timeout_ms=%llu\n", st->hard_timeout_ms);
    fprintf(f, "runtime_ms=%llu\n", st->runtime_ms);
    if (fclose(f) != 0) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool managed_read_status(const char *path, managed_job_status_t *st) {
    memset(st, 0, sizeof(*st));
    strcpy(st->state, "unknown");
    st->exit_code = -1;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "state=", 6) == 0) {
            size_t state_len = strlen(line + 6);
            if (state_len >= sizeof(st->state)) state_len = sizeof(st->state) - 1;
            memcpy(st->state, line + 6, state_len);
            st->state[state_len] = '\0';
        } else if (strncmp(line, "pid=", 4) == 0) {
            st->pid = (pid_t)strtol(line + 4, NULL, 10);
        } else if (strncmp(line, "exit_code=", 10) == 0) {
            st->exit_code = (int)strtol(line + 10, NULL, 10);
        } else if (strncmp(line, "timed_out=", 10) == 0) {
            st->timed_out = strtol(line + 10, NULL, 10) != 0;
        } else if (strncmp(line, "started_ms=", 11) == 0) {
            st->started_ms = strtoull(line + 11, NULL, 10);
        } else if (strncmp(line, "hard_timeout_ms=", 16) == 0) {
            st->hard_timeout_ms = strtoull(line + 16, NULL, 10);
        } else if (strncmp(line, "runtime_ms=", 11) == 0) {
            st->runtime_ms = strtoull(line + 11, NULL, 10);
        }
    }
    fclose(f);
    return true;
}

static bool managed_state_terminal(const char *state) {
    return strcmp(state, "completed") == 0 ||
           strcmp(state, "timed_out") == 0 ||
           strcmp(state, "failed") == 0 ||
           strcmp(state, "cancelled") == 0;
}

static int managed_launch(const char *command, const char *workdir, unsigned long long hard_timeout_ms,
                          char *job_id, size_t job_id_sz) {
    unsigned serial = ++managed_job_serial;
    snprintf(job_id, job_id_sz, "job-%ld-%llu-%u", (long)getpid(),
             (unsigned long long)time(NULL), serial);

    char status_path[PATH_MAX], log_path[PATH_MAX], cursor_path[PATH_MAX];
    if (!managed_job_paths(job_id, status_path, sizeof(status_path),
                           log_path, sizeof(log_path), cursor_path, sizeof(cursor_path)))
        return -1;

    int logfd = open(log_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (logfd < 0) return -1;
    close(logfd);
    FILE *cursor = fopen(cursor_path, "w");
    if (!cursor) return -1;
    fputs("0\n", cursor);
    fclose(cursor);

    managed_job_status_t initial = {0};
    strcpy(initial.state, "starting");
    initial.pid = 0;
    initial.exit_code = -1;
    initial.started_ms = managed_now_ms();
    initial.hard_timeout_ms = hard_timeout_ms;
    if (!managed_write_status(status_path, &initial)) return -1;

    char cwd[PATH_MAX] = {0};
    if (workdir && *workdir) snprintf(cwd, sizeof(cwd), "%s", workdir);
    else if (!getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';

    /* Double fork: the short launcher is reaped immediately by hola-coder;
     * the monitor is adopted by init and can outlive a tool turn (or even the
     * interactive agent process) without becoming a zombie. */
    pid_t launcher = fork();
    if (launcher < 0) return -1;
    if (launcher == 0) {
        pid_t monitor = fork();
        if (monitor < 0) {
            managed_job_status_t fail = initial;
            strcpy(fail.state, "failed");
            fail.runtime_ms = managed_now_ms() - fail.started_ms;
            managed_write_status(status_path, &fail);
            _exit(127);
        }
        if (monitor > 0) _exit(0);

        (void)setsid();
        /* The detached monitor must not retain hola-coder/terminal/CI pipe
         * descriptors after run_command yields. The worker below replaces
         * stdout/stderr with the durable job log before exec. */
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            (void)dup2(nullfd, STDIN_FILENO);
            (void)dup2(nullfd, STDOUT_FILENO);
            (void)dup2(nullfd, STDERR_FILENO);
            if (nullfd > STDERR_FILENO) close(nullfd);
        }
        pid_t worker = fork();
        if (worker < 0) {
            managed_job_status_t fail = initial;
            strcpy(fail.state, "failed");
            fail.runtime_ms = managed_now_ms() - fail.started_ms;
            managed_write_status(status_path, &fail);
            _exit(127);
        }
        if (worker == 0) {
            (void)setpgid(0, 0);
            int fd = open(log_path, O_CREAT | O_APPEND | O_WRONLY, 0600);
            if (fd < 0) _exit(126);
            if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(126);
            if (fd != STDOUT_FILENO && fd != STDERR_FILENO) close(fd);
            if (cwd[0] && chdir(cwd) != 0) _exit(125);
            execl("/bin/sh", "sh", "-c", command, (char *)NULL);
            _exit(127);
        }

        managed_job_status_t running = initial;
        strcpy(running.state, "running");
        running.pid = worker;
        managed_write_status(status_path, &running);

        int status = 0;
        bool hard_timed_out = false;
        for (;;) {
            pid_t w = waitpid(worker, &status, WNOHANG);
            if (w == worker) break;
            if (w < 0 && errno != EINTR) break;
            unsigned long long elapsed = managed_now_ms() - initial.started_ms;
            if (hard_timeout_ms > 0 && elapsed >= hard_timeout_ms) {
                hard_timed_out = true;
                (void)kill(-worker, SIGTERM);
                (void)kill(worker, SIGTERM);
                managed_sleep_ms(500);
                (void)kill(-worker, SIGKILL);
                (void)kill(worker, SIGKILL);
                while (waitpid(worker, &status, 0) < 0 && errno == EINTR) {}
                break;
            }
            managed_sleep_ms(100);
        }

        managed_job_status_t done = running;
        done.runtime_ms = managed_now_ms() - initial.started_ms;
        done.timed_out = hard_timed_out;
        if (hard_timed_out) {
            strcpy(done.state, "timed_out");
            done.exit_code = 124;
        } else if (WIFEXITED(status)) {
            strcpy(done.state, "completed");
            done.exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            strcpy(done.state, "completed");
            done.exit_code = 128 + WTERMSIG(status);
        } else {
            strcpy(done.state, "failed");
            done.exit_code = -1;
        }
        managed_write_status(status_path, &done);
        _exit(0);
    }

    int launcher_status = 0;
    while (waitpid(launcher, &launcher_status, 0) < 0 && errno == EINTR) {}
    return 0;
}

/* Output paging.  A page is at most HOLA_COMMAND_PAGE_BYTES (default 8 KiB,
 * never more than HOLA_COMMAND_MAX_OUTPUT_BYTES).  Normal reads walk forward
 * from the cursor and advance it only by the bytes returned, so nothing is
 * skipped.  tail:true returns the last page instead and moves the cursor to
 * the end. */
typedef struct {
    unsigned long long skipped;      /* tail: earlier bytes passed over */
    unsigned long long unread;       /* bytes still unread after this page */
    unsigned long long unread_lines; /* newlines among those unread bytes */
} managed_page_info_t;

static size_t managed_page_limit(void) {
    size_t cap = hola_env_uint_range("HOLA_COMMAND_MAX_OUTPUT_BYTES", 48 * 1024, 0u, UINT_MAX);
    if (cap < 1024) cap = 1024;
    size_t page = hola_env_uint_range("HOLA_COMMAND_PAGE_BYTES", 8192, 0u, UINT_MAX);
    if (page < 1024) page = 1024;
    return page < cap ? page : cap;
}

static long managed_read_cursor(const char *cursor_path) {
    long cursor = 0;
    FILE *cf = fopen(cursor_path, "r");
    if (cf) {
        if (fscanf(cf, "%ld", &cursor) != 1) cursor = 0;
        fclose(cf);
    }
    return cursor;
}

/* Write-then-rename, so a concurrent reader never sees a torn cursor. */
static bool managed_write_cursor(const char *cursor_path, unsigned long long pos) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", cursor_path, (long)getpid()) >= (int)sizeof(tmp))
        return false;
    FILE *cf = fopen(tmp, "w");
    if (!cf) return false;
    fprintf(cf, "%ld\n", (long)pos);
    if (fclose(cf) != 0 || rename(tmp, cursor_path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

/* Bytes in the job log after the cursor, without reading them. */
static unsigned long long managed_unread_bytes(const char *log_path, const char *cursor_path) {
    struct stat sb;
    if (stat(log_path, &sb) != 0 || sb.st_size <= 0) return 0;
    long cursor = managed_read_cursor(cursor_path);
    if (cursor < 0 || cursor > sb.st_size) cursor = 0;
    return (unsigned long long)sb.st_size - (unsigned long long)cursor;
}

static unsigned long long managed_count_newlines(FILE *log, unsigned long long from,
                                                 unsigned long long to) {
    unsigned long long lines = 0;
    char chunk[16384];
    if (fseek(log, (long)from, SEEK_SET) != 0) return 0;
    unsigned long long left = to - from;
    while (left > 0) {
        size_t want = left < sizeof(chunk) ? (size_t)left : sizeof(chunk);
        size_t got = fread(chunk, 1, want, log);
        if (got == 0) break;
        for (size_t i = 0; i < got; i++) if (chunk[i] == '\n') lines++;
        left -= got;
    }
    return lines;
}

/* Returns the page text (caller frees), or NULL when out of memory or the
 * job id is invalid.  Advances the cursor by exactly the bytes returned. */
static char *managed_read_log_page(const char *job_id, bool tail, managed_page_info_t *info) {
    memset(info, 0, sizeof(*info));
    char status_path[PATH_MAX], log_path[PATH_MAX], cursor_path[PATH_MAX];
    if (!managed_job_paths(job_id, status_path, sizeof(status_path),
                           log_path, sizeof(log_path), cursor_path, sizeof(cursor_path)))
        return NULL;

    FILE *log = fopen(log_path, "rb");
    if (!log) return strdup("");
    if (fseek(log, 0, SEEK_END) != 0) { fclose(log); return strdup(""); }
    long end_l = ftell(log);
    if (end_l < 0) { fclose(log); return strdup(""); }
    unsigned long long end = (unsigned long long)end_l;
    long cursor_l = managed_read_cursor(cursor_path);
    if (cursor_l < 0 || (unsigned long long)cursor_l > end) cursor_l = 0;
    unsigned long long from = (unsigned long long)cursor_l;

    size_t limit = managed_page_limit();
    unsigned long long unread = end - from;
    bool windowed = tail && unread > limit;   /* tail: jump to the last page */
    unsigned long long base = windowed ? end - limit : from;
    /* One extra byte-run past the page lets a cut inspect the next character. */
    size_t take = end - base < limit + 4 ? (size_t)(end - base) : limit + 4;

    char *buf = malloc(take + 1);
    if (!buf) { fclose(log); return NULL; }
    if (fseek(log, (long)base, SEEK_SET) != 0) { free(buf); fclose(log); return strdup(""); }
    take = fread(buf, 1, take, log);

    size_t start = 0, stop = take;
    if (windowed) {
        /* Begin after the first newline in the window so the first line is
         * whole, then never start inside a UTF-8 sequence. */
        for (size_t i = 0; i + 1 < take; i++) {
            if (buf[i] == '\n') { start = i + 1; break; }
        }
        start = hola_utf8_sanitize(buf, take, start, HOLA_UTF_CEIL);
    } else if (unread > limit) {
        /* Forward page: end at the last newline inside the page, otherwise at
         * a character boundary; a page always makes progress. */
        stop = 0;
        for (size_t i = limit; i-- > 0;) {
            if (buf[i] == '\n') { stop = i + 1; break; }
        }
        if (!stop) {
            stop = hola_utf8_sanitize(buf, take, limit, HOLA_UTF_FLOOR);
            if (!stop) stop = limit;
        }
        if (stop > take) stop = take;
    }
    if (start > stop) start = stop;

    size_t n = stop - start;
    char *out = malloc(n + 1);
    if (!out) { free(buf); fclose(log); return NULL; }
    memcpy(out, buf + start, n);
    out[n] = '\0';

    unsigned long long new_cursor = base + stop;
    info->skipped = windowed ? base + start - from : 0;
    info->unread = end - new_cursor;
    free(buf);
    if (info->unread) info->unread_lines = managed_count_newlines(log, new_cursor, end);
    fclose(log);
    (void)managed_write_cursor(cursor_path, new_cursor);
    return out;
}

/* poll: job_status may return a backlog larger than one page at once instead
 * of waiting out wait_ms.  tail: return the last page (see managed_read_log_page). */
static hola_tool_result_t *managed_render(const char *job_id, unsigned wait_ms,
                                          const char *command,
                                          hola_command_risk_t risk,
                                          hola_agent_t *agent, bool poll, bool tail) {
    char status_path[PATH_MAX], log_path[PATH_MAX], cursor_path[PATH_MAX];
    if (!managed_job_paths(job_id, status_path, sizeof(status_path),
                           log_path, sizeof(log_path), cursor_path, sizeof(cursor_path)))
        return hola_tool_result_new_error("Error: invalid or unavailable job id", 0);

    size_t limit = managed_page_limit();
    managed_job_status_t st;
    unsigned long long deadline = managed_now_ms() + wait_ms;
    for (;;) {
        if (agent && hola_agent_was_interrupted(agent))
            return hola_tool_result_new_error("Interrupted while waiting for managed job; job continues in background", 0);
        if (!managed_read_status(status_path, &st))
            return hola_tool_result_new_error("Error: managed job status is unavailable", 0);
        if (managed_state_terminal(st.state) || managed_now_ms() >= deadline) break;
        if (poll && managed_unread_bytes(log_path, cursor_path) > limit) break;
        managed_sleep_ms(100);
    }

    managed_page_info_t page;
    char *delta = managed_read_log_page(job_id, tail, &page);
    if (!delta) delta = strdup("");
    unsigned long long runtime = st.runtime_ms;
    if (!managed_state_terminal(st.state) && st.started_ms > 0)
        runtime = managed_now_ms() - st.started_ms;

    size_t cap = strlen(delta) + (command ? strlen(command) : 0) + 1600;
    char *out = malloc(cap);
    if (!out) { free(delta); return hola_tool_result_new_error("Error: out of memory", 0); }
    size_t off = 0;
    if (command)
        off = appendf(out, cap, off, "$ %s\n[risk: %s]\n", command,
                      hola_command_risk_name(risk));
    off = appendf(out, cap, off,
                  "[job_id: %s, state: %s, pid: %ld, exit: %d, runtime: %llums]\n",
                  job_id, st.state, (long)st.pid, st.exit_code, runtime);
    if (tail && page.skipped)
        off = appendf(out, cap, off,
                      "[showing the last page: %llu earlier bytes were not read]\n",
                      page.skipped);
    if (delta[0]) off = appendf(out, cap, off, "%s%s", delta,
                                delta[strlen(delta) - 1] == '\n' ? "" : "\n");
    if (page.unread)
        off = appendf(out, cap, off,
            "[output continues: %llu more bytes unread (about %llu lines). Call job_status with job_id \"%s\" to read the next page; use tail:true to jump to the end.]\n",
            page.unread, page.unread_lines, job_id);

    if (!managed_state_terminal(st.state)) {
        off = appendf(out, cap, off,
            "[STILL RUNNING: the process is alive and was NOT killed. DO NOT rerun the command. "
            "Call job_status with job_id \"%s\" to monitor the same process until it reaches a terminal state.]\n",
            job_id);
    } else if (st.timed_out) {
        off = appendf(out, cap, off,
            "[HARD TIMEOUT: the managed process group reached its %llums safety ceiling and was terminated.]\n",
            st.hard_timeout_ms);
    }

    free(delta);
    hola_tool_result_t *result = hola_tool_result_new_success(out);
    free(out);
    return result;
}

static hola_tool_result_t *tool_job_status(const char *name, const cJSON *args,
                                           const char *task_id, void *userdata) {
    (void)name; (void)task_id;
    const cJSON *idj = cJSON_GetObjectItemCaseSensitive(args, "job_id");
    const cJSON *waitj = cJSON_GetObjectItemCaseSensitive(args, "wait_ms");
    bool tail = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(args, "tail"));
    if (!cJSON_IsString(idj) || !managed_job_id_valid(idj->valuestring))
        return hola_tool_result_new_error("Error: valid 'job_id' string required", 0);
    unsigned wait_ms = hola_env_uint_range("HOLA_JOB_POLL_MS", 15000, 0u, UINT_MAX);
    if (cJSON_IsNumber(waitj)) {
        double requested = waitj->valuedouble;
        if (requested < 0.0 || requested > 600000.0)
            return hola_tool_result_new_error("Error: wait_ms must be between 0 and 600000", 0);
        wait_ms = (unsigned)requested;
    }
    return managed_render(idj->valuestring, wait_ms, NULL, HOLA_RISK_SAFE,
                          (hola_agent_t *)userdata, true, tail);
}

static hola_tool_result_t *tool_job_stop(const char *name, const cJSON *args,
                                         const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *idj = cJSON_GetObjectItemCaseSensitive(args, "job_id");
    if (!cJSON_IsString(idj) || !managed_job_id_valid(idj->valuestring))
        return hola_tool_result_new_error("Error: valid 'job_id' string required", 0);
    char status_path[PATH_MAX], log_path[PATH_MAX], cursor_path[PATH_MAX];
    if (!managed_job_paths(idj->valuestring, status_path, sizeof(status_path),
                           log_path, sizeof(log_path), cursor_path, sizeof(cursor_path)))
        return hola_tool_result_new_error("Error: invalid or unavailable job id", 0);
    managed_job_status_t st;
    if (!managed_read_status(status_path, &st))
        return hola_tool_result_new_error("Error: managed job status is unavailable", 0);
    if (managed_state_terminal(st.state))
        return hola_tool_result_new_success("Job is already in a terminal state.");
    if (st.pid <= 0)
        return hola_tool_result_new_error("Error: job is still starting; retry job_stop shortly", 0);
    (void)kill(-st.pid, SIGTERM);
    (void)kill(st.pid, SIGTERM);
    return hola_tool_result_new_success(
        "Stop requested for the managed process group. Call job_status to confirm termination.");
}

static hola_tool_result_t *tool_run_command(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id;
    const cJSON *cmdj = cJSON_GetObjectItemCaseSensitive(args, "command");
    const cJSON *waitj = cJSON_GetObjectItemCaseSensitive(args, "wait_ms");
    /* Compatibility: timeout_ms used to be a destructive hard timeout. It is
     * now only the foreground wait/yield interval, so old model calls such as
     * timeout_ms=30000 can never kill a healthy long build. */
    const cJSON *legacy_timeoutj = cJSON_GetObjectItemCaseSensitive(args, "timeout_ms");
    const cJSON *hardj = cJSON_GetObjectItemCaseSensitive(args, "hard_timeout_ms");
    if (!cJSON_IsString(cmdj)) return hola_tool_result_new_error("Error: 'command' string required", 0);
    const char *cmd = cmdj->valuestring;

    hola_command_risk_t risk = hola_command_classify(cmd);
    if (risk == HOLA_RISK_DANGEROUS && hola_env_bool("HOLA_BLOCK_DANGEROUS", true))
        return hola_tool_result_new_error("BLOCKED: DANGEROUS command blocked by policy", 0);
    if (hola_command_risk_needs_approval(risk) && hola_env_bool("HOLA_REQUIRE_APPROVAL", false))
        return hola_tool_result_new_error("BLOCKED: command requires approval but no callback was provided", 0);

    if (getenv("HOLA_VERBOSE")) {
        char *redacted = hola_command_redact_secrets(cmd);
        fprintf(stderr, "  run managed: %s (risk: %s)\n",
                redacted ? redacted : cmd, hola_command_risk_name(risk));
        free(redacted);
    }

    unsigned wait_ms = hola_env_uint_range("HOLA_COMMAND_YIELD_MS", 30000, 0u, UINT_MAX);
    const cJSON *effective_wait = cJSON_IsNumber(waitj) ? waitj : legacy_timeoutj;
    if (cJSON_IsNumber(effective_wait)) {
        double requested = effective_wait->valuedouble;
        if (requested < 0.0 || requested > 120000.0)
            return hola_tool_result_new_error(
                "Error: wait_ms/timeout_ms must be between 0 and 120000; it controls yielding, not process termination", 0);
        wait_ms = (unsigned)requested;
    }

    unsigned long long hard_timeout_ms =
        (unsigned long long)hola_env_uint_range("HOLA_COMMAND_HARD_TIMEOUT_MS", 6u * 60u * 60u * 1000u, 0u, UINT_MAX);
    if (cJSON_IsNumber(hardj)) {
        double requested = hardj->valuedouble;
        if (requested < 1000.0 || requested > 86400000.0)
            return hola_tool_result_new_error(
                "Error: hard_timeout_ms must be between 1000 (1s) and 86400000 (24h)", 0);
        hard_timeout_ms = (unsigned long long)requested;
    }

    char job_id[128];
    const hola_agent_config_t *acfg = userdata ? hola_agent_config((hola_agent_t *)userdata) : NULL;
    if (managed_launch(cmd, acfg ? acfg->project_root : NULL, hard_timeout_ms, job_id, sizeof(job_id)) != 0)
        return hola_tool_result_new_error("Error: failed to launch managed command job", 0);

    return managed_render(job_id, wait_ms, cmd, risk, (hola_agent_t *)userdata, false, false);
}

/* ------------------------------------------------------------------ */
/* Plan tools                                                         */
/* ------------------------------------------------------------------ */

/* The chat a plan tool runs in: userdata is the agent that made the call. The chat id, not the session id, which context
 * compression rotates: a plan made before a compaction must still be found after it. */
static const char *plan_session(void *userdata) {
    return userdata ? hola_agent_chat_id((const hola_agent_t *)userdata) : NULL;
}

#define NO_PLAN_IN_CHAT "No plan in this chat yet. Use create_plan first."

static hola_tool_result_t *tool_create_plan(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id;
    const cJSON *goalj = cJSON_GetObjectItemCaseSensitive(args, "goal");
    if (!cJSON_IsString(goalj)) return hola_tool_result_new_error("Error: 'goal' string required", 0);
    const char *goal = goalj->valuestring;

    char *root = get_project_root();
    if (!root) return hola_tool_result_new_error("Error: no project root found; cannot create plan", 0);
    hola_dir_ensure(root);

    hola_task_plan_t *plan = hola_task_plan_create(goal);
    if (!plan) { free(root); return hola_tool_result_new_error("Error: out of memory", 0); }
    hola_task_plan_set_session(plan, plan_session(userdata));
    const cJSON *tasks = cJSON_GetObjectItemCaseSensitive(args, "tasks");
    if (cJSON_IsArray(tasks) && cJSON_GetArraySize(tasks) > 0) {
        cJSON *item;
        cJSON_ArrayForEach(item, tasks) {
            cJSON *title = cJSON_GetObjectItemCaseSensitive(item, "title");
            cJSON *desc = cJSON_GetObjectItemCaseSensitive(item, "description");
            cJSON *prio = cJSON_GetObjectItemCaseSensitive(item, "priority");
            if (!cJSON_IsString(title)) continue;
            hola_task_plan_add_task(plan, title->valuestring,
                                    cJSON_IsString(desc) ? desc->valuestring : NULL,
                                    cJSON_IsNumber(prio) ? prio->valueint : 0, NULL);
        }
    }
    if (plan->task_count == 0) {
        hola_task_plan_add_task(plan, "Complete task", goal, 0, NULL);
    }

    int rc = hola_task_plan_save(root, plan);
    if (rc != 0) {
        hola_task_plan_free(plan);
        free(root);
        return hola_tool_result_new_error("Error: failed to save plan", 0);
    }
    char *md = hola_task_plan_to_markdown(plan);
    hola_task_plan_free(plan);
    free(root);
    if (md) {
        hola_tool_result_t *res = hola_tool_result_new_success(md);
        free(md);
        return res;
    }
    return hola_tool_result_new_success("Plan created.");
}

static hola_tool_result_t *tool_list_tasks(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)args; (void)task_id;
    char *root = get_project_root();
    if (!root) return hola_tool_result_new_error("Error: no project root found", 0);
    hola_task_plan_t *plan = hola_task_plan_load_current(root, plan_session(userdata));
    free(root);
    if (!plan) return hola_tool_result_new_success(NO_PLAN_IN_CHAT);
    char *md = hola_task_plan_to_markdown(plan);
    hola_task_plan_free(plan);
    if (md) {
        hola_tool_result_t *res = hola_tool_result_new_success(md);
        free(md);
        return res;
    }
    return hola_tool_result_new_success("No tasks.");
}

static hola_tool_result_t *tool_next_task(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)args; (void)task_id;
    char *root = get_project_root();
    if (!root) return hola_tool_result_new_error("Error: no project root found", 0);
    hola_task_plan_t *plan = hola_task_plan_load_current(root, plan_session(userdata));
    if (!plan) { free(root); return hola_tool_result_new_success(NO_PLAN_IN_CHAT); }

    hola_task_t *next = hola_task_plan_next_pending(plan);
    if (!next) {
        hola_task_plan_free(plan);
        free(root);
        return hola_tool_result_new_success("No pending tasks remaining.");
    }
    int rc = hola_task_plan_save(root, plan);
    char *out = malloc(512 + strlen(next->title) + strlen(next->description));
    snprintf(out, 512 + strlen(next->title) + strlen(next->description),
             "Next task: %s\nTask ID: %s\nDescription: %s\n",
             next->title, next->id, next->description ? next->description : "");
    hola_task_plan_free(plan);
    free(root);
    if (rc != 0) { free(out); return hola_tool_result_new_error("Error: failed to save plan", 0); }
    hola_tool_result_t *res = hola_tool_result_new_success(out);
    free(out);
    return res;
}

static hola_tool_result_t *tool_mark_task_done(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id;
    const cJSON *idj = cJSON_GetObjectItemCaseSensitive(args, "task_id");
    if (!cJSON_IsString(idj)) return hola_tool_result_new_error("Error: 'task_id' required", 0);
    char *root = get_project_root();
    if (!root) return hola_tool_result_new_error("Error: no project root found", 0);
    hola_task_plan_t *plan = hola_task_plan_load_current(root, plan_session(userdata));
    if (!plan) { free(root); return hola_tool_result_new_success(NO_PLAN_IN_CHAT); }

    int rc = hola_task_plan_mark_status(root, plan->id, idj->valuestring, HOLA_TASK_DONE);
    hola_task_plan_free(plan);
    free(root);
    if (rc != 0) return hola_tool_result_new_error("Error: failed to mark task done", 0);
    return hola_tool_result_new_success("Task marked done.");
}

/* ------------------------------------------------------------------ */
/* ask_user: a multiple-choice question put to the interactive user   */
/* ------------------------------------------------------------------ */

#define ASK_MAX_QUESTIONS 4
#define ASK_MAX_OPTIONS 6
#define ASK_HEADER_MAX 24

/* Header for a question without one: its opening words, cut at ASK_HEADER_MAX bytes. */
static void ask_default_header(const char *question, char *out, size_t cap) {
    size_t len = strlen(question);
    if (len <= ASK_HEADER_MAX) {
        snprintf(out, cap, "%s", question);
        return;
    }
    size_t cut = ASK_HEADER_MAX;
    while (cut > 0 && ((unsigned char)question[cut] & 0xC0) == 0x80) cut--;
    size_t space = cut;
    while (space > 0 && question[space] != ' ') space--;
    if (space > 0) cut = space;
    snprintf(out, cap, "%.*s", (int)cut, question);
}

static bool ask_blank(const char *text) {
    for (; *text; text++)
        if (!isspace((unsigned char)*text)) return false;
    return true;
}

static bool ask_text_field(const cJSON *obj, const char *key, const char **out) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(j) || !j->valuestring) return false;
    *out = j->valuestring;
    return true;
}

/* Builds the client protocol question list from an array of questions. On failure
 * returns NULL and writes the reason to err. */
static cJSON *ask_build_from(const cJSON *qs, char *err, size_t err_cap) {
    if (!cJSON_IsArray(qs) || cJSON_GetArraySize(qs) < 1) {
        snprintf(err, err_cap, "Error: 'questions' must be an array with 1 to %d questions", ASK_MAX_QUESTIONS);
        return NULL;
    }
    int count = cJSON_GetArraySize(qs);
    if (count > ASK_MAX_QUESTIONS) {
        snprintf(err, err_cap, "Error: at most %d questions per ask_user call (got %d)", ASK_MAX_QUESTIONS, count);
        return NULL;
    }
    cJSON *out = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        const cJSON *q = cJSON_GetArrayItem(qs, i);
        const char *text = NULL;
        if (!cJSON_IsObject(q) || !ask_text_field(q, "question", &text) || ask_blank(text)) {
            snprintf(err, err_cap, "Error: question %d needs a non-empty 'question' string", i + 1);
            cJSON_Delete(out);
            return NULL;
        }
        char header[ASK_HEADER_MAX + 1];
        const char *given = NULL;
        if (ask_text_field(q, "header", &given) && !ask_blank(given)) {
            snprintf(header, sizeof(header), "%.*s", ASK_HEADER_MAX, given);
        } else {
            ask_default_header(text, header, sizeof(header));
        }

        cJSON *options = cJSON_CreateArray();
        const cJSON *opts = cJSON_GetObjectItemCaseSensitive(q, "options");
        if (opts && !cJSON_IsNull(opts)) {
            if (!cJSON_IsArray(opts)) {
                snprintf(err, err_cap, "Error: question %d: 'options' must be an array", i + 1);
                cJSON_Delete(options); cJSON_Delete(out);
                return NULL;
            }
            int nopt = cJSON_GetArraySize(opts);
            if (nopt > ASK_MAX_OPTIONS) {
                snprintf(err, err_cap, "Error: question %d has %d options (at most %d)", i + 1, nopt, ASK_MAX_OPTIONS);
                cJSON_Delete(options); cJSON_Delete(out);
                return NULL;
            }
            for (int k = 0; k < nopt; k++) {
                const cJSON *o = cJSON_GetArrayItem(opts, k);
                const char *label = NULL;
                const char *desc = NULL;
                if (cJSON_IsString(o) && o->valuestring) {
                    label = o->valuestring;                       /* a plain string is the label */
                } else if (!cJSON_IsObject(o) || !ask_text_field(o, "label", &label)) {
                    label = NULL;
                }
                if (!label || ask_blank(label)) {
                    snprintf(err, err_cap, "Error: question %d option %d needs a non-empty 'label'", i + 1, k + 1);
                    cJSON_Delete(options); cJSON_Delete(out);
                    return NULL;
                }
                cJSON *opt = cJSON_CreateObject();
                cJSON_AddStringToObject(opt, "label", label);
                if (cJSON_IsObject(o) && ask_text_field(o, "description", &desc) && *desc)
                    cJSON_AddStringToObject(opt, "description", desc);
                cJSON_AddItemToArray(options, opt);
            }
        }

        const cJSON *multi = cJSON_GetObjectItemCaseSensitive(q, "multi_select");
        const cJSON *other = cJSON_GetObjectItemCaseSensitive(q, "allow_other");

        cJSON *question = cJSON_CreateObject();
        char id[16];
        snprintf(id, sizeof(id), "q%d", i + 1);
        cJSON_AddStringToObject(question, "id", id);
        cJSON_AddStringToObject(question, "header", header);
        cJSON_AddStringToObject(question, "question", text);
        cJSON_AddItemToObject(question, "options", options);
        cJSON_AddBoolToObject(question, "multiSelect", cJSON_IsTrue(multi));
        cJSON_AddBoolToObject(question, "isOther", other ? cJSON_IsTrue(other) : true);
        cJSON_AddBoolToObject(question, "isSecret", false);
        cJSON_AddItemToArray(out, question);
    }
    return out;
}

/* The model sometimes sends `questions` as a JSON string holding the array (or one question object).
 * Accept both; anything else is handled by ask_build_from. */
static cJSON *ask_build_questions(const cJSON *args, char *err, size_t err_cap) {
    const cJSON *raw = cJSON_GetObjectItemCaseSensitive(args, "questions");
    cJSON *parsed = NULL;
    cJSON *wrapped = NULL;
    const cJSON *qs = raw;
    if (cJSON_IsString(raw) && raw->valuestring) {
        parsed = cJSON_Parse(raw->valuestring);      /* cJSON skips leading and trailing whitespace */
        qs = parsed;
    }
    if (cJSON_IsObject(qs)) {
        wrapped = cJSON_CreateArray();
        cJSON_AddItemReferenceToArray(wrapped, (cJSON *)qs);
        qs = wrapped;
    }
    cJSON *out = ask_build_from(qs, err, err_cap);
    cJSON_Delete(wrapped);   /* references only: the parsed or argument item is not freed here */
    cJSON_Delete(parsed);
    return out;
}

static hola_tool_result_t *tool_ask_user(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    if (!hola_user_input_available())
        return hola_tool_result_new_error("Interactive questions are not available in this mode; ask in your reply instead.", 0);

    char err[256];
    cJSON *questions = ask_build_questions(args, err, sizeof(err));
    if (!questions) {
        char full[sizeof(err) + 512];
        snprintf(full, sizeof(full),
                 "%s\nA correct call looks like this (questions is a JSON array, each option is an object with a label):\n"
                 "{\"questions\":[{\"question\":\"Which database should I use?\",\"options\":[{\"label\":\"SQLite\"},{\"label\":\"Postgres\"}]}]}\n"
                 "Do not continue with the task until the user has answered; fix the call and ask again.", err);
        return hola_tool_result_new_error(full, 0);
    }

    char *questions_json = cJSON_PrintUnformatted(questions);
    char *answers_json = NULL;
    int rc = questions_json ? hola_user_input_ask(questions_json, &answers_json) : -1;
    free(questions_json);
    if (rc != 0) {
        cJSON_Delete(questions);
        return hola_tool_result_new_error("The question could not be delivered: the turn was interrupted or the client is gone.", 0);
    }

    cJSON *answers_root = cJSON_Parse(answers_json);
    free(answers_json);
    const cJSON *answers = cJSON_IsObject(answers_root)
        ? cJSON_GetObjectItemCaseSensitive(answers_root, "answers") : NULL;
    if (!cJSON_IsObject(answers)) {
        cJSON_Delete(answers_root);
        cJSON_Delete(questions);
        return hola_tool_result_new_error("Error: the user's answers could not be read", 0);
    }
    if (!answers->child) {
        cJSON_Delete(answers_root);
        cJSON_Delete(questions);
        return hola_tool_result_new_success("The user dismissed the question without answering. Continue with your best judgement or ask in plain text.");
    }

    /* One line per question: "- <header>: <answer>, <answer>". */
    size_t cap = 256, off = 0;
    char *text = malloc(cap);
    if (text) text[0] = '\0';
    int nq = cJSON_GetArraySize(questions);
    for (int i = 0; text && i < nq; i++) {
        const cJSON *q = cJSON_GetArrayItem(questions, i);
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(q, "id");
        const cJSON *header = cJSON_GetObjectItemCaseSensitive(q, "header");
        const cJSON *entry = cJSON_GetObjectItemCaseSensitive(answers, id->valuestring);
        const cJSON *picked = cJSON_GetObjectItemCaseSensitive(entry, "answers");
        char line[1024];
        int n = snprintf(line, sizeof(line), "- %s: ", header->valuestring);
        int picks = 0;
        const cJSON *a = cJSON_IsArray(picked) ? picked->child : NULL;
        for (; a && n > 0 && (size_t)n < sizeof(line); a = a->next) {
            if (!cJSON_IsString(a)) continue;
            n += snprintf(line + n, sizeof(line) - n, "%s%s", picks ? ", " : "", a->valuestring);
            picks++;
        }
        if (picks == 0 && n > 0 && (size_t)n < sizeof(line))
            n += snprintf(line + n, sizeof(line) - n, "(no answer)");
        if (n < 0) n = 0;
        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
        if (off + (size_t)n + 2 > cap) {
            cap = (off + (size_t)n + 2) * 2;
            char *grown = realloc(text, cap);
            if (!grown) { free(text); text = NULL; break; }
            text = grown;
        }
        memcpy(text + off, line, (size_t)n);
        off += (size_t)n;
        text[off++] = '\n';
        text[off] = '\0';
    }
    cJSON_Delete(answers_root);
    cJSON_Delete(questions);
    if (!text) return hola_tool_result_new_error("Error: out of memory", 0);
    hola_tool_result_t *res = hola_tool_result_new_success(text);
    free(text);
    return res;
}

static int reg(const char *name, const char *toolset, const char *desc, const char *params_json,
               hola_tool_metadata_t meta, hola_tool_handler_fn handler, hola_tool_registry_t *registry) {
    cJSON *params = cJSON_Parse(params_json);
    if (!params) {
        fprintf(stderr, "Warning: bad schema for tool %s\n", name);
        return -1;
    }
    hola_tool_schema_t schema = {
        .name = (char *)name,
        .description = (char *)desc,
        .parameters = params
    };
    int rc = hola_tool_registry_register(registry, name, toolset, &schema, &meta, handler, check_always, false, "🛠️", 0);
    cJSON_Delete(params);
    return rc;
}

int hola_plugin_register(hola_tool_registry_t *registry, hola_plugin_desc_t *out_desc) {
    if (!registry || !out_desc) return -1;
    out_desc->name = "coder-tools";
    out_desc->version = "0.1.0";
    out_desc->description = "Core file system, search, edit and execution tools for agentic coding";
    out_desc->api_version = HOLA_PLUGIN_API_VERSION;
    int rc = 0;
    rc |= reg("list_dir", "fs", "List files in one known directory. Not for discovering project structure; use project_search first.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Directory to list\"},\"recursive\":{\"type\":\"boolean\",\"description\":\"List recursively (limited depth)\"}},\"required\":[\"path\"]}", META_READ, tool_list_dir, registry);
    rc |= reg("read_file", "fs", "Read a bounded page of a text file (default 200 lines, up to 8 KiB). Follow the returned offset or byte_offset to continue; only an end-of-file marker means the file is complete. Always read before editing. To look at an image (PNG, JPEG, GIF or WebP), call this tool with its path, not a shell command: a vision model is then shown the picture in the next message.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"File path relative to the project root, e.g. ./src/main.c\"},\"max_bytes\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"Requested page byte limit; capped to fit inline tool context\"},\"byte_offset\":{\"type\":\"integer\",\"minimum\":0,\"description\":\"Byte continuation cursor returned for a long line; omit offset when using this\"},\"offset\":{\"type\":\"integer\",\"description\":\"First line (1-based)\"},\"limit\":{\"type\":\"integer\",\"description\":\"Line count\"}},\"required\":[\"path\"]}", META_READ, tool_read_file, registry);
    rc |= reg("search_code", "search", "Search project text files regardless of extension using regular expressions (including | alternation). Uses ripgrep and project ignore rules when available; reports no matches and invalid patterns explicitly. Returns at most 100 matching lines. To find where a function or type is defined, project_search (when listed) answers in one call.","{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Text or pattern to search for\"},\"path\":{\"type\":\"string\",\"description\":\"Root directory (default .)\"}},\"required\":[\"pattern\"]}", META_READ, tool_search_code, registry);
    rc |= reg("grep", "search", "Alias for search_code: search file text with a regular expression. To find where a function or type is defined, project_search (when listed) answers in one call.", "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Text or pattern to search for\"},\"path\":{\"type\":\"string\",\"description\":\"Root directory (default .)\"}},\"required\":[\"pattern\"]}", META_READ, tool_search_code, registry);
    rc |= reg("search_replace", "edit", "The primary tool for making precise code changes. Provide an exact contiguous 'search' string that exists in the file and the 'replace' text. This is safer and more reliable than full rewrites.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path of the existing file to edit, e.g. ./src/main.c\"},\"search\":{\"type\":\"string\",\"description\":\"Exact text to find and replace\"},\"replace\":{\"type\":\"string\",\"description\":\"Replacement text\"}},\"required\":[\"path\",\"search\",\"replace\"]}", META_PROJECT_WRITE, tool_search_replace, registry);
    rc |= reg("edit_file", "edit", "Make a precise edit by replacing an exact old_string with new_string. Takes a snapshot and returns a diff.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path of the existing file to edit, e.g. ./src/main.c\"},\"old_string\":{\"type\":\"string\",\"description\":\"Exact text currently in the file (must match once)\"},\"new_string\":{\"type\":\"string\",\"description\":\"Replacement text\"}},\"required\":[\"path\",\"old_string\",\"new_string\"]}", META_PROJECT_WRITE, tool_edit_file, registry);
    rc |= reg("apply_patch", "edit", "Apply a unified diff to a file. Takes a snapshot first.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path of the existing file to edit, e.g. ./src/main.c\"},\"diff\":{\"type\":\"string\",\"description\":\"Unified diff to apply to the file\"}},\"required\":[\"path\",\"diff\"]}", META_PROJECT_WRITE, tool_apply_patch, registry);
    rc |= reg("write_file", "edit", "Create a new file or completely overwrite an existing one. The 'path' parameter is REQUIRED and must be the exact relative or absolute file path. Prefer search_replace for modifications to existing code.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Exact file path to create or overwrite (required)\"},\"content\":{\"type\":\"string\",\"description\":\"Full file content\"}},\"required\":[\"path\",\"content\"]}", META_PROJECT_WRITE, tool_write_file, registry);
    rc |= reg("run_command", "exec", "Execute a shell command as a managed job. Quick commands return normally. If it is still running after wait_ms (default 30s), the process is NOT killed: run_command returns a job_id and you MUST monitor that same process with job_status instead of rerunning the command. For backward compatibility timeout_ms is an alias for wait_ms and no longer kills the process. hard_timeout_ms is the separate destructive safety ceiling (default 6h). Long output is paged: follow the continue note with job_status; tail:true reads the end.", "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\",\"description\":\"The shell command to run\"},\"wait_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":120000,\"description\":\"How long this tool call waits before yielding a live job_id. Does not kill the process. Default 30000.\"},\"timeout_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":120000,\"description\":\"Deprecated compatibility alias for wait_ms. It yields; it does NOT terminate the process.\"},\"hard_timeout_ms\":{\"type\":\"integer\",\"minimum\":1000,\"maximum\":86400000,\"description\":\"Actual destructive safety ceiling. Default 21600000 (6h). Use only when a real hard limit is appropriate.\"}},\"required\":[\"command\"]}", META_SHELL_EXEC, tool_run_command, registry);
    rc |= reg("job_status", "exec", "Monitor a managed command returned by run_command. This long-polls briefly and returns only NEW output since the previous poll. While state is running, keep calling job_status on the SAME job_id; never rerun the original command just to see progress. Long output is paged: follow the continue note with job_status; tail:true reads the end.", "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\",\"description\":\"job_id returned by run_command\"},\"wait_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":600000,\"description\":\"Long-poll duration before returning another running snapshot. Default 15000; up to 600000 for a long build or test run.\"},\"tail\":{\"type\":\"boolean\",\"description\":\"Read the last page and skip earlier unread output\"}},\"required\":[\"job_id\"]}", META_MONITOR, tool_job_status, registry);
    rc |= reg("job_stop", "exec", "Stop a managed command process group intentionally. Use only when the user asks to cancel or when there is clear evidence the job is hung; do not use this merely because a build is slow.", "{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\",\"description\":\"job_id returned by run_command\"}},\"required\":[\"job_id\"]}", META_SHELL_EXEC, tool_job_stop, registry);
    rc |= reg("list_snapshots", "snapshots", "List available file snapshots that can be rolled back.", "{\"type\":\"object\",\"properties\":{},\"required\":[]}", META_READ, tool_list_snapshots, registry);
    rc |= reg("rollback_snapshot", "snapshots", "Roll back a file snapshot by id.", "{\"type\":\"object\",\"properties\":{\"snapshot_id\":{\"type\":\"string\",\"description\":\"Snapshot id from list_snapshots\"}},\"required\":[\"snapshot_id\"]}", META_PROJECT_WRITE, tool_rollback_snapshot, registry);
    rc |= reg("create_plan", "plan", "Create a task plan for the current goal. Break complex requests into concrete subtasks.", "{\"type\":\"object\",\"properties\":{\"goal\":{\"type\":\"string\",\"description\":\"High-level goal\"},\"tasks\":{\"type\":\"array\",\"description\":\"Optional explicit subtasks\",\"items\":{\"type\":\"object\",\"properties\":{\"title\":{\"type\":\"string\"},\"description\":{\"type\":\"string\"},\"priority\":{\"type\":\"integer\"}},\"required\":[\"title\"]}}}},\"required\":[\"goal\"]}", META_PLAN_WRITE, tool_create_plan, registry);
    rc |= reg("list_tasks", "plan", "List the active task plan.", "{\"type\":\"object\",\"properties\":{},\"required\":[]}", META_PLAN_READ, tool_list_tasks, registry);
    rc |= reg("next_task", "plan", "Get the next pending task and mark it active.", "{\"type\":\"object\",\"properties\":{},\"required\":[]}", META_PLAN_WRITE, tool_next_task, registry);
    rc |= reg("mark_task_done", "plan", "Mark a task done by id.", "{\"type\":\"object\",\"properties\":{\"task_id\":{\"type\":\"string\",\"description\":\"Id of the task to mark done\"}},\"required\":[\"task_id\"]}", META_PLAN_WRITE, tool_mark_task_done, registry);
    rc |= reg("ask_user", "interact", "Ask the user one to four short multiple-choice questions when a decision is theirs to make and you cannot proceed sensibly without it. Prefer this over writing questions in your reply. Give 2-5 concrete options. The user can also type their own answer. Do not use it for things you can find out yourself.", "{\"type\":\"object\",\"properties\":{\"questions\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":4,\"description\":\"The questions, asked together\",\"items\":{\"type\":\"object\",\"properties\":{\"question\":{\"type\":\"string\",\"description\":\"The question, one sentence\"},\"header\":{\"type\":\"string\",\"maxLength\":24,\"description\":\"Short label shown above the question, up to 24 characters. Defaults to the start of the question.\"},\"options\":{\"type\":\"array\",\"maxItems\":6,\"description\":\"2-5 concrete choices. May be empty for a free-text answer.\",\"items\":{\"type\":\"object\",\"properties\":{\"label\":{\"type\":\"string\",\"description\":\"The choice\"},\"description\":{\"type\":\"string\",\"description\":\"Optional explanation of the choice\"}},\"required\":[\"label\"]}},\"multi_select\":{\"type\":\"boolean\",\"description\":\"Let the user pick more than one option\"},\"allow_other\":{\"type\":\"boolean\",\"description\":\"Let the user type their own answer (default true)\"}},\"required\":[\"question\"]}}},\"required\":[\"questions\"]}", META_READ, tool_ask_user, registry);
    return rc == 0 ? 0 : -1;
}
