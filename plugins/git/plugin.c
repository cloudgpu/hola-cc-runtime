/*
 * plugin.c — a few git helpers for the coder agent.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/hola.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool check_always(void) { return true; }

#define META_GIT_READ \
    HOLA_TOOL_META(HOLA_TOOL_EFFECT_READ, HOLA_TOOL_RISK_LOW, false, false, false)

static hola_tool_result_t *tool_git_status(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)args; (void)task_id; (void)userdata;
    /* just hand back whatever git says, the agent can figure it out */
    FILE *p = popen("git status --porcelain -b 2>&1", "r");
    if (!p) return hola_tool_result_new_error("Error: failed to run git status", 0);
    char *out = malloc(16384);
    size_t off = 0;
    int c;
    while ((c = fgetc(p)) != EOF && off < 16383) out[off++] = (char)c;
    out[off] = '\0';
    pclose(p);
    hola_tool_result_t *res = hola_tool_result_new_success(out);
    free(out);
    return res;
}

static hola_tool_result_t *tool_git_diff(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *pathj = cJSON_GetObjectItemCaseSensitive(args, "path");
    const char *path = cJSON_IsString(pathj) ? pathj->valuestring : "";
    char cmd[512];
    if (path[0]) {
        snprintf(cmd, sizeof(cmd), "git diff -- %s 2>&1", path);
    } else {
        snprintf(cmd, sizeof(cmd), "git diff 2>&1");
    }
    FILE *p = popen(cmd, "r");
    if (!p) return hola_tool_result_new_error("Error: failed to run git diff", 0);
    char *out = malloc(65536);
    size_t off = 0;
    int c;
    while ((c = fgetc(p)) != EOF && off < 65535) out[off++] = (char)c;
    out[off] = '\0';
    pclose(p);
    hola_tool_result_t *res = hola_tool_result_new_success(out);
    free(out);
    return res;
}

static hola_tool_result_t *tool_git_log(const char *name, const cJSON *args, const char *task_id, void *userdata) {
    (void)name; (void)task_id; (void)userdata;
    const cJSON *limj = cJSON_GetObjectItemCaseSensitive(args, "limit");
    int lim = cJSON_IsNumber(limj) ? limj->valueint : 10;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "git log --oneline -n %d 2>&1", lim);
    FILE *p = popen(cmd, "r");
    if (!p) return hola_tool_result_new_error("Error: failed to run git log", 0);
    char *out = malloc(8192);
    size_t off = 0;
    int c;
    while ((c = fgetc(p)) != EOF && off < 8191) out[off++] = (char)c;
    out[off] = '\0';
    pclose(p);
    hola_tool_result_t *res = hola_tool_result_new_success(out);
    free(out);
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
    int rc = hola_tool_registry_register(registry, name, toolset, &schema, &meta, handler, check_always, false, "🐙", 0);
    cJSON_Delete(params);
    return rc;
}

int hola_plugin_register(hola_tool_registry_t *registry, hola_plugin_desc_t *out_desc) {
    if (!registry || !out_desc) return -1;
    out_desc->name = "git-tools";
    out_desc->version = "0.1.0";
    out_desc->description = "Basic git integration tools for status, diff and log";
    out_desc->api_version = HOLA_PLUGIN_API_VERSION;
    int rc = 0;
    rc |= reg("git_status", "git", "Show git status", "{\"type\":\"object\",\"properties\":{},\"required\":[]}", META_GIT_READ, tool_git_status, registry);
    rc |= reg("git_diff", "git", "Show git diff for a path or entire repo", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[]}", META_GIT_READ, tool_git_diff, registry);
    rc |= reg("git_log", "git", "Show recent git log", "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}},\"required\":[]}", META_GIT_READ, tool_git_log, registry);
    return rc == 0 ? 0 : -1;
}
