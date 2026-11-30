/*
 * task_planner.c — Task planning and plan persistence for agentic workflows.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/task_planner.h"
#include "hola/hola_dir.h"
#include "cJSON.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "hola/fs.h"
#include "hola/str.h"

static int path_join3(char *out, size_t out_size, const char *a,
                      const char *b, const char *c) {
    size_t al = strlen(a), bl = strlen(b), cl = strlen(c);
    if (al + bl + cl + 1 > out_size) return -1;
    memcpy(out, a, al);
    memcpy(out + al, b, bl);
    memcpy(out + al + bl, c, cl + 1);
    return 0;
}

static char *now_iso(void) {
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    char *buf = malloc(32);
    if (!buf) return NULL;
    strftime(buf, 32, "%Y-%m-%dT%H:%M:%S", tm);
    return buf;
}

static char *make_id(const char *prefix) {
    char *id = malloc(64);
    if (!id) return NULL;
    snprintf(id, 64, "%s-%lu-%u", prefix ? prefix : "plan",
             (unsigned long)time(NULL), (unsigned)rand());
    return id;
}

static bool write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    return w == len;
}

static void free_task(hola_task_t *t) {
    if (!t) return;
    free(t->id);
    free(t->title);
    free(t->description);
    if (t->depends_on) {
        for (size_t i = 0; t->depends_on[i]; i++) free(t->depends_on[i]);
        free(t->depends_on);
    }
    free(t->created_at);
    free(t->completed_at);
    memset(t, 0, sizeof(*t));
}

hola_task_plan_t *hola_task_plan_create(const char *goal) {
    hola_task_plan_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->id = make_id("plan");
    p->goal = goal ? strdup(goal) : strdup("");
    p->created_at = now_iso();
    p->task_cap = 8;
    p->tasks = calloc(p->task_cap, sizeof(hola_task_t));
    if (!p->tasks) { free(p); return NULL; }
    return p;
}

void hola_task_plan_free(hola_task_plan_t *plan) {
    if (!plan) return;
    free(plan->id);
    free(plan->goal);
    free(plan->created_at);
    free(plan->session);
    for (size_t i = 0; i < plan->task_count; i++) free_task(&plan->tasks[i]);
    free(plan->tasks);
    free(plan);
}

void hola_task_plan_set_session(hola_task_plan_t *plan, const char *session_id) {
    if (!plan) return;
    free(plan->session);
    plan->session = (session_id && *session_id) ? strdup(session_id) : NULL;
}

const char *hola_task_plan_add_task(hola_task_plan_t *plan,
                                    const char *title,
                                    const char *description,
                                    int priority,
                                    const char *const *depends_on) {
    if (!plan || !title) return NULL;
    if (plan->task_count >= plan->task_cap) {
        size_t new_cap = plan->task_cap * 2;
        hola_task_t *nt = realloc(plan->tasks, new_cap * sizeof(hola_task_t));
        if (!nt) return NULL;
        plan->tasks = nt;
        plan->task_cap = new_cap;
    }
    hola_task_t *t = &plan->tasks[plan->task_count++];
    memset(t, 0, sizeof(*t));
    t->id = make_id("task");
    t->title = strdup(title);
    t->description = description ? strdup(description) : strdup("");
    t->priority = priority;
    t->depends_on = hola_str_array_dup(depends_on);
    t->status = HOLA_TASK_PENDING;
    t->created_at = now_iso();
    return t->id;
}

static cJSON *task_to_json(const hola_task_t *t) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "id", t->id ? t->id : "");
    cJSON_AddStringToObject(j, "title", t->title ? t->title : "");
    cJSON_AddStringToObject(j, "description", t->description ? t->description : "");
    cJSON_AddStringToObject(j, "status", hola_task_status_name(t->status));
    cJSON_AddNumberToObject(j, "priority", t->priority);
    cJSON *deps = cJSON_CreateArray();
    if (t->depends_on) {
        for (size_t i = 0; t->depends_on[i]; i++)
            cJSON_AddItemToArray(deps, cJSON_CreateString(t->depends_on[i]));
    }
    cJSON_AddItemToObject(j, "depends_on", deps);
    cJSON_AddStringToObject(j, "created_at", t->created_at ? t->created_at : "");
    cJSON_AddStringToObject(j, "completed_at", t->completed_at ? t->completed_at : "");
    return j;
}

static hola_task_status_t parse_status(const char *s) {
    if (!s) return HOLA_TASK_PENDING;
    if (strcmp(s, "active") == 0) return HOLA_TASK_ACTIVE;
    if (strcmp(s, "done") == 0) return HOLA_TASK_DONE;
    if (strcmp(s, "failed") == 0) return HOLA_TASK_FAILED;
    return HOLA_TASK_PENDING;
}

static void task_from_json(hola_task_t *t, const cJSON *j) {
    memset(t, 0, sizeof(*t));
    cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
    cJSON *title = cJSON_GetObjectItemCaseSensitive(j, "title");
    cJSON *desc = cJSON_GetObjectItemCaseSensitive(j, "description");
    cJSON *status = cJSON_GetObjectItemCaseSensitive(j, "status");
    cJSON *prio = cJSON_GetObjectItemCaseSensitive(j, "priority");
    cJSON *deps = cJSON_GetObjectItemCaseSensitive(j, "depends_on");
    cJSON *created = cJSON_GetObjectItemCaseSensitive(j, "created_at");
    cJSON *completed = cJSON_GetObjectItemCaseSensitive(j, "completed_at");

    t->id = cJSON_IsString(id) ? strdup(id->valuestring) : make_id("task");
    t->title = cJSON_IsString(title) ? strdup(title->valuestring) : strdup("");
    t->description = cJSON_IsString(desc) ? strdup(desc->valuestring) : strdup("");
    t->status = cJSON_IsString(status) ? parse_status(status->valuestring) : HOLA_TASK_PENDING;
    t->priority = cJSON_IsNumber(prio) ? prio->valueint : 0;
    if (cJSON_IsArray(deps)) {
        size_t n = cJSON_GetArraySize(deps);
        t->depends_on = calloc(n + 1, sizeof(char *));
        size_t k = 0;
        cJSON *item;
        cJSON_ArrayForEach(item, deps) {
            if (cJSON_IsString(item) && k < n)
                t->depends_on[k++] = strdup(item->valuestring);
        }
    }
    t->created_at = cJSON_IsString(created) ? strdup(created->valuestring) : now_iso();
    t->completed_at = cJSON_IsString(completed) ? strdup(completed->valuestring) : NULL;
}

int hola_task_plan_save(const char *project_root, const hola_task_plan_t *plan) {
    if (!project_root || !plan) return -1;
    char dir[PATH_MAX];
    if (path_join3(dir, sizeof(dir), project_root, "/.hola/tasks", "") != 0) return -1;
    hola_fs_mkdir_p(dir, 0755);

    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "id", plan->id ? plan->id : "");
    cJSON_AddStringToObject(j, "goal", plan->goal ? plan->goal : "");
    cJSON_AddStringToObject(j, "created_at", plan->created_at ? plan->created_at : "");
    if (plan->session && *plan->session)
        cJSON_AddStringToObject(j, "session", plan->session);
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < plan->task_count; i++)
        cJSON_AddItemToArray(arr, task_to_json(&plan->tasks[i]));
    cJSON_AddItemToObject(j, "tasks", arr);

    char path[PATH_MAX];
    if (path_join3(path, sizeof(path), dir, "/", plan->id) != 0) {
        cJSON_Delete(j);
        return -1;
    }
    /* append .json */
    if (path_join3(path + strlen(path), sizeof(path) - strlen(path), "", ".json", "") != 0) {
        cJSON_Delete(j);
        return -1;
    }

    char *out = cJSON_Print(j);
    cJSON_Delete(j);
    if (!out) return -1;
    bool ok = write_file(path, out, strlen(out));
    free(out);
    return ok ? 0 : -1;
}

