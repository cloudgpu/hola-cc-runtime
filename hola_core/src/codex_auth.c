/*
 * codex_auth.c — Read Codex CLI auth credentials from ~/.codex/auth.json.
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

#include "hola/codex_auth.h"
#include "hola/hola_dir.h"
#include "hola/http_ca.h"
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include "hola/http_transport.h"
#include "hola/fs.h"
#include "hola/str.h"
#include "hola/json_utils.h"

#define CODEX_BASE_URL "https://chatgpt.com/backend-api/codex"
#define DEFAULT_CODEX_MODEL "gpt-5.5"
#define HOLA_CODEX_LAST_MODEL_FILE "hola-last-model"
#define OAUTH_TOKEN_URL "https://auth.openai.com/oauth/token"
#define CODEX_OAUTH_CLIENT_ID "app_EMoamEEZ73f0CkXaXp7hrann"
#define CODEX_OAUTH_REDIRECT_URI "https://chatgpt.com/api/auth/callback/login-web"
#define TOKEN_REFRESH_SKEW_SECONDS 60

static char *codex_home(void) {
    const char *home = hola_home_dir();
    if (!home) return NULL;
    const char *codex_home_env = getenv("CODEX_HOME");
    if (codex_home_env && *codex_home_env) {
        return strdup(codex_home_env);
    }
    size_t len = strlen(home) + strlen("/.codex") + 1;
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s/.codex", home);
    return path;
}

const char *const *hola_codex_known_models(void) {
    static const char *models[] = {
        "gpt-5.5",
        "gpt-5.5-codex",
        "gpt-5.1",
        "gpt-5",
        "codex-mini-latest",
        NULL
    };
    return models;
}

static char *last_model_path(void) {
    char *home = codex_home();
    if (!home) return NULL;
    size_t len = strlen(home) + strlen("/") + strlen(HOLA_CODEX_LAST_MODEL_FILE) + 1;
    char *path = malloc(len);
    if (!path) { free(home); return NULL; }
    snprintf(path, len, "%s/%s", home, HOLA_CODEX_LAST_MODEL_FILE);
    free(home);
    return path;
}

char *hola_codex_last_model_load(void) {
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

int hola_codex_last_model_save(const char *model) {
    if (!model || !*model) return -1;
    char *home = codex_home();
    if (!home) return -1;
    mkdir(home, 0700);

    size_t len = strlen(home) + strlen("/") + strlen(HOLA_CODEX_LAST_MODEL_FILE) + 1;
    char *path = malloc(len);
    if (!path) { free(home); return -1; }
    snprintf(path, len, "%s/%s", home, HOLA_CODEX_LAST_MODEL_FILE);
    free(home);

    FILE *f = fopen(path, "wb");
    free(path);
    if (!f) return -1;
    fputs(model, f);
    fputc('\n', f);
    fclose(f);
    return 0;
}

/* Parse model from ~/.codex/config.toml — look for `model = "..."` at top level */
static char *read_model_from_config(const char *codex_dir) {
    if (!codex_dir) return NULL;
    size_t len = strlen(codex_dir) + strlen("/config.toml") + 1;
    char *cfg_path = malloc(len);
    if (!cfg_path) return NULL;
    snprintf(cfg_path, len, "%s/config.toml", codex_dir);

    char *contents = hola_read_file(cfg_path, 0, NULL);
    free(cfg_path);
    if (!contents) return NULL;

    /* Simple TOML parse: look for model = "..." at top level (not inside [section]) */
    char *model = NULL;
    char *line = contents;
    char *next;
    while (line && *line) {
        next = strchr(line, '\n');
        if (next) *next = '\0';

        /* Skip whitespace */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;

        /* Skip comments and section headers */
        if (*p == '#' || *p == '[') { line = next ? next + 1 : NULL; continue; }

        /* Look for model = */
        if (strncmp(p, "model", 5) == 0) {
            p += 5;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '=') {
                p++;
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '"') {
                    p++;
                    char *end = strchr(p, '"');
                    if (end) {
                        *end = '\0';
                        model = strdup(p);
                        break;
                    }
                }
            }
        }

        line = next ? next + 1 : NULL;
    }

    free(contents);
    return model;
}

