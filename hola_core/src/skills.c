/*
 * skills.c — Skill loading, activation, and persistence for Hola Agent.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/skills.h"
#include "hola/hola_dir.h"
#include "cJSON.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "hola/fs.h"
#include "hola/strbuf.h"

struct hola_skill {
    char *name;
    char *version;
    char *description;
    char *prompt;          /* SKILL.md content */
    char **toolsets;       /* NULL-terminated */
    char **mcp_servers;    /* NULL-terminated */
    bool active;
};

struct hola_skills {
    hola_skill_t **items;
    size_t count;
    size_t capacity;
    int refcount;
};

static char **json_string_array_dup(cJSON *arr) {
    if (!cJSON_IsArray(arr)) return NULL;
    size_t n = cJSON_GetArraySize(arr);
    char **out = calloc(n + 1, sizeof(char *));
    if (!out) return NULL;
    size_t k = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        if (cJSON_IsString(item) && item->valuestring) {
            out[k++] = strdup(item->valuestring);
        }
    }
    out[k] = NULL;
    return out;
}

static hola_skill_t *skill_load(const char *dir, const char *name) {
    char skill_md_path[4096];
    char skill_json_path[4096];
    snprintf(skill_md_path, sizeof(skill_md_path), "%s/%s/SKILL.md", dir, name);
    snprintf(skill_json_path, sizeof(skill_json_path), "%s/%s/skill.json", dir, name);

    if (!hola_fs_is_file(skill_md_path)) return NULL;

    hola_skill_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->name = strdup(name);
    s->version = strdup("0.1.0");
    s->description = strdup("");
    s->prompt = hola_read_file(skill_md_path, 0, NULL);
    if (!s->prompt) { free(s); return NULL; }

    if (hola_fs_is_file(skill_json_path)) {
        char *data = hola_read_file(skill_json_path, 0, NULL);
        if (data) {
            cJSON *j = cJSON_Parse(data);
            free(data);
            if (j) {
                cJSON *v = cJSON_GetObjectItemCaseSensitive(j, "version");
                if (cJSON_IsString(v) && v->valuestring) {
                    free(s->version);
                    s->version = strdup(v->valuestring);
                }
                cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "description");
                if (cJSON_IsString(d) && d->valuestring) {
                    free(s->description);
                    s->description = strdup(d->valuestring);
                }
                cJSON *t = cJSON_GetObjectItemCaseSensitive(j, "toolsets");
                s->toolsets = json_string_array_dup(t);
                cJSON *m = cJSON_GetObjectItemCaseSensitive(j, "mcp_servers");
                s->mcp_servers = json_string_array_dup(m);
                cJSON_Delete(j);
            }
        }
    }
    return s;
}

static void skill_free(hola_skill_t *s) {
    if (!s) return;
    free(s->name);
    free(s->version);
    free(s->description);
    free(s->prompt);
    if (s->toolsets) {
        for (size_t i = 0; s->toolsets[i]; i++) free(s->toolsets[i]);
        free(s->toolsets);
    }
    if (s->mcp_servers) {
        for (size_t i = 0; s->mcp_servers[i]; i++) free(s->mcp_servers[i]);
        free(s->mcp_servers);
    }
    free(s);
}

hola_skills_t *hola_skills_new(void) {
    hola_skills_t *skills = calloc(1, sizeof(*skills));
    if (!skills) return NULL;
    skills->refcount = 1;
    skills->capacity = 8;
    skills->items = calloc(skills->capacity, sizeof(*skills->items));
    if (!skills->items) { free(skills); return NULL; }
    return skills;
}

hola_skills_t *hola_skills_ref(hola_skills_t *skills) {
    if (skills) skills->refcount++;
    return skills;
}

void hola_skills_free(hola_skills_t *skills) {
    if (!skills) return;
    if (--skills->refcount > 0) return;
    for (size_t i = 0; i < skills->count; i++) skill_free(skills->items[i]);
    free(skills->items);
    free(skills);
}

static int skills_append(hola_skills_t *skills, hola_skill_t *s) {
    if (skills->count >= skills->capacity) {
        size_t new_cap = skills->capacity * 2;
        hola_skill_t **new_items = realloc(skills->items, new_cap * sizeof(*new_items));
        if (!new_items) return -1;
        skills->items = new_items;
        skills->capacity = new_cap;
    }
    skills->items[skills->count++] = s;
    return 0;
}

