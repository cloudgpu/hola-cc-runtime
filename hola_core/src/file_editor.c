/*
 * file_editor.c — Safe, diff-aware file editing API used by tools.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/file_editor.h"
#include "hola/diff_patch.h"
#include "hola/path_safety.h"
#include "hola/snapshot.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "hola/fs.h"

#define DEFAULT_MAX_READ (1024 * 1024)

static int path_join2(char *out, size_t out_size, const char *a, const char *b) {
    size_t al = strlen(a), bl = strlen(b);
    if (al + bl + 1 > out_size) return -1;
    memcpy(out, a, al);
    memcpy(out + al, b, bl + 1);
    return 0;
}

static hola_file_editor_result_t *result_new(void) {
    hola_file_editor_result_t *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->success = false;
    return r;
}

static char *read_file_or_empty(const char *path) {
    char *c = hola_read_file(path, 0, NULL);
    return c ? c : strdup("");
}

static bool atomic_write(const char *path, const char *data, size_t len) {
    char dir[PATH_MAX];
    const char *last_slash = strrchr(path, '/');
    if (last_slash) {
        size_t dlen = last_slash - path;
        if (dlen >= sizeof(dir)) return false;
        memcpy(dir, path, dlen);
        dir[dlen] = '\0';
    } else {
        strcpy(dir, ".");
    }

    char tmp[PATH_MAX];
    if (path_join2(tmp, sizeof(tmp), dir, "/.hola-write-XXXXXX") != 0) return false;
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w < 0) { close(fd); unlink(tmp); return false; }
        written += (size_t)w;
    }
    if (fsync(fd) != 0) { close(fd); unlink(tmp); return false; }
    close(fd);

    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static char *find_root(void) {
    char root[PATH_MAX];
    if (hola_path_find_project_root(NULL, root, sizeof(root)) == 0) return strdup(root);
    return NULL;
}

static hola_file_editor_result_t *do_write(const char *path,
                                           const char *old_text,
                                           const char *new_text,
                                           const char *task_id,
                                           const char *action) {
    hola_file_editor_result_t *r = result_new();
    if (!r) return NULL;
    r->path = strdup(path);

    char *root = find_root();
    if (!root) {
        r->error = strdup("No project root found; cannot snapshot edits");
        return r;
    }

    char *diff = hola_diff_text(old_text ? old_text : "", new_text ? new_text : "",
                                path, path);
    hola_snapshot_options_t opt = {0};
    opt.project_root = root;
    opt.task_id = task_id;
    opt.action = action;
    opt.diff = diff ? diff : "";
    const char *files[1] = { path };
    r->snapshot_id = hola_snapshot_take(&opt, files, 1);

    size_t len = new_text ? strlen(new_text) : 0;
    bool ok = atomic_write(path, new_text ? new_text : "", len);
    if (!ok) {
        free(r->snapshot_id);
        r->snapshot_id = NULL;
        free(diff);
        free(root);
        r->error = strdup("Failed to write file atomically");
        return r;
    }

    r->success = true;
    r->diff = diff ? diff : strdup("");
    r->bytes_written = len;
    free(root);
    return r;
}

hola_file_editor_result_t *hola_file_editor_read(const char *path, size_t max_bytes) {
    hola_file_editor_result_t *r = result_new();
    if (!r) return NULL;
    r->path = strdup(path);

    if (hola_path_is_binary(path)) {
        r->error = strdup("Refusing to read binary file");
        return r;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        r->error = strdup(strerror(errno));
        return r;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); r->error = strdup("seek failed"); return r; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); r->error = strdup("tell failed"); return r; }
    rewind(f);

    size_t limit = max_bytes > 0 ? max_bytes : DEFAULT_MAX_READ;
    size_t to_read = (size_t)sz;
    if (to_read > limit) to_read = limit;
    char *buf = malloc(to_read + 1);
    if (!buf) { fclose(f); r->error = strdup("out of memory"); return r; }
    size_t n = fread(buf, 1, to_read, f);
    fclose(f);
    buf[n] = '\0';
    r->success = true;
    r->diff = buf;
    r->bytes_written = n;
    return r;
}

hola_file_editor_result_t *hola_file_editor_write(const char *path,
                                                  const char *content,
                                                  const char *task_id) {
    char *old = read_file_or_empty(path);
    hola_file_editor_result_t *r = do_write(path, old, content, task_id, "write_file");
    free(old);
    return r;
}

hola_file_editor_result_t *hola_file_editor_edit(const char *path,
                                                 const char *old_string,
                                                 const char *new_string,
                                                 const char *task_id) {
    hola_file_editor_result_t *r = result_new();
    if (!r) return NULL;
    r->path = strdup(path);

    if (!old_string || !new_string) {
        r->error = strdup("old_string and new_string are required");
        return r;
    }

    char *old = read_file_or_empty(path);
    char *match = strstr(old, old_string);
    if (!match) {
        free(old);
        r->error = strdup("old_string not found in file");
        return r;
    }

    size_t before = (size_t)(match - old);
    size_t old_len = strlen(old);
    size_t os_len = strlen(old_string);
    size_t ns_len = strlen(new_string);
    size_t new_len = before + ns_len + (old_len - before - os_len) + 1;
    char *new_text = malloc(new_len);
    if (!new_text) { free(old); r->error = strdup("out of memory"); return r; }
    memcpy(new_text, old, before);
    memcpy(new_text + before, new_string, ns_len);
    memcpy(new_text + before + ns_len, old + before + os_len,
           old_len - before - os_len);
    new_text[new_len - 1] = '\0';

    free(r->path);
    free(r);
    r = do_write(path, old, new_text, task_id, "edit_file");
    free(old);
    free(new_text);
    return r;
}

hola_file_editor_result_t *hola_file_editor_apply_patch(const char *path,
                                                        const char *patch_text,
                                                        const char *task_id) {
    hola_file_editor_result_t *r = result_new();
    if (!r) return NULL;
    r->path = strdup(path);

    if (!patch_text) {
        r->error = strdup("patch_text is required");
        return r;
    }

    char *old = read_file_or_empty(path);
    size_t fail_line = 0;
    char *new_text = hola_patch_apply(old, patch_text, &fail_line);
    if (!new_text) {
        free(old);
        char msg[256];
        snprintf(msg, sizeof(msg), "Patch failed around line %zu", fail_line);
        r->error = strdup(msg);
        return r;
    }

    free(r->path);
    free(r);
    r = do_write(path, old, new_text, task_id, "apply_patch");
    free(old);
    free(new_text);
    return r;
}

void hola_file_editor_result_free(hola_file_editor_result_t *res) {
    if (!res) return;
    free(res->path);
    free(res->snapshot_id);
    free(res->diff);
    free(res->error);
    free(res);
}