hola_task_plan_t *hola_task_plan_load(const char *project_root,
                                      const char *plan_id) {
    if (!project_root || !plan_id) return NULL;
    char path[PATH_MAX];
    if (path_join3(path, sizeof(path), project_root, "/.hola/tasks/", plan_id) != 0)
        return NULL;
    if (path_join3(path + strlen(path), sizeof(path) - strlen(path), "", ".json", "") != 0)
        return NULL;

    char *data = hola_read_file(path, 0, NULL);
    if (!data) return NULL;
    cJSON *j = cJSON_Parse(data);
    free(data);
    if (!j) return NULL;

    cJSON *goal = cJSON_GetObjectItemCaseSensitive(j, "goal");
    hola_task_plan_t *plan = hola_task_plan_create(cJSON_IsString(goal) ? goal->valuestring : "");
    if (!plan) { cJSON_Delete(j); return NULL; }

    free(plan->id);
    cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
    plan->id = cJSON_IsString(id) ? strdup(id->valuestring) : make_id("plan");

    free(plan->created_at);
    cJSON *created = cJSON_GetObjectItemCaseSensitive(j, "created_at");
    plan->created_at = cJSON_IsString(created) ? strdup(created->valuestring) : now_iso();

    cJSON *session = cJSON_GetObjectItemCaseSensitive(j, "session");
    if (cJSON_IsString(session) && *session->valuestring)
        plan->session = strdup(session->valuestring);

    cJSON *arr = cJSON_GetObjectItemCaseSensitive(j, "tasks");
    if (cJSON_IsArray(arr)) {
        cJSON *item;
        cJSON_ArrayForEach(item, arr) {
            if (plan->task_count >= plan->task_cap) {
                size_t new_cap = plan->task_cap * 2;
                hola_task_t *nt = realloc(plan->tasks, new_cap * sizeof(hola_task_t));
                if (!nt) continue;
                plan->tasks = nt;
                plan->task_cap = new_cap;
            }
            task_from_json(&plan->tasks[plan->task_count++], item);
        }
    }
    cJSON_Delete(j);
    return plan;
}