int hola_skills_load_directory(hola_skills_t *skills, const char *dir) {
    if (!skills || !dir) return -1;
    if (!hola_fs_is_dir(dir)) return 0;

    DIR *d = opendir(dir);
    if (!d) return -1;

    int loaded = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char subpath[4096];
        snprintf(subpath, sizeof(subpath), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(subpath, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        hola_skill_t *s = skill_load(dir, ent->d_name);
        if (!s) continue;

        /* Replace existing skill with same name. */
        for (size_t i = 0; i < skills->count; i++) {
            if (strcmp(skills->items[i]->name, s->name) == 0) {
                skill_free(skills->items[i]);
                skills->items[i] = s;
                loaded++;
                s = NULL;
                break;
            }
        }
        if (s) {
            if (skills_append(skills, s) != 0) {
                skill_free(s);
                closedir(d);
                return -1;
            }
            loaded++;
        }
    }
    closedir(d);
    return loaded;
}

int hola_skills_load_search_paths(hola_skills_t *skills, const char *paths) {
    if (!skills || !paths) return -1;
    int total = 0;
    char *buf = strdup(paths);
    if (!buf) return -1;
    char *p = buf;
    while (*p) {
        char *end = strchr(p, ':');
        if (end) *end = '\0';
        if (*p) {
            int n = hola_skills_load_directory(skills, p);
            if (n > 0) total += n;
        }
        if (!end) break;
        p = end + 1;
    }
    free(buf);
    return total;
}

size_t hola_skills_count(const hola_skills_t *skills) {
    return skills ? skills->count : 0;
}

const hola_skill_t *hola_skills_get(const hola_skills_t *skills, size_t idx) {
    if (!skills || idx >= skills->count) return NULL;
    return skills->items[idx];
}

const hola_skill_t *hola_skills_find(const hola_skills_t *skills, const char *name) {
    if (!skills || !name) return NULL;
    for (size_t i = 0; i < skills->count; i++) {
        if (strcmp(skills->items[i]->name, name) == 0) return skills->items[i];
    }
    return NULL;
}

const char *hola_skill_name(const hola_skill_t *skill) {
    return skill ? skill->name : NULL;
}

const char *hola_skill_version(const hola_skill_t *skill) {
    return skill ? skill->version : NULL;
}

const char *hola_skill_description(const hola_skill_t *skill) {
    return skill ? skill->description : NULL;
}

const char *hola_skill_prompt(const hola_skill_t *skill) {
    return skill ? skill->prompt : NULL;
}

const char *const *hola_skill_toolsets(const hola_skill_t *skill) {
    return skill ? (const char *const *)skill->toolsets : NULL;
}

const char *const *hola_skill_mcp_servers(const hola_skill_t *skill) {
    return skill ? (const char *const *)skill->mcp_servers : NULL;
}

int hola_skill_activate(hola_skills_t *skills, const char *name) {
    if (!skills || !name) return -1;
    hola_skill_t *s = (hola_skill_t *)hola_skills_find(skills, name);
    if (!s) return -1;
    s->active = true;
    return 0;
}

void hola_skill_deactivate(hola_skills_t *skills, const char *name) {
    if (!skills || !name) return;
    hola_skill_t *s = (hola_skill_t *)hola_skills_find(skills, name);
    if (s) s->active = false;
}

bool hola_skill_is_active(const hola_skills_t *skills, const char *name) {
    if (!skills || !name) return false;
    const hola_skill_t *s = hola_skills_find(skills, name);
    return s ? s->active : false;
}

char *hola_skills_build_active_prompt(const hola_skills_t *skills) {
    if (!skills) return NULL;
    size_t total = 0;
    size_t active_count = 0;
    for (size_t i = 0; i < skills->count; i++) {
        if (!skills->items[i]->active) continue;
        active_count++;
        total += strlen(skills->items[i]->name);
        total += strlen(skills->items[i]->prompt);
        total += 64; /* headers/whitespace */
        if (skills->items[i]->mcp_servers) {
            total += 128;
            for (size_t k = 0; skills->items[i]->mcp_servers[k]; k++) {
                total += strlen(skills->items[i]->mcp_servers[k]) + 4;
            }
        }
    }
    if (active_count == 0) return strdup("");

    char *out = malloc(total + 1);
    if (!out) return NULL;
    out[0] = '\0';
    size_t off = 0;
    for (size_t i = 0; i < skills->count; i++) {
        if (!skills->items[i]->active) continue;
        hola_skill_t *s = skills->items[i];
        int n = snprintf(out + off, total + 1 - off,
                         "## Skill: %s\n\n%s\n\n",
                         s->name, s->prompt);
        if (n > 0) off += (size_t)n;
        if (s->mcp_servers && s->mcp_servers[0]) {
            n = snprintf(out + off, total + 1 - off,
                         "This skill requires these MCP servers: ");
            if (n > 0) off += (size_t)n;
            for (size_t k = 0; s->mcp_servers[k]; k++) {
                n = snprintf(out + off, total + 1 - off, "%s%s",
                             k == 0 ? "" : ", ", s->mcp_servers[k]);
                if (n > 0) off += (size_t)n;
            }
            n = snprintf(out + off, total + 1 - off, ".\n\n");
            if (n > 0) off += (size_t)n;
        }
    }
    return out;
}

#define HOLA_SKILL_MENTION_MAX_BYTES 8000

static bool hola_skill_name_char(char c) {
    return isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.';
}

static bool hola_mention_note(const hola_skills_t *skills, const hola_skill_t **seen,
                         size_t *nseen, size_t cap, const char *name, size_t len) {
    char buf[128];
    if (len == 0 || len >= sizeof(buf)) return false;
    memcpy(buf, name, len);
    buf[len] = '\0';
    const hola_skill_t *sk = hola_skills_find(skills, buf);
    if (!sk || hola_skill_is_active(skills, buf)) return false;
    for (size_t i = 0; i < *nseen; i++) if (seen[i] == sk) return false;
    if (*nseen >= cap) return false;
    seen[(*nseen)++] = sk;
    return true;
}

char *hola_skills_expand_mentions(const hola_skills_t *skills, const char *text) {
    enum { MAX_MENTIONS = 4 };
    if (!skills || !text || !*text) return NULL;
    const hola_skill_t *seen[MAX_MENTIONS];
    size_t nseen = 0;
    const char *p = text;
    while (*p) {
        const char *start = NULL;
        if (*p == '$' && (p == text || isspace((unsigned char)p[-1]))) {
            start = p + 1;
        } else if (*p == '/' && p == text) {
            start = p + 1;
        } else if (strncmp(p, "[skill:", 7) == 0) {
            start = p + 7;
            while (*start == ' ') start++;
        }
        if (start) {
            const char *e = start;
            while (hola_skill_name_char(*e)) e++;
            while (e > start && e[-1] == '.') e--;
            hola_mention_note(skills, seen, &nseen, MAX_MENTIONS, start, (size_t)(e - start));
            p = e > p ? e : p + 1;
        } else {
            p++;
        }
    }
    if (nseen == 0) return NULL;

    size_t total = strlen(text) + 1;
    for (size_t i = 0; i < nseen; i++) {
        size_t len = strlen(seen[i]->prompt);
        if (len > HOLA_SKILL_MENTION_MAX_BYTES) len = HOLA_SKILL_MENTION_MAX_BYTES;
        total += strlen(seen[i]->name) * 2 + len + 128;
    }
    char *out = malloc(total);
    if (!out) return NULL;
    size_t off = (size_t)snprintf(out, total, "%s", text);
    for (size_t i = 0; i < nseen; i++) {
        size_t len = strlen(seen[i]->prompt);
        bool cut = len > HOLA_SKILL_MENTION_MAX_BYTES;
        if (cut) len = HOLA_SKILL_MENTION_MAX_BYTES;
        int n = snprintf(out + off, total - off, "\n\n[skill: %s]\n%.*s%s\n[/skill]",
                         seen[i]->name, (int)len, seen[i]->prompt,
                         cut ? "\n[truncated; call skill_view for the full text]" : "");
        if (n > 0) off += (size_t)n;
    }
    return out;
}

char *hola_skills_list_markdown(const hola_skills_t *skills) {
    if (!skills) return NULL;
    size_t total = 32;
    for (size_t i = 0; i < skills->count; i++) {
        total += strlen(skills->items[i]->name);
        total += strlen(skills->items[i]->description);
        total += 64;
    }
    char *out = malloc(total + 1);
    if (!out) return NULL;
    size_t off = snprintf(out, total + 1, "# Available skills\n\n");
    if (skills->count == 0) {
        off += snprintf(out + off, total + 1 - off, "_No skills loaded._\n");
        return out;
    }
    for (size_t i = 0; i < skills->count; i++) {
        hola_skill_t *s = skills->items[i];
        int n = snprintf(out + off, total + 1 - off,
                         "- **%s** v%s — %s%s\n",
                         s->name, s->version, s->description,
                         s->active ? " *(active)*" : "");
        if (n > 0) off += (size_t)n;
    }
    return out;
}

static int skill_name_cmp(const void *a, const void *b) {
    const hola_skill_t *const *x = a, *const *y = b;
    return strcmp((*x)->name, (*y)->name);
}

char *hola_skills_index_prompt(const hola_skills_t *skills) {
    if (!skills || skills->count == 0) return NULL;
    /* Sorted by name and free of state (no version, no active marker), so the
     * text is the same on every build and stays in the cached prompt prefix. */
    hola_skill_t **sorted = malloc(skills->count * sizeof(*sorted));
    if (!sorted) return NULL;
    memcpy(sorted, skills->items, skills->count * sizeof(*sorted));
    qsort(sorted, skills->count, sizeof(*sorted), skill_name_cmp);
    hola_sb_t sb;
    hola_sb_init(&sb);
    hola_sb_add(&sb, "## Skills\n\nSaved instructions for recurring tasks. When one matches "
                     "the task, call skill_view with its name before starting and follow it.\n\n");
    for (size_t i = 0; i < skills->count; i++) {
        const char *d = sorted[i]->description ? sorted[i]->description : "";
        size_t n = strcspn(d, "\n");
        if (n > 160) n = 160;
        hola_sb_addf(&sb, "- %s", sorted[i]->name);
        if (n) {
            hola_sb_add(&sb, ": ");
            hola_sb_addn(&sb, d, n);
        }
        hola_sb_add(&sb, "\n");
    }
    free(sorted);
    return hola_sb_take(&sb);
}

int hola_skills_save(const char *dir, const char *name,
                     const char *prompt, const char *meta_json) {
    if (!dir || !name || !prompt) return -1;

    char skill_dir[4096];
    char md_path[4096];
    char json_path[4096];
    snprintf(skill_dir, sizeof(skill_dir), "%s/%s", dir, name);
    snprintf(md_path, sizeof(md_path), "%s/%s/SKILL.md", dir, name);
    snprintf(json_path, sizeof(json_path), "%s/%s/skill.json", dir, name);

    if (hola_fs_mkdir_p(skill_dir, 0755) != 0 && errno != EEXIST) return -1;

    FILE *f = fopen(md_path, "wb");
    if (!f) return -1;
    if (fwrite(prompt, 1, strlen(prompt), f) != strlen(prompt)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    if (meta_json) {
        FILE *fj = fopen(json_path, "wb");
        if (!fj) return -1;
        if (fwrite(meta_json, 1, strlen(meta_json), fj) != strlen(meta_json)) {
            fclose(fj);
            return -1;
        }
        fclose(fj);
    } else {
        FILE *fj = fopen(json_path, "wb");
        if (!fj) return -1;
        const char *def = "{\n  \"name\": \"%s\",\n  \"version\": \"0.1.0\",\n  \"description\": \"\"\n}\n";
        fprintf(fj, def, name);
        fclose(fj);
    }
    return 0;
}

char *hola_skills_default_dir(void) {
    const char *home = hola_home_dir();
    if (!home || !home[0]) return NULL;
    size_t len = strlen(home) + strlen("/.hola/skills") + 1;
    char *dir = malloc(len);
    if (!dir) return NULL;
    snprintf(dir, len, "%s/.hola/skills", home);
    return dir;
}
