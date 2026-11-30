/*
 * snapshot.c — Reversible file snapshots for agent edits.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/snapshot.h"
#include "hola/path_safety.h"
#include "cJSON.h"
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "hola/fs.h"

static int join2(char *out, size_t out_size, const char *a, const char *b) {
    size_t al = strlen(a), bl = strlen(b);
    if (al + bl + 1 > out_size) return -1;
    memcpy(out, a, al);
    memcpy(out + al, b, bl + 1);
    return 0;
}

static int join3(char *out, size_t out_size, const char *a, const char *b, const char *c) {
    size_t al = strlen(a), bl = strlen(b), cl = strlen(c);
    if (al + bl + cl + 1 > out_size) return -1;
    memcpy(out, a, al);
    memcpy(out + al, b, bl);
    memcpy(out + al + bl, c, cl + 1);
    return 0;
}

static void snapshot_dir(const char *root, const char *id, char *out, size_t out_size) {
    if (join3(out, out_size, root, "/.hola/snapshots/", id) != 0) out[0] = '\0';
}

static bool write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t written = fwrite(data, 1, len, f);
    fclose(f);
    return written == len;
}

static bool copy_file(const char *src, const char *dst) {
    char *data = hola_read_file(src, 16 * 1024 * 1024, NULL);
    if (!data) return false;
    bool ok = write_file(dst, data, strlen(data));
    free(data);
    return ok;
}

static char *relative_under(const char *root, const char *path) {
    char nr[PATH_MAX], np[PATH_MAX];
    if (hola_path_normalize(root, nr, sizeof(nr)) != 0) return NULL;
    if (hola_path_normalize(path, np, sizeof(np)) != 0) return NULL;
    size_t rlen = strlen(nr);
    if (strncmp(np, nr, rlen) != 0 || (np[rlen] != '/' && np[rlen] != '\0'))
        return NULL;
    const char *rel = np + rlen;
    while (*rel == '/') rel++;
    return strdup(rel);
}

static char *snapshot_id(void) {
    char *id = malloc(64);
    if (!id) return NULL;
    snprintf(id, 64, "snap-%lu-%u", (unsigned long)time(NULL), (unsigned)rand());
    return id;
}

static cJSON *file_metadata(const char *path, bool existed, const char *rel) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "path", path);
    cJSON_AddStringToObject(j, "relative", rel);
    cJSON_AddBoolToObject(j, "existed", existed);
    return j;
}

char *hola_snapshot_take(const hola_snapshot_options_t *opt,
                         const char *const *files,
                         size_t file_count) {
    if (!opt || !opt->project_root || !files || file_count == 0) return NULL;

    char root[PATH_MAX];
    if (hola_path_normalize(opt->project_root, root, sizeof(root)) != 0) return NULL;

    /* Ensure .hola/snapshots exists */
    char hola_dir[PATH_MAX];
    if (join2(hola_dir, sizeof(hola_dir), root, "/.hola") != 0) {
        return NULL;
    }
    mkdir(hola_dir, 0755);

    char *id = snapshot_id();
    if (!id) return NULL;

    char dir[PATH_MAX];
    snapshot_dir(root, id, dir, sizeof(dir));
    hola_fs_mkdir_p(dir, 0755);

    char files_dir[PATH_MAX + 16];
    if (join2(files_dir, sizeof(files_dir), dir, "/files") != 0) {
        free(id);
        return NULL;
    }
    hola_fs_mkdir_p(files_dir, 0755);

    size_t maxb = opt->max_file_bytes > 0 ? opt->max_file_bytes : 1024 * 1024;
    bool skip_bin = opt->skip_binary;

    cJSON *meta = cJSON_CreateObject();
    cJSON_AddStringToObject(meta, "id", id);
    cJSON_AddStringToObject(meta, "created_at", ""); /* filled below */
    {
        time_t now = time(NULL);
        char ts[64];
        struct tm *tm = localtime(&now);
        strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", tm);
        cJSON_ReplaceItemInObject(meta, "created_at", cJSON_CreateString(ts));
    }
    if (opt->task_id) cJSON_AddStringToObject(meta, "task_id", opt->task_id);
    if (opt->action) cJSON_AddStringToObject(meta, "action", opt->action);
    if (opt->diff) cJSON_AddStringToObject(meta, "diff", opt->diff);
    cJSON *file_arr = cJSON_CreateArray();

    for (size_t i = 0; i < file_count; i++) {
        const char *path = files[i];
        if (!path || !*path) continue;

        char *rel = relative_under(root, path);
        if (!rel) {
            free(rel);
            continue;
        }

        struct stat st;
        bool existed = (stat(path, &st) == 0);
        if (existed) {
            if (skip_bin && hola_path_is_binary(path)) {
                cJSON_AddItemToArray(file_arr, file_metadata(path, true, rel));
                free(rel);
                continue;
            }
            if ((size_t)st.st_size > maxb) {
                cJSON_AddItemToArray(file_arr, file_metadata(path, true, rel));
                free(rel);
                continue;
            }

            char dst[PATH_MAX * 2];
            if (join3(dst, sizeof(dst), dir, "/files/", rel) != 0) {
                free(rel);
                continue;
            }
            hola_fs_mkdir_p(dst, 0755);
            /* hola_fs_mkdir_p created a directory named dst; remove it so we can write file */
            rmdir(dst);
            copy_file(path, dst);
        }
        cJSON_AddItemToArray(file_arr, file_metadata(path, existed, rel));
        free(rel);
    }
    cJSON_AddItemToObject(meta, "files", file_arr);

    char meta_path[PATH_MAX + 32];
    if (join2(meta_path, sizeof(meta_path), dir, "/metadata.json") != 0) {
        cJSON_Delete(meta);
        free(id);
        return NULL;
    }
    char *meta_str = cJSON_Print(meta);
    if (meta_str) {
        write_file(meta_path, meta_str, strlen(meta_str));
        free(meta_str);
    }
    cJSON_Delete(meta);

    return id;
}