/* ------------------------------------------------------------------ */
/* JWT expiry check                                                    */
/* ------------------------------------------------------------------ */

/* base64url decode into a newly malloc'd NUL-terminated string.
 * Returns NULL on failure. */
static char *base64url_decode(const char *input, size_t input_len) {
    /* base64url uses '-' and '_' instead of '+' and '/' */
    char *tmp = malloc(input_len + 4);
    if (!tmp) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < input_len; i++) {
        char c = input[i];
        if (c == '-') tmp[j++] = '+';
        else if (c == '_') tmp[j++] = '/';
        else tmp[j++] = c;
    }
    /* pad to multiple of 4 */
    while (j % 4 != 0) tmp[j++] = '=';
    tmp[j] = '\0';

    /* Now base64 decode */
    size_t out_len = (j / 4) * 3 + 1;
    char *out = malloc(out_len);
    if (!out) { free(tmp); return NULL; }

    static const int8_t b64_table[256] = {
        ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
        ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
        ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
        ['Y']=24,['Z']=25,
        ['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,['g']=32,['h']=33,
        ['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,['o']=40,['p']=41,
        ['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,['w']=48,['x']=49,
        ['y']=50,['z']=51,
        ['0']=52,['1']=53,['2']=54,['3']=55,['4']=56,['5']=57,['6']=58,['7']=59,
        ['8']=60,['9']=61,['+']=62,['/']=63,['=']=-1
    };

    size_t out_pos = 0;
    for (size_t i = 0; i < j; i += 4) {
        int8_t a = b64_table[(unsigned char)tmp[i]];
        int8_t b = b64_table[(unsigned char)tmp[i+1]];
        int8_t c = b64_table[(unsigned char)tmp[i+2]];
        int8_t d = b64_table[(unsigned char)tmp[i+3]];
        if (a < 0 || b < 0) { free(tmp); free(out); return NULL; }
        out[out_pos++] = (char)((a << 2) | (b >> 4));
        if (c >= 0) out[out_pos++] = (char)(((b & 0xF) << 4) | (c >> 2));
        if (d >= 0) out[out_pos++] = (char)(((c & 0x3) << 6) | d);
    }
    out[out_pos] = '\0';
    free(tmp);
    return out;
}

bool hola_codex_token_is_expired(const char *jwt, int skew_seconds) {
    if (!jwt || !*jwt) return true;

    /* JWT format: header.payload.signature */
    const char *dot1 = strchr(jwt, '.');
    if (!dot1) return true;
    const char *payload_start = dot1 + 1;
    const char *dot2 = strchr(payload_start, '.');
    if (!dot2) return true;

    size_t payload_len = (size_t)(dot2 - payload_start);
    char *payload_json = base64url_decode(payload_start, payload_len);
    if (!payload_json) return true;

    cJSON *payload = cJSON_Parse(payload_json);
    free(payload_json);
    if (!payload) return true;

    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(payload, "exp");
    bool expired = true;
    if (cJSON_IsNumber(exp)) {
        time_t now = time(NULL);
        expired = ((time_t)exp->valuedouble) <= (now + skew_seconds);
    }

    cJSON_Delete(payload);
    return expired;
}

/* ------------------------------------------------------------------ */
/* Token refresh via OAuth                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t size;
} auth_resp_buf_t;

static size_t refresh_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    auth_resp_buf_t *buf = (auth_resp_buf_t *)userp;
    size_t realsize = size * nmemb;
    char *ptr = realloc(buf->data, buf->size + realsize + 1);
    if (!ptr) return 0;
    buf->data = ptr;
    memcpy(&buf->data[buf->size], contents, realsize);
    buf->size += realsize;
    buf->data[buf->size] = '\0';
    return realsize;
}

static char *codex_auth_path(void) {
    char *home = codex_home();
    if (!home) return NULL;
    size_t len = strlen(home) + strlen("/auth.json") + 1;
    char *path = malloc(len);
    if (!path) { free(home); return NULL; }
    snprintf(path, len, "%s/auth.json", home);
    free(home);
    return path;
}

/* Write the entire auth.json back with updated tokens.
 * We preserve all existing fields, only replacing tokens.access_token,
 * tokens.refresh_token, and last_refresh. */
static int write_updated_auth_json(const char *auth_path,
                                     const char *new_access_token,
                                     const char *new_refresh_token) {
    char *contents = hola_read_file(auth_path, 0, NULL);
    if (!contents) return -1;

    cJSON *root = cJSON_Parse(contents);
    free(contents);
    if (!root) return -1;

    cJSON *tokens = cJSON_GetObjectItemCaseSensitive(root, "tokens");
    if (!cJSON_IsObject(tokens)) {
        cJSON_Delete(root);
        return -1;
    }

    /* Replace access_token */
    cJSON *at_item = cJSON_GetObjectItemCaseSensitive(tokens, "access_token");
    if (at_item) cJSON_DeleteItemFromObject(tokens, "access_token");
    cJSON_AddStringToObject(tokens, "access_token", new_access_token);

    /* Replace refresh_token if we got a new one */
    if (new_refresh_token && *new_refresh_token) {
        cJSON *rt_item = cJSON_GetObjectItemCaseSensitive(tokens, "refresh_token");
        if (rt_item) cJSON_DeleteItemFromObject(tokens, "refresh_token");
        cJSON_AddStringToObject(tokens, "refresh_token", new_refresh_token);
    }

    /* Update last_refresh timestamp */
    cJSON *lr = cJSON_GetObjectItemCaseSensitive(root, "last_refresh");
    if (lr) cJSON_DeleteItemFromObject(root, "last_refresh");
    time_t now = time(NULL);
    char ts[64];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    cJSON_AddStringToObject(root, "last_refresh", ts);

    char *json_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_str) return -1;

    FILE *f = fopen(auth_path, "w");
    if (!f) { free(json_str); return -1; }
    fputs(json_str, f);
    fclose(f);
    free(json_str);
    return 0;
}

int hola_codex_token_refresh(hola_codex_auth_t *auth) {
    if (!auth || !auth->refresh_token || !*auth->refresh_token) {
        return -1;
    }

    /* Build form-encoded body */
    char *post_fields = NULL;
    size_t plen = strlen("grant_type=refresh_token&client_id=") +
                  strlen(CODEX_OAUTH_CLIENT_ID) +
                  strlen("&refresh_token=") +
                  strlen(auth->refresh_token) +
                  strlen("&redirect_uri=") +
                  strlen(CODEX_OAUTH_REDIRECT_URI) + 1;
    post_fields = malloc(plen);
    if (!post_fields) return -1;
    snprintf(post_fields, plen,
             "grant_type=refresh_token&client_id=%s&refresh_token=%s&redirect_uri=%s",
             CODEX_OAUTH_CLIENT_ID, auth->refresh_token, CODEX_OAUTH_REDIRECT_URI);

    auth_resp_buf_t buf = {0};
    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) { free(post_fields); return -1; }

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/x-www-form-urlencoded");

    curl_easy_setopt(curl, CURLOPT_URL, OAUTH_TOKEN_URL);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_fields);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, refresh_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(post_fields);

    if (res != CURLE_OK || http_code < 200 || http_code >= 300) {
        free(buf.data);
        return -1;
    }

    cJSON *json = cJSON_Parse(buf.data);
    free(buf.data);
    if (!json) return -1;

    const cJSON *access_token = cJSON_GetObjectItemCaseSensitive(json, "access_token");
    const cJSON *refresh_token = cJSON_GetObjectItemCaseSensitive(json, "refresh_token");

    if (!cJSON_IsString(access_token) || !access_token->valuestring) {
        cJSON_Delete(json);
        return -1;
    }

    /* Update auth struct */
    free(auth->access_token);
    auth->access_token = strdup(access_token->valuestring);

    const char *new_rt = NULL;
    if (cJSON_IsString(refresh_token) && refresh_token->valuestring) {
        new_rt = refresh_token->valuestring;
        free(auth->refresh_token);
        auth->refresh_token = strdup(new_rt);
    }

    auth->token_refreshed = true;

    /* Persist to auth.json */
    char *auth_path = codex_auth_path();
    if (auth_path) {
        write_updated_auth_json(auth_path, access_token->valuestring, new_rt);
        free(auth_path);
    }

    cJSON_Delete(json);
    return 0;
}

