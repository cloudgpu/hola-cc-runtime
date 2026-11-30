/*
 * hola_dir.c — Project workspace detection and .hola/ directory management.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/hola_dir.h"
#include "hola/fs.h"
#include <dirent.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_snapshots[PATH_MAX];
static char g_tasks[PATH_MAX];
static char g_config[PATH_MAX];
static char g_project_md[PATH_MAX];

static int path_join(char *out, size_t out_size, const char *base, const char *suffix) {
    size_t bl = strlen(base);
    size_t sl = strlen(suffix);
    if (bl + sl + 1 > out_size) return -1;
    memcpy(out, base, bl);
    memcpy(out + bl, suffix, sl + 1);
    return 0;
}

const char *hola_home_dir(void) {
    /* HOLA_HOME moves only Hola's own state (profiles, sessions, sign-in, host) without changing what HOME means to the
     * tools the agent runs, e.g. to keep a staging sign-in apart from the real one. */
    const char *override = getenv("HOLA_HOME");
    if (override && override[0] == '/') return override;
    const char *home = getenv("HOME");
    const char *userprofile = getenv("USERPROFILE");
    bool have_home = home && home[0];
    bool have_up = userprofile && userprofile[0];

    /* On Windows the MSYS runtime (and Git Bash) can set HOME to a POSIX path
     * such as /home/<user> that is not where the user keeps ~/.hola. When HOME
     * has no .hola directory but USERPROFILE does, use USERPROFILE so
     * profiles.json, skills and MCP config are found. Where USERPROFILE is
     * unset (Linux/macOS) this never changes the result. */
    if (have_home && have_up && strcmp(home, userprofile) != 0) {
        char a[PATH_MAX], b[PATH_MAX];
        if (path_join(a, sizeof(a), home, "/.hola") == 0 &&
            path_join(b, sizeof(b), userprofile, "/.hola") == 0 &&
            !hola_fs_is_dir(a) && hola_fs_is_dir(b))
            return userprofile;
    }
    if (have_home) return home;
    if (have_up) return userprofile;
    return NULL;
}

bool hola_dir_is_scratch(const char *path) {
    static const char *const scratch[] = {
        "/tmp", "/var/tmp", "/dev/shm", "/private/tmp", "/private/var/tmp", NULL
    };
    if (!path) return false;
    for (int i = 0; scratch[i]; i++)
        if (strcmp(path, scratch[i]) == 0) return true;
    return false;
}

char *hola_dir_find_project_root(const char *start_dir) {
    char start[PATH_MAX];
    if (start_dir && start_dir[0]) {
        if (!realpath(start_dir, start)) {
            if (getcwd(start, sizeof(start)) == NULL) return NULL;
        }
    } else {
        if (getcwd(start, sizeof(start)) == NULL) return NULL;
    }

    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", start);

    for (;;) {
        char probe[PATH_MAX];
        /* A scratch directory is never a project root, even if it holds a
         * .hola/.git/AGENTS.md; keep walking (and then fall back to the cwd). */
        if (hola_dir_is_scratch(cur)) break;
        if (path_join(probe, sizeof(probe), cur, "/.hola") == 0 && hola_fs_is_dir(probe)) return realpath(cur, NULL);
        if (path_join(probe, sizeof(probe), cur, "/.git") == 0 && hola_fs_is_dir(probe)) return realpath(cur, NULL);
        if (path_join(probe, sizeof(probe), cur, "/AGENTS.md") == 0 && hola_fs_is_file(probe)) return realpath(cur, NULL);

        char *slash = strrchr(cur, '/');
        if (!slash || slash == cur) break;
        *slash = '\0';
    }
    return NULL;
}

/* True when a .gitignore line is the bare ".hola/" (or "/.hola/") rule, which ignores all of hola's state. */
static bool gitignore_line_is_hola_dir(const char *line) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
    return (n == 6 && strncmp(line, ".hola/", 6) == 0) || (n == 7 && strncmp(line, "/.hola/", 7) == 0);
}

/* Appends the rules for hola's per-project state that the .gitignore does not cover yet. */
/* True when a folder above root (not root itself) holds .git, so root is a subfolder of a repo. */
static bool inside_parent_repo(const char *root) {
    char cur[PATH_MAX], probe[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", root);
    for (;;) {
        char *slash = strrchr(cur, '/');
        if (!slash || slash == cur) return false;
        *slash = '\0';
        if (path_join(probe, sizeof(probe), cur, "/.git") == 0 && (hola_fs_is_dir(probe) || hola_fs_is_file(probe))) return true;
    }
}

static void append_gitignore_if_needed(const char *root) {
    static const char *const rules[] = { ".hola/snapshots/", ".hola/knowledge/" };
    char path[PATH_MAX];
    if (inside_parent_repo(root)) return;
    if (path_join(path, sizeof(path), root, "/.gitignore") != 0) return;
    bool has[2] = { false, false };
    FILE *f = fopen(path, "rb");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            bool bare = gitignore_line_is_hola_dir(line);
            if (bare || strstr(line, rules[0])) has[0] = true;
            if (bare || strstr(line, rules[1])) has[1] = true;
        }
        fclose(f);
    }
    for (int i = 0; i < 2; i++) {
        if (has[i]) continue;
        f = fopen(path, "ab");
        if (!f) return;
        fputc('\n', f);
        fputs(rules[i], f);
        fputc('\n', f);
        fclose(f);
    }
}

int hola_dir_ensure(const char *root) {
    if (!root) return -1;
    char abs_root[PATH_MAX];
    if (!realpath(root, abs_root)) {
        if (root[0] == '/') snprintf(abs_root, sizeof(abs_root), "%s", root);
        else return -1;
    }

    if (path_join(g_snapshots, sizeof(g_snapshots), abs_root, "/.hola/snapshots") != 0) return -1;
    if (path_join(g_tasks,     sizeof(g_tasks),     abs_root, "/.hola/tasks")     != 0) return -1;
    if (path_join(g_config,    sizeof(g_config),    abs_root, "/.hola/config")    != 0) return -1;
    if (path_join(g_project_md,sizeof(g_project_md),abs_root, "/.hola/project.md")!= 0) return -1;

    if (hola_fs_mkdir_p(g_snapshots, 0755) != 0 && errno != EEXIST) return -1;
    if (hola_fs_mkdir_p(g_tasks, 0755)    != 0 && errno != EEXIST) return -1;
    if (hola_fs_mkdir_p(g_config, 0755)   != 0 && errno != EEXIST) return -1;

    append_gitignore_if_needed(abs_root);
    return 0;
}

const char *hola_dir_get_snapshots_path(void) {
    return g_snapshots;
}

const char *hola_dir_get_tasks_path(void) {
    return g_tasks;
}

const char *hola_dir_get_config_path(void) {
    return g_config;
}

const char *hola_dir_get_project_md_path(void) {
    return g_project_md;
}
