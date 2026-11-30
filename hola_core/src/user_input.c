/*
 * user_input.c — Hook for asking the interactive user a question mid-turn.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 */
#include "hola/user_input.h"

#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static hola_user_input_fn g_fn;
static void *g_userdata;

void hola_user_input_set_handler(hola_user_input_fn fn, void *userdata) {
    pthread_mutex_lock(&g_lock);
    g_fn = fn;
    g_userdata = userdata;
    pthread_mutex_unlock(&g_lock);
}

int hola_user_input_available(void) {
    pthread_mutex_lock(&g_lock);
    int ok = g_fn != NULL;
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int hola_user_input_ask(const char *questions_json, char **answers_json) {
    if (!questions_json || !answers_json) return -1;
    *answers_json = NULL;
    pthread_mutex_lock(&g_lock);
    hola_user_input_fn fn = g_fn;
    void *ud = g_userdata;
    pthread_mutex_unlock(&g_lock);
    if (!fn) return -1;
    /* The handler may block until the user answers, so it runs without the lock. */
    if (fn(questions_json, answers_json, ud) != 0 || !*answers_json) {
        free(*answers_json);
        *answers_json = NULL;
        return -1;
    }
    return 0;
}