/* True when the plan file at path is bound to session_id. Unbound or unreadable
 * files do not match. */
static bool plan_file_has_session(const char *path, const char *session_id) {
    char *data = hola_read_file(path, 0, NULL);
    if (!data) return false;
    cJSON *j = cJSON_Parse(data);
    free(data);
    if (!j) return false;
    cJSON *session = cJSON_GetObjectItemCaseSensitive(j, "session");
    bool match = cJSON_IsString(session) && strcmp(session->valuestring, session_id) == 0;
    cJSON_Delete(j);
    return match;
}

hola_task_plan_t *hola_task_plan_load_current(const char *project_root,
                                              const char *session_id) {
    if (!project_root) return NULL;
    bool scoped = session_id && *session_id;
    char dir[PATH_MAX];
    if (path_join3(dir, sizeof(dir), project_root, "/.hola/tasks", "") != 0) return NULL;

    DIR *d = opendir(dir);
    if (!d) return NULL;

    char newest[256] = {0};
    time_t newest_ts = 0;
    long newest_ns = -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 6 || strcmp(ent->d_name + len - 5, ".json") != 0) continue;
        char path[PATH_MAX];
        if (path_join3(path, sizeof(path), dir, "/", ent->d_name) != 0) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (scoped && !plan_file_has_session(path, session_id)) continue;
        /* Several plans can be written within one second. Comparing only
         * st_mtime could bind a run to an older plan from directory order. */
#if defined(__APPLE__)
        long ns = st.st_mtimespec.tv_nsec;
#else
        long ns = st.st_mtim.tv_nsec;
#endif
        if (st.st_mtime > newest_ts ||
            (st.st_mtime == newest_ts && ns > newest_ns)) {
            newest_ts = st.st_mtime;
            newest_ns = ns;
            snprintf(newest, sizeof(newest), "%s", ent->d_name);
        }
    }
    closedir(d);
    if (!newest[0]) return NULL;

    /* strip .json */
    size_t idlen = strlen(newest) - 5;
    char id[256];
    if (idlen >= sizeof(id)) return NULL;
    memcpy(id, newest, idlen);
    id[idlen] = '\0';
    return hola_task_plan_load(project_root, id);
}

int hola_task_plan_mark_status(const char *project_root,
                               const char *plan_id,
                               const char *task_id,
                               hola_task_status_t status) {
    hola_task_plan_t *plan = hola_task_plan_load(project_root, plan_id);
    if (!plan) return -1;
    bool found = false;
    for (size_t i = 0; i < plan->task_count; i++) {
        if (strcmp(plan->tasks[i].id, task_id) == 0) {
            plan->tasks[i].status = status;
            free(plan->tasks[i].completed_at);
            plan->tasks[i].completed_at = (status == HOLA_TASK_DONE || status == HOLA_TASK_FAILED)
                ? now_iso() : NULL;
            found = true;
            break;
        }
    }
    if (!found) { hola_task_plan_free(plan); return -1; }
    int rc = hola_task_plan_save(project_root, plan);
    hola_task_plan_free(plan);
    return rc;
}

