/*
 * provider_bitnet.c — BitNet / llama.cpp local inference.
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
 * provider_bitnet.c — BitNet / llama.cpp local inference.
 */

#include "hola/provider.h"
#include "hola/provider_capabilities.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include "hola/http_transport.h"

/* ------------------------------------------------------------------ */
/* BitNet provider state                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    hola_provider_t base;
    pid_t child_pid;
    char *error_str;
    long last_status;
    int ctx_size;
} bitnet_provider_t;

/* ------------------------------------------------------------------ */
/* Health polling                                                     */
/* ------------------------------------------------------------------ */

static bool poll_endpoint(const char *url, int max_seconds) {
    for (int i = 0; i < max_seconds * 10; i++) {
        CURL *curl = curl_easy_init();
        if (!curl) { usleep(100000); continue; }
        curl_easy_setopt(curl, CURLOPT_URL, url);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 2L);
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        CURLcode res = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);
        if (res == CURLE_OK && status == 200) return true;
        usleep(100000);
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Vtable methods                                                     */
/* ------------------------------------------------------------------ */

static void bitnet_destroy(hola_provider_t *p) {
    bitnet_provider_t *bp = (bitnet_provider_t *)p;
    if (bp->child_pid > 0) {
        kill(bp->child_pid, SIGTERM);
        int status;
        for (int i = 0; i < 50; i++) {
            if (waitpid(bp->child_pid, &status, WNOHANG) == bp->child_pid) break;
            usleep(100000);
        }
        if (kill(bp->child_pid, 0) == 0) {
            kill(bp->child_pid, SIGKILL);
            waitpid(bp->child_pid, &status, 0);
        }
    }
    free(p->provider_name);
    free(p->model);
    free(p->base_url);
    free(p->api_key);
    free(bp->error_str);
    free(bp);
}

static long bitnet_last_http_status(const hola_provider_t *p) {
    return ((bitnet_provider_t *)p)->last_status;
}

static const char *bitnet_last_error(const hola_provider_t *p) {
    const char *e = ((bitnet_provider_t *)p)->error_str;
    return e ? e : "";
}

/* We reuse the OpenAI provider's chat logic by creating a child
   OpenAI provider pointed at localhost. */
extern hola_provider_t *hola_provider_create(const char*,const char*,const char*,const char*,const char*);
extern int hola_provider_chat(hola_provider_t*,const char*,const hola_message_t*,const cJSON*,float,unsigned,hola_response_t**);
extern void hola_provider_destroy(hola_provider_t*);

static int bitnet_chat(hola_provider_t *p,
                       const char *model,
                       const hola_message_t *messages,
                       const cJSON *tools,
                       float temperature,
                       unsigned max_tokens,
                       hola_response_t **out_resp) {
    bitnet_provider_t *bp = (bitnet_provider_t *)p;
    /* The base_url is already set to the local server URL */
    hola_provider_t *local = hola_provider_create("openai", model, p->base_url, "", "chat_completions");
    if (local) hola_provider_set_trace_path(local, p->trace_path);
    int rc = hola_provider_chat(local, model, messages, tools, temperature, max_tokens, out_resp);
    bp->last_status = hola_provider_last_http_status(local);
    if (rc != 0) {
        const char *err = hola_provider_last_error(local);
        free(bp->error_str);
        bp->error_str = strdup(err && *err ? err : "BitNet request failed");
    }
    hola_provider_destroy(local);
    return rc;
}

static int bitnet_chat_stream(hola_provider_t *p,
                              const char *model,
                              const hola_message_t *messages,
                              const cJSON *tools,
                              float temperature,
                              unsigned max_tokens,
                              hola_response_t **out_resp,
                              void (*on_delta)(const char*, void*),
                              void (*on_reasoning)(const char*, void*),
                              void *userdata) {
    (void)on_delta; (void)on_reasoning; (void)userdata;
    return bitnet_chat(p, model, messages, tools, temperature, max_tokens, out_resp);
}

