/*
 * provider_capabilities.c — Provider capability discovery.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/provider_capabilities.h"
#include <ctype.h>
#include <string.h>

typedef struct {
    const char *key;            /* provider:model substring */
    unsigned context_length;
    unsigned max_output_tokens;
    bool supports_tools;
    bool supports_streaming;
    bool supports_vision;
} cap_entry_t;

static const cap_entry_t KNOWN[] = {
    /* OpenAI */
    { "gpt-4o",           128000, 16384, true, true, true },
    { "gpt-4o-mini",       128000, 16384, true, true, true },
    { "gpt-4-turbo",       128000, 4096,  true, true, false },
    { "gpt-4",              8192, 8192,  true, true, false },
    { "gpt-3.5-turbo",     16385, 4096,  true, true, false },

    /* Anthropic (via OpenAI-compatible proxy) */
    { "claude-3-5-sonnet", 200000, 8192, true, true, true },
    { "claude-3-5-haiku",  200000, 4096, true, true, true },
    { "claude-3-opus",     200000, 4096, true, true, true },

    /* Google (Gemini via proxy) */
    { "gemini-1.5-pro",    2097152, 8192, true, true, true },
    { "gemini-1.5-flash",  1048576, 8192, true, true, true },

    /* Alibaba Qwen */
    { "qwen2.5",           131072, 8192, true, true, false },
    { "qwen2.5-coder",     131072, 8192, true, true, false },

    /* DeepSeek on QwenCloud: text and image input (qwencloud.com model page). Output limit
     * is quoted as 384K-393K; 64K is used for the budget. */
    { "deepseek-v4.1-flash", 1048576, 65536, true, true, true },

    /* Meta muse-spark-1.3-contributor: image input per third-party listings (not Meta docs). */
    { "muse-spark-1.3", 128000, 32768, true, true, true },

    /* MiniMax / Ollama common aliases */
    { "minimax-m3",         32768, 4096, true, true, false },
    { "llama3.1",          131072, 4096, true, true, false },
    { "llama3.2",          131072, 4096, true, true, false },
    { "mistral",            32768, 4096, true, true, false },
    { "codellama",          16384, 4096, true, true, false },

    { NULL, 0, 0, false, false, false }
};

static void strtolower(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; i + 1 < n && src[i]; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

void hola_provider_capabilities_by_model(const char *provider_name,
                                         const char *model,
                                         hola_provider_capabilities_t *caps) {
    /* Safe defaults */
    caps->context_length = 128000;
    caps->max_output_tokens = 4096;
    caps->supports_tools = true;
    caps->supports_streaming = true;
    caps->supports_vision = false;

    if (!model) return;
    char mlow[128];
    strtolower(mlow, model, sizeof(mlow));

    for (const cap_entry_t *e = KNOWN; e->key; e++) {
        if (strstr(mlow, e->key)) {
            caps->context_length = e->context_length;
            caps->max_output_tokens = e->max_output_tokens;
            caps->supports_tools = e->supports_tools;
            caps->supports_streaming = e->supports_streaming;
            caps->supports_vision = e->supports_vision;
            return;
        }
    }

    /* Local providers are often smaller context */
    if (provider_name) {
        char plow[64];
        strtolower(plow, provider_name, sizeof(plow));
        if (strstr(plow, "bitnet") || strstr(plow, "local")) {
            caps->context_length = 4096;
            caps->max_output_tokens = 2048;
            caps->supports_streaming = false;
            caps->supports_vision = false;
        }
    }
}

void hola_provider_capabilities(hola_provider_t *provider,
                                hola_provider_capabilities_t *caps) {
    hola_provider_capabilities_by_model(
        provider ? provider->provider_name : NULL,
        provider ? provider->model : NULL,
        caps);

    /* Allow providers to override defaults (e.g. BitNet ctx_size). */
    hola_provider_capabilities_query(provider, caps);
}