int hola_task_plan_reset_active(const char *project_root, const char *plan_id) {
    if (!project_root || !plan_id) return -1;
    hola_task_plan_t *plan = hola_task_plan_load(project_root, plan_id);
    if (!plan) return -1;
    int reset = 0;
    for (size_t i = 0; i < plan->task_count; i++) {
        if (plan->tasks[i].status != HOLA_TASK_ACTIVE) continue;
        plan->tasks[i].status = HOLA_TASK_PENDING;
        free(plan->tasks[i].completed_at);
        plan->tasks[i].completed_at = NULL;
        reset++;
    }
    if (reset && hola_task_plan_save(project_root, plan) != 0) reset = -1;
    hola_task_plan_free(plan);
    return reset;
}

static bool task_is_blocked(const hola_task_t *t, const hola_task_plan_t *plan) {
    if (!t->depends_on) return false;
    for (size_t i = 0; t->depends_on[i]; i++) {
        const char *dep_id = t->depends_on[i];
        for (size_t j = 0; j < plan->task_count; j++) {
            if (strcmp(plan->tasks[j].id, dep_id) == 0) {
                if (plan->tasks[j].status != HOLA_TASK_DONE)
                    return true;
                break;
            }
        }
    }
    return false;
}

hola_task_t *hola_task_plan_next_pending(hola_task_plan_t *plan) {
    if (!plan) return NULL;
    /* First pass: pending tasks whose dependencies are done */
    for (size_t i = 0; i < plan->task_count; i++) {
        if (plan->tasks[i].status == HOLA_TASK_PENDING && !task_is_blocked(&plan->tasks[i], plan)) {
            plan->tasks[i].status = HOLA_TASK_ACTIVE;
            return &plan->tasks[i];
        }
    }
    /* Second pass: any pending task (cycle safety) */
    for (size_t i = 0; i < plan->task_count; i++) {
        if (plan->tasks[i].status == HOLA_TASK_PENDING) {
            plan->tasks[i].status = HOLA_TASK_ACTIVE;
            return &plan->tasks[i];
        }
    }
    return NULL;
}

char *hola_task_plan_to_markdown(const hola_task_plan_t *plan) {
    if (!plan) return strdup("");
    size_t cap = 1024;
    for (size_t i = 0; i < plan->task_count; i++) {
        cap += strlen(plan->tasks[i].title) + 256;
        if (plan->tasks[i].description)
            cap += strlen(plan->tasks[i].description);
    }
    char *out = malloc(cap);
    size_t off = 0;
    off += snprintf(out + off, cap - off, "# Plan: %s\n\n", plan->goal ? plan->goal : "(no goal)");
    if (plan->task_count == 0) {
        off += snprintf(out + off, cap - off, "_No tasks yet._\n");
        return out;
    }
    for (size_t i = 0; i < plan->task_count; i++) {
        const hola_task_t *t = &plan->tasks[i];
        const char *icon = t->status == HOLA_TASK_DONE ? "[x]" :
                           t->status == HOLA_TASK_FAILED ? "[!]" :
                           t->status == HOLA_TASK_ACTIVE ? "[>]" : "[ ]";
        off += snprintf(out + off, cap - off, "%s **%s** — %s (id: `%s`)\n",
                        icon, t->title, hola_task_status_name(t->status), t->id);
        if (t->description && *t->description)
            off += snprintf(out + off, cap - off, "  %s\n", t->description);
    }
    return out;
}

hola_task_plan_t *hola_task_planner_plan_simple(const char *goal) {
    hola_task_plan_t *plan = hola_task_plan_create(goal);
    if (!plan) return NULL;
    hola_task_plan_add_task(plan, "Complete task", goal, 0, NULL);
    return plan;
}

