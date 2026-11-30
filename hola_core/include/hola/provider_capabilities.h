/*
 * provider_capabilities.h — Provider capability discovery.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_PROVIDER_CAPABILITIES_H
#define HOLA_PROVIDER_CAPABILITIES_H

#include "provider.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hola_provider_capabilities {
    unsigned context_length;     /* max input tokens */
    unsigned max_output_tokens;  /* max tokens per response */
    bool supports_tools;
    bool supports_streaming;
    bool supports_vision;
} hola_provider_capabilities_t;

/* Fill caps with safe defaults and provider-specific overrides. */
void hola_provider_capabilities(hola_provider_t *provider,
                                hola_provider_capabilities_t *caps);

/* Look up known models; falls back to conservative defaults. */
void hola_provider_capabilities_by_model(const char *provider_name,
                                         const char *model,
                                         hola_provider_capabilities_t *caps);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PROVIDER_CAPABILITIES_H */