static void bitnet_capabilities(hola_provider_t *p,
                                hola_provider_capabilities_t *caps) {
    bitnet_provider_t *bp = (bitnet_provider_t *)p;
    if (bp->ctx_size > 0) caps->context_length = (unsigned)bp->ctx_size;
    caps->supports_tools = true;
    caps->supports_streaming = false;
    caps->supports_vision = false;
}

static const hola_provider_vtable_t bitnet_vtable = {
    .chat = bitnet_chat,
    .chat_stream = bitnet_chat_stream,
    .destroy = bitnet_destroy,
    .last_http_status = bitnet_last_http_status,
    .last_error = bitnet_last_error,
    .capabilities = bitnet_capabilities,
};

/* ------------------------------------------------------------------ */
/* Constructor                                                        */
/* ------------------------------------------------------------------ */

hola_provider_t *hola_bitnet_provider_create(const char *llama_server_path,
                                                  const char *model_path,
                                                  const char *host,
                                                  int port,
                                                  int n_threads,
                                                  int ctx_size,
                                                  int n_predict,
                                                  float temperature) {
    if (!llama_server_path || !model_path) return NULL;
    bitnet_provider_t *bp = calloc(1, sizeof(*bp));
    if (!bp) return NULL;
    bp->base.vt = &bitnet_vtable;
    bp->base.provider_name = strdup("bitnet");
    bp->base.model = strdup("local");
    bp->error_str = strdup("");
    bp->ctx_size = ctx_size > 0 ? ctx_size : 4096;

    bp->child_pid = fork();
    if (bp->child_pid < 0) { free(bp); return NULL; }

    if (bp->child_pid == 0) {
        char sport[16], sthreads[16], sctx[16], spredict[16], stemp[16];
        snprintf(sport, sizeof(sport), "%d", port);
        snprintf(sthreads, sizeof(sthreads), "%d", n_threads);
        snprintf(sctx, sizeof(sctx), "%d", ctx_size);
        snprintf(spredict, sizeof(spredict), "%d", n_predict);
        snprintf(stemp, sizeof(stemp), "%f", temperature);
        if (!freopen("/dev/null", "w", stdout) ||
            !freopen("/dev/null", "w", stderr)) {
            _exit(1);
        }
        execlp(llama_server_path, llama_server_path,
               "-m", model_path,
               "--host", host,
               "--port", sport,
               "-t", sthreads,
               "-c", sctx,
               "-n", spredict,
               "--temp", stemp,
               "-ngl", "0",
               "-cb",
               (char *)NULL);
        _exit(127);
    }

    char url[256];
    snprintf(url, sizeof(url), "http://%s:%d/v1", host, port);
    bp->base.base_url = strdup(url);

    fprintf(stderr, "[bitnet] Starting llama-server (pid %d) on %s ...\n",
            (int)bp->child_pid, url);

    char health_url[512];
    snprintf(health_url, sizeof(health_url), "http://%s:%d/health", host, port);
    if (!poll_endpoint(health_url, 120)) {
        fprintf(stderr, "[bitnet] Server failed to start within 120s\n");
        kill(bp->child_pid, SIGTERM);
        waitpid(bp->child_pid, NULL, 0);
        free(bp->base.base_url);
        free(bp);
        return NULL;
    }

    /* Wait for model load */
    char models_url[512];
    snprintf(models_url, sizeof(models_url), "http://%s:%d/v1/models", host, port);
    for (int i = 0; i < 300; i++) {
        CURL *curl = curl_easy_init();
        if (curl) {
            curl_easy_setopt(curl, CURLOPT_URL, models_url);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 2L);
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
            CURLcode res = curl_easy_perform(curl);
            long status = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            curl_easy_cleanup(curl);
            if (res == CURLE_OK && status == 200) {
                fprintf(stderr, "[bitnet] Model loaded — warming up ...\n");
                sleep(5);
                fprintf(stderr, "[bitnet] Ready.\n");
                break;
            }
        }
        usleep(100000);
    }

    return &bp->base;
}