static char *extract_json(const char *text) {
    if (!text) return NULL;

    /* Skip markdown fences if present. */
    const char *start = text;
    const char *fence = strstr(text, "```json");
    if (!fence) fence = strstr(text, "```");
    if (fence) {
        start = fence;
        while (*start && *start != '\n') start++;
        if (*start == '\n') start++;
    }

    /* Find the first { or [ */
    while (*start && *start != '{' && *start != '[') start++;
    if (!*start) return NULL;

    /* Find matching end brace/bracket by scanning from the end. */
    const char *end = start + strlen(start) - 1;
    while (end > start && isspace((unsigned char)*end)) end--;
    if (fence) {
        /* Stop at closing fence if present. */
        const char *close = strstr(start, "```");
        if (close && close < end + 1) end = close - 1;
        while (end > start && isspace((unsigned char)*end)) end--;
    }
    if (end <= start) return NULL;

    size_t len = (size_t)(end - start + 1);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, start, len);
    out[len] = '\0';
    return out;
}

static hola_task_plan_t *parse_llm_plan_json(const char *json, const char *goal) {
    char *extracted = extract_json(json);
    const char *parse_text = extracted ? extracted : json;
    cJSON *root = cJSON_Parse(parse_text);
    free(extracted);
    if (!root) return NULL;
    cJSON *tasks = cJSON_GetObjectItemCaseSensitive(root, "tasks");
    if (!cJSON_IsArray(tasks)) {
        /* Try top-level array */
        if (cJSON_IsArray(root)) tasks = root;
    }
    if (!cJSON_IsArray(tasks) || cJSON_GetArraySize(tasks) == 0) {
        cJSON_Delete(root);
        return NULL;
    }
    hola_task_plan_t *plan = hola_task_plan_create(goal);
    if (!plan) { cJSON_Delete(root); return NULL; }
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
    cJSON_Delete(root);
    if (plan->task_count == 0) { hola_task_plan_free(plan); return NULL; }
    return plan;
}

hola_task_plan_t *hola_task_planner_plan_with_provider(
    hola_provider_t *provider,
    const char *model,
    const char *goal,
    const char *context) {
    if (!provider || !model || !goal) return hola_task_planner_plan_simple(goal);

    const char *sys =
        "You are a precise task planner. Given a user goal, break it into "
        "small, concrete, verifiable subtasks. Each subtask must be actionable "
        "with 1-3 tool calls and should produce a visible file change or verification. "
        "Prefer creating one file per task. If a file is large, split it into "
        "multiple sequential tasks (e.g., 'create file with base content', "
        "'append section X', 'append section Y').\n\n"
        "Return ONLY a JSON object with this shape:\n"
        "{\"tasks\":[{\"title\":\"...\",\"description\":\"...\",\"priority\":0}]}\n"
        "No prose, no markdown fences, just valid JSON.";

    size_t prompt_len = strlen(goal) + (context ? strlen(context) : 0) + 64;
    char *user = malloc(prompt_len);
    if (!user) return hola_task_planner_plan_simple(goal);
    snprintf(user, prompt_len, "Goal: %s\n%s%s",
             goal,
             context ? "Context:\n" : "",
             context ? context : "");

    hola_message_t *m_sys = hola_message_new(HOLA_ROLE_SYSTEM, sys);
    hola_message_t *m_user = hola_message_new(HOLA_ROLE_USER, user);
    m_sys->next = m_user;
    m_user->prev = m_sys;

    hola_response_t *resp = NULL;
    int rc = hola_provider_chat(provider, model, m_sys, NULL, 0.2f, 4096, &resp);
    hola_message_chain_free(m_sys);
    free(user);

    if (rc != 0 || !resp || !resp->content) {
        fprintf(stderr, "[planner] provider call failed rc=%d content=%s\n",
                rc, resp && resp->content ? resp->content : "(null)");
        hola_response_free(resp);
        return hola_task_planner_plan_simple(goal);
    }

    hola_task_plan_t *plan = parse_llm_plan_json(resp->content, goal);
    hola_response_free(resp);
    return plan ? plan : hola_task_planner_plan_simple(goal);
}

const char *hola_task_status_name(hola_task_status_t status) {
    switch (status) {
        case HOLA_TASK_ACTIVE: return "active";
        case HOLA_TASK_DONE: return "done";
        case HOLA_TASK_FAILED: return "failed";
        default: return "pending";
    }
}