int hola_codex_auth_load(hola_codex_auth_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));

    char *home = codex_home();
    if (!home) return -1;

    /* Read auth.json */
    size_t auth_len = strlen(home) + strlen("/auth.json") + 1;
    char *auth_path = malloc(auth_len);
    if (!auth_path) { free(home); return -1; }
    snprintf(auth_path, auth_len, "%s/auth.json", home);

    char *auth_contents = hola_read_file(auth_path, 0, NULL);
    free(auth_path);
    if (!auth_contents) { free(home); return -1; }

    cJSON *root = cJSON_Parse(auth_contents);
    free(auth_contents);
    if (!root) { free(home); return -1; }

    /* Try OPENAI_API_KEY first (for ApiKey mode) */
    char *api_key = hola_json_string_dup(root, "OPENAI_API_KEY");

    /* Try tokens.access_token (for Chatgpt mode) */
    cJSON *tokens = cJSON_GetObjectItemCaseSensitive(root, "tokens");
    char *access_token = NULL;
    char *refresh_token = NULL;
    char *account_id = NULL;
    if (cJSON_IsObject(tokens)) {
        access_token = hola_json_string_dup(tokens, "access_token");
        refresh_token = hola_json_string_dup(tokens, "refresh_token");
        account_id = hola_json_string_dup(tokens, "account_id");
    }

    cJSON_Delete(root);

    if (access_token && *access_token) {
        out->access_token = access_token;
        out->refresh_token = refresh_token;
        out->has_auth = true;
        access_token = NULL;  /* already assigned */
        refresh_token = NULL; /* already assigned */

        /* If we have a refresh_token, check if access_token is expired and refresh */
        if (out->refresh_token && *out->refresh_token &&
            hola_codex_token_is_expired(out->access_token, TOKEN_REFRESH_SKEW_SECONDS)) {
            fprintf(stderr, "[codex] Access token expired, refreshing...\n");
            if (hola_codex_token_refresh(out) == 0) {
                fprintf(stderr, "[codex] Token refreshed successfully.\n");
            } else {
                fprintf(stderr, "[codex] Warning: token refresh failed, using existing token.\n");
            }
        }
    } else if (api_key && *api_key) {
        out->access_token = api_key;
        out->has_auth = true;
        access_token = NULL; /* already assigned */
        free(refresh_token);
        refresh_token = NULL;
    } else {
        free(access_token);
        free(refresh_token);
        free(api_key);
        free(account_id);
        free(home);
        return -1;
    }

    /* If we used access_token, free the api_key we didn't use */
    if (out->access_token != api_key) {
        free(api_key);
    }

    out->account_id = account_id;
    out->base_url = strdup(CODEX_BASE_URL);

    /* Read model from config.toml */
    out->model = read_model_from_config(home);
    if (!out->model) {
        out->model = strdup(DEFAULT_CODEX_MODEL);
    }

    free(home);
    return 0;
}

bool hola_codex_auth_available(void) {
    hola_codex_auth_t auth;
    if (hola_codex_auth_load(&auth) != 0) return false;
    bool available = auth.has_auth;
    hola_codex_auth_free(&auth);
    return available;
}

void hola_codex_auth_free(hola_codex_auth_t *auth) {
    if (!auth) return;
    free(auth->access_token);
    free(auth->refresh_token);
    free(auth->account_id);
    free(auth->model);
    free(auth->base_url);
    memset(auth, 0, sizeof(*auth));
}
