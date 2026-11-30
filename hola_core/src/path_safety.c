/*
 * path_safety.c — Project-root confinement and safe file path helpers.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/path_safety.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int hola_path_find_project_root(const char *start_path, char *out, size_t out_size) {
    char cwd[PATH_MAX];
    const char *start = start_path;
    if (!start || !*start) {
        if (!getcwd(cwd, sizeof(cwd))) return -1;
        start = cwd;
    }

    char buf[PATH_MAX];
    if (realpath(start, buf) == NULL) {
        /* Fallback: use start as-is */
        strncpy(buf, start, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
    }

    /* If start is a file, start from its directory. */
    struct stat st;
    if (stat(buf, &st) == 0 && !S_ISDIR(st.st_mode)) {
        char *last = strrchr(buf, '/');
        if (last) *last = '\0';
    }

    char probe[PATH_MAX * 2];
    for (;;) {
        int found = 0;
        snprintf(probe, sizeof(probe), "%s/.git", buf);
        struct stat st2;
        if (stat(probe, &st2) == 0) found = 1;
        if (!found) {
            snprintf(probe, sizeof(probe), "%s/.hola", buf);
            if (stat(probe, &st2) == 0) found = 1;
        }
        if (!found) {
            snprintf(probe, sizeof(probe), "%s/AGENTS.md", buf);
            if (stat(probe, &st2) == 0) found = 1;
        }
        if (found) {
            strncpy(out, buf, out_size - 1);
            out[out_size - 1] = '\0';
            return 0;
        }

        if (strcmp(buf, "/") == 0 || buf[0] == '\0') break;
        char *last = strrchr(buf, '/');
        if (!last) break;
        if (last == buf) {
            buf[1] = '\0';
        } else {
            *last = '\0';
        }
    }
    return -1;
}

/* Use stat or lstat? We want symlink-aware in detection but not resolve. Use stat. */

int hola_path_normalize(const char *path, char *out, size_t out_size) {
    if (!path || !out || out_size == 0) return -1;

    /* Try realpath first so symlinked components (e.g. macOS /tmp -> /private/tmp)
       are resolved consistently with what stat/fopen actually see. */
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        if (strlen(resolved) < out_size) {
            strcpy(out, resolved);
            return 0;
        }
    }

    /* Fall back to manual normalization for paths that don't exist yet. */
    char tmp[PATH_MAX];
    if (path[0] != '/') {
        if (!getcwd(tmp, sizeof(tmp))) return -1;
        size_t cwd_len = strlen(tmp);
        if (cwd_len + 1 + strlen(path) >= sizeof(tmp)) return -1;
        tmp[cwd_len] = '/';
        strcpy(tmp + cwd_len + 1, path);
    } else {
        strncpy(tmp, path, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
    }

    char *parts[PATH_MAX / 2];
    int n = 0;
    char *copy = strdup(tmp);
    if (!copy) return -1;

    char *save = NULL;
    char *tok = strtok_r(copy, "/", &save);
    while (tok) {
        if (strcmp(tok, ".") == 0) {
            /* skip */
        } else if (strcmp(tok, "..") == 0) {
            if (n > 0) n--;
        } else {
            parts[n++] = tok;
        }
        tok = strtok_r(NULL, "/", &save);
    }

    size_t off = 0;
    out[off++] = '/';
    for (int i = 0; i < n; i++) {
        size_t len = strlen(parts[i]);
        if (off + len + 1 >= out_size) { free(copy); return -1; }
        memcpy(out + off, parts[i], len);
        off += len;
        if (i < n - 1) out[off++] = '/';
    }
    out[off] = '\0';
    free(copy);
    return 0;
}

bool hola_path_within_root(const char *path, const char *root) {
    if (!path || !root) return false;
    char np[PATH_MAX], nr[PATH_MAX];
    if (hola_path_normalize(path, np, sizeof(np)) != 0) return false;
    if (hola_path_normalize(root, nr, sizeof(nr)) != 0) return false;

    size_t rlen = strlen(nr);
    if (rlen == 1 && nr[0] == '/') {
        /* root is filesystem root — allow everything (but caller shouldn't use this) */
        return true;
    }
    size_t plen = strlen(np);
    if (plen < rlen) return false;
    if (strncmp(np, nr, rlen) != 0) return false;
    /* Must be a directory boundary */
    if (plen == rlen) return true;
    return np[rlen] == '/';
}

bool hola_path_is_binary(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\0') return true;
    }
    return false;
}

bool hola_path_is_safe(const char *path, const char *root,
                       char *err, size_t err_size) {
    if (!path || !*path) {
        snprintf(err, err_size, "path is empty");
        return false;
    }
    if (strchr(path, '\0') != path + strlen(path)) {
        snprintf(err, err_size, "path contains null bytes");
        return false;
    }
    char norm[PATH_MAX];
    if (hola_path_normalize(path, norm, sizeof(norm)) != 0) {
        snprintf(err, err_size, "failed to normalize path");
        return false;
    }
    if (strstr(norm, "/.git/") != NULL || strcmp(norm, "/.git") == 0) {
        snprintf(err, err_size, "refusing to touch .git internals");
        return false;
    }
    if (root && !hola_path_within_root(norm, root)) {
        snprintf(err, err_size, "path escapes project root: %s", norm);
        return false;
    }
    return true;
}
