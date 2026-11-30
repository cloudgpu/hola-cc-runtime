/*
 * claude_auth.c — Read Claude/Anthropic credentials and model defaults.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/claude_auth.h"
#include "hola/hola_dir.h"
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include "hola/fs.h"
#include "hola/str.h"
#include "hola/json_utils.h"

#define CLAUDE_BASE_URL "https://api.anthropic.com/v1"
#define DEFAULT_CLAUDE_MODEL "sonnet"
#define HOLA_CLAUDE_LAST_MODEL_FILE "hola-last-model"

static char *claude_home(void) {
    const char *home = hola_home_dir();
    if (!home) return NULL;
    const char *claude_home_env = getenv("CLAUDE_CONFIG_DIR");
    if (claude_home_env && *claude_home_env) {
        return strdup(claude_home_env);
    }
    size_t len = strlen(home) + strlen("/.claude") + 1;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/.claude", home);
    return path;
}

static char *credentials_path(const char *dir) {
    if (!dir) return NULL;
    size_t len = strlen(dir) + strlen("/.credentials.json") + 1;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/.credentials.json", dir);
    return path;
}

static char *read_oauth_token_from_credentials(const char *dir) {
    char *path = credentials_path(dir);
    if (!path) return NULL;
    char *contents = hola_read_file(path, 0, NULL);
    free(path);
    if (!contents) return NULL;

    cJSON *root = cJSON_Parse(contents);
    free(contents);
    if (!root) return NULL;

    cJSON *oauth = cJSON_GetObjectItemCaseSensitive(root, "claudeAiOauth");
    if (!cJSON_IsObject(oauth)) {
        cJSON_Delete(root);
        return NULL;
    }

    cJSON *expires = cJSON_GetObjectItemCaseSensitive(oauth, "expiresAt");
    if (cJSON_IsNumber(expires)) {
        double now_ms = (double)time(NULL) * 1000.0;
        if (expires->valuedouble > 0 && expires->valuedouble <= now_ms) {
            cJSON_Delete(root);
            return NULL;
        }
    }

    char *token = hola_json_string_dup(oauth, "accessToken");
    cJSON_Delete(root);
    return token;
}

static char *read_model_from_settings(const char *dir) {
    if (!dir) return NULL;
    size_t len = strlen(dir) + strlen("/settings.json") + 1;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/settings.json", dir);

    char *contents = hola_read_file(path, 0, NULL);
    free(path);
    if (!contents) return NULL;
    cJSON *root = cJSON_Parse(contents);
    free(contents);
    if (!root) return NULL;
    char *model = hola_json_string_dup(root, "model");
    cJSON_Delete(root);
    return model;
}

const char *const *hola_claude_known_models(void) {
    static const char *models[] = {
        "sonnet",
        "opus",
        "haiku",
        "claude-sonnet-4-6",
        "claude-opus-4-7",
        "claude-opus-4-6",
        "claude-haiku-4-5",
        "claude-3-5-sonnet-latest",
        "claude-3-5-haiku-latest",
        NULL
    };
    return models;
}

static char *last_model_path(void) {
    char *home = claude_home();
    if (!home) return NULL;
    size_t len = strlen(home) + strlen("/") + strlen(HOLA_CLAUDE_LAST_MODEL_FILE) + 1;
    char *path = malloc(len);
    if (!path) { free(home); return NULL; }
    snprintf(path, len, "%s/%s", home, HOLA_CLAUDE_LAST_MODEL_FILE);
    free(home);
    return path;
}

char *hola_claude_last_model_load(void) {
    char *path = last_model_path();
    if (!path) return NULL;
    char *contents = hola_read_file(path, 0, NULL);
    free(path);
    if (!contents) return NULL;
    char *trimmed = hola_str_trim(contents);
    char *out = *trimmed ? strdup(trimmed) : NULL;
    free(contents);
    return out;
}

int hola_claude_last_model_save(const char *model) {
    if (!model || !*model) return -1;
    char *home = claude_home();
    if (!home) return -1;
    mkdir(home, 0700);

    size_t len = strlen(home) + strlen("/") + strlen(HOLA_CLAUDE_LAST_MODEL_FILE) + 1;
    char *path = malloc(len);
    if (!path) { free(home); return -1; }
    snprintf(path, len, "%s/%s", home, HOLA_CLAUDE_LAST_MODEL_FILE);
    free(home);

    FILE *f = fopen(path, "wb");
    free(path);
    if (!f) return -1;
    fputs(model, f);
    fputc('\n', f);
    fclose(f);
    return 0;
}

int hola_claude_auth_load(hola_claude_auth_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));

    const char *api_key = getenv("ANTHROPIC_API_KEY");
    const char *auth_token = getenv("ANTHROPIC_AUTH_TOKEN");
    if (api_key && *api_key) {
        out->api_key = strdup(api_key);
    } else if (auth_token && *auth_token) {
        out->api_key = strdup(auth_token);
        out->uses_auth_token = true;
    } else {
        char *home = claude_home();
        out->api_key = read_oauth_token_from_credentials(home);
        free(home);
        if (out->api_key) out->uses_auth_token = true;
    }
    if (!out->api_key) return -1;
    out->has_auth = true;

    const char *base_url = getenv("ANTHROPIC_BASE_URL");
    out->base_url = strdup((base_url && *base_url) ? base_url : CLAUDE_BASE_URL);

    const char *model_env = getenv("ANTHROPIC_MODEL");
    if (model_env && *model_env) {
        out->model = strdup(model_env);
    } else {
        char *last_model = hola_claude_last_model_load();
        if (last_model) {
            out->model = last_model;
        } else {
            char *home = claude_home();
            out->model = read_model_from_settings(home);
            free(home);
            if (!out->model) out->model = strdup(DEFAULT_CLAUDE_MODEL);
        }
    }

    return 0;
}

bool hola_claude_auth_available(void) {
    const char *api_key = getenv("ANTHROPIC_API_KEY");
    if (api_key && *api_key) return true;
    const char *auth_token = getenv("ANTHROPIC_AUTH_TOKEN");
    if (auth_token && *auth_token) return true;
    char *home = claude_home();
    char *oauth = read_oauth_token_from_credentials(home);
    free(home);
    bool ok = oauth != NULL;
    free(oauth);
    return ok;
}

void hola_claude_auth_free(hola_claude_auth_t *auth) {
    if (!auth) return;
    free(auth->api_key);
    free(auth->model);
    free(auth->base_url);
    memset(auth, 0, sizeof(*auth));
}