char *hola_snapshot_rollback(const char *project_root, const char *snapshot_id) {
    if (!project_root || !snapshot_id) return NULL;
    char root[PATH_MAX];
    if (hola_path_normalize(project_root, root, sizeof(root)) != 0) return NULL;

    char dir[PATH_MAX];
    snapshot_dir(root, snapshot_id, dir, sizeof(dir));

    char meta_path[PATH_MAX + 32];
    if (join2(meta_path, sizeof(meta_path), dir, "/metadata.json") != 0) {
        char *err = malloc(256);
        snprintf(err, 256, "Snapshot %s not found", snapshot_id);
        return err;
    }
    char *meta_str = hola_read_file(meta_path, 16 * 1024 * 1024, NULL);
    if (!meta_str) {
        char *err = malloc(256);
        snprintf(err, 256, "Snapshot %s not found", snapshot_id);
        return err;
    }

    cJSON *meta = cJSON_Parse(meta_str);
    free(meta_str);
    if (!meta) return strdup("Failed to parse snapshot metadata");

    cJSON *files = cJSON_GetObjectItemCaseSensitive(meta, "files");
    size_t restored = 0, skipped = 0;

    cJSON *item;
    cJSON_ArrayForEach(item, files) {
        cJSON *path_j = cJSON_GetObjectItemCaseSensitive(item, "path");
        cJSON *rel_j = cJSON_GetObjectItemCaseSensitive(item, "relative");
        cJSON *existed_j = cJSON_GetObjectItemCaseSensitive(item, "existed");
        if (!cJSON_IsString(path_j) || !cJSON_IsString(rel_j)) continue;

        const char *orig = path_j->valuestring;
        const char *rel = rel_j->valuestring;
        bool existed = cJSON_IsTrue(existed_j);

        if (!existed) {
            unlink(orig);
            skipped++;
            continue;
        }

        char backup[PATH_MAX * 2];
        if (join3(backup, sizeof(backup), dir, "/files/", rel) != 0) {
            skipped++;
            continue;
        }
        if (access(backup, F_OK) != 0) {
            skipped++;
            continue;
        }

        if (copy_file(backup, orig)) restored++;
        else skipped++;
    }

    cJSON_Delete(meta);

    char *msg = malloc(256);
    snprintf(msg, 256, "Rolled back snapshot %s: %zu file(s) restored, %zu skipped",
             snapshot_id, restored, skipped);
    return msg;
}

char *hola_snapshot_list(const char *project_root) {
    if (!project_root) return NULL;
    char root[PATH_MAX];
    if (hola_path_normalize(project_root, root, sizeof(root)) != 0) return NULL;

    char snap_dir[PATH_MAX];
    if (join2(snap_dir, sizeof(snap_dir), root, "/.hola/snapshots") != 0)
        return strdup("No snapshots yet.");
    DIR *d = opendir(snap_dir);
    if (!d) return strdup("No snapshots yet.");

    size_t cap = 4096;
    char *out = malloc(cap);
    size_t off = 0;
    off += snprintf(out + off, cap - off, "Snapshots under %s:\n", snap_dir);

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char meta[PATH_MAX + 32];
        if (join3(meta, sizeof(meta), snap_dir, "/", ent->d_name) != 0) continue;
        if (join2(meta + strlen(meta), sizeof(meta) - strlen(meta), "", "/metadata.json") != 0) continue;
        char *meta_str = hola_read_file(meta, 16 * 1024 * 1024, NULL);
        if (!meta_str) continue;
        cJSON *j = cJSON_Parse(meta_str);
        free(meta_str);
        if (!j) continue;
        cJSON *ts = cJSON_GetObjectItemCaseSensitive(j, "created_at");
        cJSON *action = cJSON_GetObjectItemCaseSensitive(j, "action");
        cJSON *files = cJSON_GetObjectItemCaseSensitive(j, "files");
        int nfiles = cJSON_IsArray(files) ? cJSON_GetArraySize(files) : 0;
        off += snprintf(out + off, cap - off, "  %s  %s  %s  (%d files)\n",
                        ent->d_name,
                        cJSON_IsString(ts) ? ts->valuestring : "?",
                        cJSON_IsString(action) ? action->valuestring : "?",
                        nfiles);
        cJSON_Delete(j);
        if (off > cap - 256) break;
    }
    closedir(d);
    return out;
}
