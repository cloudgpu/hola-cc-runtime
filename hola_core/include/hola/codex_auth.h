/*
 * codex_auth.h — Read Codex CLI auth credentials from ~/.codex/auth.json.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/**
 * codex_auth.h — Read Codex CLI auth credentials.
 *
 * Codex CLI stores authentication in ~/.codex/auth.json. This module
 * reads that file and extracts the access_token (or OPENAI_API_KEY),
 * account_id, and model from ~/.codex/config.toml.
 *
 * The Codex backend API uses the OpenAI Responses API at
 * https://chatgpt.com/backend-api/codex/responses with
 * Authorization: Bearer <access_token> and
 * ChatGPT-Account-ID: <account_id> headers.
 */

#ifndef HOLA_CODEX_AUTH_H
#define HOLA_CODEX_AUTH_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *access_token;   /* from tokens.access_token or OPENAI_API_KEY */
    char *refresh_token;  /* from tokens.refresh_token (ChatGPT mode only) */
    char *account_id;     /* from tokens.account_id */
    char *model;          /* from config.toml [model] or default */
    char *base_url;       /* always https://chatgpt.com/backend-api/codex */
    bool has_auth;        /* true if access_token was found */
    bool token_refreshed; /* true if access_token was refreshed during load */
} hola_codex_auth_t;

/**
 * Read Codex auth from ~/.codex/auth.json and model from ~/.codex/config.toml.
 * Returns 0 on success, -1 if auth.json not found or no token available.
 * Caller must free with hola_codex_auth_free().
 */
int hola_codex_auth_load(hola_codex_auth_t *out);

/**
 * Built-in Codex model names known to the Codex provider integration.
 * The returned array is NULL-terminated and owned by the library.
 */
const char *const *hola_codex_known_models(void);

/**
 * Read or write Hola's last selected Codex model. This is separate from the
 * Codex CLI config and is used by `-p codex:<model>` / `-p codex`.
 */
char *hola_codex_last_model_load(void);
int hola_codex_last_model_save(const char *model);

/**
 * Check if ~/.codex/auth.json exists and contains a usable token.
 * Returns true if codex profile can be used.
 */
bool hola_codex_auth_available(void);

/**
 * Check if the JWT access_token is expired or about to expire.
 * Decodes the JWT payload (base64url) and compares exp claim to current time.
 * Returns true if expired or expires within `skew_seconds` from now.
 */
bool hola_codex_token_is_expired(const char *jwt, int skew_seconds);

/**
 * Refresh the access_token using the refresh_token via POST to
 * https://auth.openai.com/oauth/token with grant_type=refresh_token.
 * Updates auth.json on disk with the new tokens.
 * Returns 0 on success, -1 on failure.
 */
int hola_codex_token_refresh(hola_codex_auth_t *auth);

void hola_codex_auth_free(hola_codex_auth_t *auth);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_CODEX_AUTH_H */
