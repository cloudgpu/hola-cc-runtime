/*
 * project_memory.c — Project-level config and memory loaded from .hola/.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/project_memory.h"
#include "hola/task_planner.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "hola/fs.h"
#include "hola/str.h"

static char **json_string_array(cJSON *arr) {
    if (!cJSON_IsArray(arr)) return NULL;
    size_t n = cJSON_GetArraySize(arr);
    char **out = calloc(n + 1, sizeof(char *));
    if (!out) return NULL;
    size_t k = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        if (cJSON_IsString(item)) out[k++] = strdup(item->valuestring);
    }
    out[k] = NULL;
    return out;
}

static bool json_bool(cJSON *j, bool def) {
    if (cJSON_IsBool(j)) return cJSON_IsTrue(j);
    if (cJSON_IsNumber(j)) return j->valueint != 0;
    return def;
}

int hola_project_memory_load(const char *project_root,
                             hola_project_memory_t *out) {
    if (!project_root || !out) return -1;
    memset(out, 0, sizeof(*out));
    out->root = strdup(project_root);
    out->temperature = 0.0f;

    char cfg_path[4096];
    snprintf(cfg_path, sizeof(cfg_path), "%s/.hola/config/agent.json", project_root);
    out->config_path = strdup(cfg_path);

    char pmd_path[4096];
    snprintf(pmd_path, sizeof(pmd_path), "%s/.hola/project.md", project_root);
    out->project_md_path = strdup(pmd_path);

    int loaded = 0;
    if (hola_fs_is_file(cfg_path)) {
        char *data = hola_read_file(cfg_path, 0, NULL);
        if (data) {
            cJSON *j = cJSON_Parse(data);
            free(data);
            if (j) {
                cJSON *m = cJSON_GetObjectItemCaseSensitive(j, "model");
                if (cJSON_IsString(m)) out->model = strdup(m->valuestring);
                cJSON *t = cJSON_GetObjectItemCaseSensitive(j, "temperature");
                if (cJSON_IsNumber(t)) { out->temperature = (float)t->valuedouble; out->temperature_set = true; }
                cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "enabled_toolsets");
                out->enabled_toolsets = json_string_array(e);
                cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "disabled_toolsets");
                out->disabled_toolsets = json_string_array(d);
                out->auto_plan = json_bool(cJSON_GetObjectItemCaseSensitive(j, "auto_plan"), false);
                out->allow_sudo = json_bool(cJSON_GetObjectItemCaseSensitive(j, "allow_sudo"), false);
                out->allow_network = json_bool(cJSON_GetObjectItemCaseSensitive(j, "allow_network"), false);
                out->require_approval_for_writes = json_bool(cJSON_GetObjectItemCaseSensitive(j, "require_approval_for_writes"), false);
                out->require_approval_for_medium_risk = json_bool(cJSON_GetObjectItemCaseSensitive(j, "require_approval_for_medium_risk"), false);
                out->require_approval_for_high_risk = json_bool(cJSON_GetObjectItemCaseSensitive(j, "require_approval_for_high_risk"), false);
                out->block_dangerous = json_bool(cJSON_GetObjectItemCaseSensitive(j, "block_dangerous"), true);
                cJSON *vc = cJSON_GetObjectItemCaseSensitive(j, "verify_command");
                if (cJSON_IsString(vc)) out->verify_command = strdup(vc->valuestring);
                loaded++;
                cJSON_Delete(j);
            }
        }
    }

    if (hola_fs_is_file(pmd_path)) {
        out->project_md = hola_read_file(pmd_path, 0, NULL);
        if (out->project_md) loaded++;
    }

    return loaded > 0 ? 0 : 1;
}

static void merge_str(char **dst, const char *src) {
    if (src && *src && (!*dst || !**dst)) {
        free(*dst);
        *dst = strdup(src);
    }
}

void hola_project_memory_apply_to_config(const hola_project_memory_t *mem,
                                         hola_agent_config_t *cfg) {
    if (!mem || !cfg) return;
    merge_str(&cfg->model, mem->model);
    if (mem->temperature_set) cfg->temperature = mem->temperature;
    if (mem->enabled_toolsets && !cfg->enabled_toolsets)
        cfg->enabled_toolsets = hola_str_array_dup((const char *const *)mem->enabled_toolsets);
    if (mem->disabled_toolsets && !cfg->disabled_toolsets)
        cfg->disabled_toolsets = hola_str_array_dup((const char *const *)mem->disabled_toolsets);
    cfg->auto_plan = mem->auto_plan;
    cfg->allow_sudo = mem->allow_sudo;
    cfg->allow_network = mem->allow_network;
    cfg->require_approval_for_writes = mem->require_approval_for_writes;
    cfg->require_approval_for_medium_risk = mem->require_approval_for_medium_risk;
    cfg->require_approval_for_high_risk = mem->require_approval_for_high_risk;
    cfg->block_dangerous = mem->block_dangerous;
}

char *hola_project_memory_active_plan_text(const char *project_root,
                                             const char *session_id) {
    if (!project_root) return NULL;
    hola_task_plan_t *plan = hola_task_plan_load_current(project_root, session_id);
    if (!plan) return NULL;
    char *md = hola_task_plan_to_markdown(plan);
    hola_task_plan_free(plan);
    return md;
}

void hola_project_memory_free(hola_project_memory_t *mem) {
    if (!mem) return;
    free(mem->root);
    free(mem->config_path);
    free(mem->project_md_path);
    free(mem->model);
    hola_str_array_free(mem->enabled_toolsets);
    hola_str_array_free(mem->disabled_toolsets);
    free(mem->verify_command);
    free(mem->project_md);
    memset(mem, 0, sizeof(*mem));
}
