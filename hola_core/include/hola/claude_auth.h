/*
 * claude_auth.h — Read Claude/Anthropic credentials and model defaults.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef HOLA_CLAUDE_AUTH_H
#define HOLA_CLAUDE_AUTH_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *api_key;       /* ANTHROPIC_API_KEY, ANTHROPIC_AUTH_TOKEN, or ~/.claude OAuth token */
    char *model;         /* env, Hola last model, ~/.claude/settings.json, or default */
    char *base_url;      /* ANTHROPIC_BASE_URL or https://api.anthropic.com/v1 */
    bool uses_auth_token; /* send as Authorization: Bearer instead of x-api-key */
    bool has_auth;
} hola_claude_auth_t;

int hola_claude_auth_load(hola_claude_auth_t *out);
bool hola_claude_auth_available(void);

const char *const *hola_claude_known_models(void);
char *hola_claude_last_model_load(void);
int hola_claude_last_model_save(const char *model);

void hola_claude_auth_free(hola_claude_auth_t *auth);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_CLAUDE_AUTH_H */
