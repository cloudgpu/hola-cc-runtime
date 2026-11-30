/*
 * diff_patch.c — Simple unified-diff generation and application.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/diff_patch.h"
#include "hola/command_runner.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    return w == len;
}

static int make_temp(const char *prefix, char *path, size_t path_size) {
    snprintf(path, path_size, "/tmp/%s-XXXXXX", prefix);
    int fd = mkstemp(path);
    return fd;
}

char *hola_diff_text(const char *old_text, const char *new_text,
                     const char *old_label, const char *new_label) {
    char old_path[256], new_path[256];
    int old_fd = make_temp("hola-diff-old", old_path, sizeof(old_path));
    int new_fd = make_temp("hola-diff-new", new_path, sizeof(new_path));
    if (old_fd < 0 || new_fd < 0) {
        if (old_fd >= 0) { close(old_fd); unlink(old_path); }
        if (new_fd >= 0) { close(new_fd); unlink(new_path); }
        return NULL;
    }
    close(old_fd);
    close(new_fd);

    write_file(old_path, old_text ? old_text : "", old_text ? strlen(old_text) : 0);
    write_file(new_path, new_text ? new_text : "", new_text ? strlen(new_text) : 0);

    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "diff -u --label '%s' --label '%s' '%s' '%s'",
             old_label ? old_label : "a", new_label ? new_label : "b",
             old_path, new_path);

    hola_command_options_t opt = hola_command_options_default();
    opt.risk = HOLA_RISK_SAFE;
    opt.capture_stderr = true;
    hola_command_result_t *res = hola_command_run(cmd, &opt);

    unlink(old_path);
    unlink(new_path);

    if (!res) return NULL;
    /* diff exits 1 when files differ, which is expected. */
    if (res->exit_code != 0 && res->exit_code != 1) {
        hola_command_result_free(res);
        return NULL;
    }

    char *out = res->output ? strdup(res->output) : strdup("");
    hola_command_result_free(res);
    return out;
}

/* ------------------------------------------------------------------ */
/* Patch apply                                                        */
/* ------------------------------------------------------------------ */

typedef struct line_array {
    char **lines;
    size_t count;
    size_t cap;
} line_array_t;

static line_array_t split_lines(const char *text) {
    line_array_t arr = {0};
    if (!text) return arr;
    arr.cap = 64;
    arr.lines = malloc(arr.cap * sizeof(char *));
    if (!arr.lines) return arr;

    const char *p = text;
    while (*p) {
        const char *end = p;
        while (*end && *end != '\n') end++;
        size_t len = end - p;
        char *line = malloc(len + 1);
        memcpy(line, p, len);
        line[len] = '\0';
        if (arr.count >= arr.cap) {
            arr.cap *= 2;
            arr.lines = realloc(arr.lines, arr.cap * sizeof(char *));
        }
        arr.lines[arr.count++] = line;
        if (*end == '\n') end++;
        p = end;
    }
    return arr;
}

static void free_lines(line_array_t *arr) {
    if (!arr) return;
    for (size_t i = 0; i < arr->count; i++) free(arr->lines[i]);
    free(arr->lines);
    arr->lines = NULL;
    arr->count = 0;
}

static char *join_lines(line_array_t *arr) {
    size_t total = 0;
    for (size_t i = 0; i < arr->count; i++) total += strlen(arr->lines[i]) + 1;
    char *out = malloc(total + 1);
    if (!out) return NULL;
    size_t off = 0;
    for (size_t i = 0; i < arr->count; i++) {
        size_t len = strlen(arr->lines[i]);
        memcpy(out + off, arr->lines[i], len);
        off += len;
        out[off++] = '\n';
    }
    out[off] = '\0';
    return out;
}

static int parse_hunk_header(const char *line, int *old_start, int *old_len,
                             int *new_start, int *new_len) {
    return sscanf(line, "@@ -%d,%d +%d,%d @@", old_start, old_len, new_start, new_len);
}

char *hola_patch_apply(const char *old_text, const char *diff_text,
                       size_t *out_failure_line) {
    if (!old_text || !diff_text) return NULL;
    line_array_t old = split_lines(old_text);
    line_array_t out = {0};
    out.cap = old.count + 64;
    out.lines = malloc(out.cap * sizeof(char *));

    line_array_t diff = split_lines(diff_text);
    size_t old_idx = 0;
    bool in_hunk = false;
    int h_old_start = 0, h_old_len = 0, h_new_start = 0, h_new_len = 0;
    int h_old_consumed = 0, h_new_emitted = 0;

    for (size_t i = 0; i < diff.count; i++) {
        const char *line = diff.lines[i];
        if (strncmp(line, "@@ -", 4) == 0) {
            /* Flush any remaining old lines before this hunk if not already consumed */
            if (in_hunk) {
                while (h_old_consumed < h_old_len && old_idx < old.count) {
                    /* Should not happen with well-formed patch */
                    if (out.count >= out.cap) {
                        out.cap *= 2;
                        out.lines = realloc(out.lines, out.cap * sizeof(char *));
                    }
                    out.lines[out.count++] = strdup(old.lines[old_idx++]);
                    h_old_consumed++;
                    h_new_emitted++;
                }
            }
            if (parse_hunk_header(line, &h_old_start, &h_old_len,
                                  &h_new_start, &h_new_len) < 4) {
                if (out_failure_line) *out_failure_line = i + 1;
                goto fail;
            }
            old_idx = h_old_start - 1;
            in_hunk = true;
            h_old_consumed = 0;
            h_new_emitted = 0;
            continue;
        }
        if (!in_hunk) continue; /* skip headers */

        if (h_old_consumed >= h_old_len && h_new_emitted >= h_new_len) {
            /* Hunk already complete, treat as header-ish */
            continue;
        }

        if (line[0] == ' ') {
            /* Context line must match */
            if (old_idx >= old.count || strcmp(old.lines[old_idx], line + 1) != 0) {
                if (out_failure_line) *out_failure_line = i + 1;
                goto fail;
            }
            if (out.count >= out.cap) {
                out.cap *= 2;
                out.lines = realloc(out.lines, out.cap * sizeof(char *));
            }
            out.lines[out.count++] = strdup(old.lines[old_idx++]);
            h_old_consumed++;
            h_new_emitted++;
        } else if (line[0] == '-') {
            if (old_idx >= old.count || strcmp(old.lines[old_idx], line + 1) != 0) {
                if (out_failure_line) *out_failure_line = i + 1;
                goto fail;
            }
            old_idx++;
            h_old_consumed++;
        } else if (line[0] == '+') {
            if (out.count >= out.cap) {
                out.cap *= 2;
                out.lines = realloc(out.lines, out.cap * sizeof(char *));
            }
            out.lines[out.count++] = strdup(line + 1);
            h_new_emitted++;
        } else if (line[0] == '\\') {
            /* "\ No newline at end of file" marker; ignore */
        }
    }

    /* Append remaining old lines */
    while (old_idx < old.count) {
        if (out.count >= out.cap) {
            out.cap *= 2;
            out.lines = realloc(out.lines, out.cap * sizeof(char *));
        }
        out.lines[out.count++] = strdup(old.lines[old_idx++]);
    }

    free_lines(&old);
    free_lines(&diff);
    char *result = join_lines(&out);
    free_lines(&out);
    return result;

fail:
    free_lines(&old);
    free_lines(&diff);
    free_lines(&out);
    return NULL;
}
