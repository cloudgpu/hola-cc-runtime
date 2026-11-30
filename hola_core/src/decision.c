/*
 * decision.c — Optional local decision provider hook.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 */
#include "hola/decision.h"

#include <pthread.h>
#include <stdlib.h>
#include <stddef.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static hola_decider_fn g_fn;
static void *g_userdata;
static hola_decision_status_fn g_status;
static int g_claimed;

void hola_decision_set_provider(hola_decider_fn fn, void *userdata) {
    pthread_mutex_lock(&g_lock);
    if (!g_claimed) {
        g_fn = fn;
        g_userdata = userdata;
    }
    pthread_mutex_unlock(&g_lock);
}

void hola_decision_claim(hola_decider_fn fn, void *userdata, hola_decision_status_fn status) {
    pthread_mutex_lock(&g_lock);
    g_fn = fn;
    g_userdata = userdata;
    g_status = status;
    g_claimed = fn != NULL;
    pthread_mutex_unlock(&g_lock);
}

int hola_decision_available(void) {
    pthread_mutex_lock(&g_lock);
    int ok = g_fn != NULL;
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int hola_decision_ask(const char *request_json, char **result_json) {
    if (!request_json || !result_json) return -1;
    *result_json = NULL;
    pthread_mutex_lock(&g_lock);
    hola_decider_fn fn = g_fn;
    void *ud = g_userdata;
    pthread_mutex_unlock(&g_lock);
    if (!fn) return -1;
    return fn(request_json, result_json, ud) == 0 && *result_json ? 0 : -1;
}

void hola_decision_set_status(hola_decision_status_fn fn) {
    pthread_mutex_lock(&g_lock);
    if (!g_claimed) g_status = fn;
    pthread_mutex_unlock(&g_lock);
}

const char *hola_decision_status(void) {
    pthread_mutex_lock(&g_lock);
    hola_decision_status_fn fn = g_fn ? g_status : NULL;
    pthread_mutex_unlock(&g_lock);
    return fn ? fn() : NULL;
}

cJSON *hola_decision_question(const cJSON *state, const char *name,
                              const char *type, const char *instructions,
                              const char *const *criteria) {
    if (!state || !name || !type || !instructions || !hola_decision_available())
        return NULL;

    cJSON *req = cJSON_CreateObject();
    cJSON *q = cJSON_CreateObject();
    cJSON *crit = cJSON_CreateObject();
    cJSON *copy = cJSON_Duplicate(state, 1);
    if (!req || !q || !crit || !copy) {
        cJSON_Delete(req); cJSON_Delete(q); cJSON_Delete(crit); cJSON_Delete(copy);
        return NULL;
    }
    cJSON_AddStringToObject(q, "type", type);
    cJSON_AddStringToObject(q, "instructions", instructions);
    for (; criteria && criteria[0] && criteria[1]; criteria += 2)
        cJSON_AddStringToObject(crit, criteria[0], criteria[1]);
    cJSON_AddItemToObject(q, "criteria", crit);
    cJSON_AddItemToObject(req, "state", copy);
    cJSON *qs = cJSON_AddObjectToObject(req, "questions");
    char *body = NULL;
    if (qs && cJSON_AddItemToObject(qs, name, q)) {
        body = cJSON_PrintUnformatted(req);
        q = NULL;
    }
    cJSON_Delete(q);
    cJSON_Delete(req);
    if (!body) return NULL;

    char *out = NULL;
    int rc = hola_decision_ask(body, &out);
    free(body);
    if (rc != 0 || !out) return NULL;

    cJSON *root = cJSON_Parse(out);
    free(out);
    const cJSON *item = cJSON_IsArray(root) ? cJSON_GetArrayItem(root, 0) : root;
    const cJSON *ans = cJSON_GetObjectItemCaseSensitive(item, "answers");
    cJSON *answer = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(ans, name), 1);
    cJSON_Delete(root);
    return answer;
}
