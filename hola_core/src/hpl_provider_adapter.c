/*
 * hpl_provider_adapter.c — Hola Prompt Language (HPL) provider adapters.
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
 * hpl_provider_adapter.c — HPL provider adapters.
 *
 * Translates compiled HPL tiers into provider-native message formats
 * (OpenAI, Anthropic, Ollama/vLLM) with cache breakpoints.
 * See design/hola-lang-tasks/09-hpl-provider-adapter.md.
 */

#include "hola/hpl_provider_adapter.h"

#include <stdlib.h>
#include <string.h>

static char *join_nonempty(const char *a, const char *sep, const char *b) {
    size_t al = a && *a ? strlen(a) : 0;
    size_t bl = b && *b ? strlen(b) : 0;
    size_t sl = al && bl ? strlen(sep) : 0;
    char *out = malloc(al + sl + bl + 1);
    if (!out) return NULL;
    out[0] = '\0';
    if (al) memcpy(out, a, al);
    if (sl) memcpy(out + al, sep, sl);
    if (bl) memcpy(out + al + sl, b, bl);
    out[al + sl + bl] = '\0';
    return out;
}

static void append_history(cJSON *messages, const cJSON *conversation_history) {
    if (!conversation_history) return;
    const cJSON *m = NULL;
    cJSON_ArrayForEach(m, conversation_history) {
        cJSON_AddItemToArray(messages, cJSON_Duplicate((cJSON *)m, 1));
    }
}

cJSON *hpl_adapter_build_messages_openai(const hola_prompt_tiers_t *tiers,
                                         const hola_tool_registry_t *registry,
                                         const cJSON *conversation_history) {
    (void)registry;
    if (!tiers) return NULL;
    cJSON *messages = cJSON_CreateArray();
    char *system = join_nonempty(tiers->tier0, "\n\n", tiers->tier1);
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", system ? system : "");
    cJSON_AddItemToArray(messages, sys);
    free(system);
    append_history(messages, conversation_history);
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", tiers->tier2 ? tiers->tier2 : "");
    cJSON_AddItemToArray(messages, user);
    return messages;
}

cJSON *hpl_adapter_build_messages_anthropic(const hola_prompt_tiers_t *tiers,
                                             const hola_tool_registry_t *registry,
                                             const cJSON *conversation_history) {
    (void)registry;
    if (!tiers) return NULL;
    cJSON *messages = cJSON_CreateArray();
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON *blocks = cJSON_CreateArray();
    const char *parts[2] = { tiers->tier0, tiers->tier1 };
    for (int i = 0; i < 2; i++) {
        if (!parts[i] || !*parts[i]) continue;
        cJSON *block = cJSON_CreateObject();
        cJSON_AddStringToObject(block, "type", "text");
        cJSON_AddStringToObject(block, "text", parts[i]);
        cJSON_AddItemToArray(blocks, block);
    }
    if (conversation_history) {
        const cJSON *m = NULL;
        cJSON_ArrayForEach(m, conversation_history) {
            cJSON *block = cJSON_CreateObject();
            cJSON_AddStringToObject(block, "type", "text");
            const cJSON *content = cJSON_GetObjectItemCaseSensitive((cJSON *)m, "content");
            cJSON_AddStringToObject(block, "text",
                                    (content && cJSON_IsString(content)) ? content->valuestring : "");
            cJSON_AddItemToArray(blocks, block);
        }
    }
    if (tiers->tier2 && *tiers->tier2) {
        cJSON *block = cJSON_CreateObject();
        cJSON_AddStringToObject(block, "type", "text");
        cJSON_AddStringToObject(block, "text", tiers->tier2);
        cJSON_AddItemToArray(blocks, block);
    }
    cJSON_AddItemToObject(user, "content", blocks);
    cJSON_AddItemToArray(messages, user);
    return messages;
}

cJSON *hpl_adapter_build_messages_ollama(const hola_prompt_tiers_t *tiers,
                                         const hola_tool_registry_t *registry,
                                         const cJSON *conversation_history) {
    (void)registry;
    if (!tiers) return NULL;
    cJSON *messages = cJSON_CreateArray();
    char *a = join_nonempty(tiers->tier0, "\n\n", tiers->tier1);
    char *system = join_nonempty(a, "\n\n", tiers->tier2);
    free(a);
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", system ? system : "");
    cJSON_AddItemToArray(messages, sys);
    free(system);
    append_history(messages, conversation_history);
    return messages;
}

cJSON *hpl_adapter_build_tools_openai(const hola_prompt_tiers_t *tiers,
                                       const hola_tool_registry_t *registry) {
    (void)tiers;
    if (!registry) return NULL;
    return hola_tool_registry_build_tools((hola_tool_registry_t *)registry);
}

cJSON *hpl_adapter_build_tools_anthropic(const hola_prompt_tiers_t *tiers,
                                          const hola_tool_registry_t *registry) {
    (void)tiers;
    if (!registry) return NULL;
    cJSON *openai_tools = hola_tool_registry_build_tools((hola_tool_registry_t *)registry);
    if (!openai_tools) return NULL;
    cJSON *out = cJSON_CreateArray();
    const cJSON *t = NULL;
    cJSON_ArrayForEach(t, openai_tools) {
        const cJSON *func = cJSON_GetObjectItemCaseSensitive((cJSON *)t, "function");
        if (!func) continue;
        cJSON *tool = cJSON_CreateObject();
        const cJSON *name = cJSON_GetObjectItemCaseSensitive((cJSON *)func, "name");
        const cJSON *desc = cJSON_GetObjectItemCaseSensitive((cJSON *)func, "description");
        const cJSON *params = cJSON_GetObjectItemCaseSensitive((cJSON *)func, "parameters");
        if (name && cJSON_IsString(name))
            cJSON_AddStringToObject(tool, "name", name->valuestring);
        if (desc && cJSON_IsString(desc))
            cJSON_AddStringToObject(tool, "description", desc->valuestring);
        if (params)
            cJSON_AddItemToObject(tool, "input_schema",
                                  cJSON_Duplicate((cJSON *)params, 1));
        cJSON_AddItemToArray(out, tool);
    }
    cJSON_Delete(openai_tools);
    return out;
}

cJSON *hpl_adapter_build_tools_ollama(const hola_prompt_tiers_t *tiers,
                                      const hola_tool_registry_t *registry) {
    return hpl_adapter_build_tools_openai(tiers, registry);
}

void hpl_adapter_apply_cache_openai(cJSON *messages,
                                    const hola_prompt_tiers_t *tiers) {
    (void)messages;
    (void)tiers;
}

void hpl_adapter_apply_cache_anthropic(cJSON *messages,
                                       const hola_prompt_tiers_t *tiers) {
    (void)tiers;
    if (!messages) return;
    cJSON *m = NULL;
    cJSON_ArrayForEach(m, messages) {
        cJSON *content = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (!content || !cJSON_IsArray(content)) continue;
        cJSON *block = NULL;
        cJSON_ArrayForEach(block, content) {
            cJSON *text = cJSON_GetObjectItemCaseSensitive(block, "text");
            if (!text || !cJSON_IsString(text) || !text->valuestring) continue;
            if (tiers && strstr(tiers->tier0 ? tiers->tier0 : "", text->valuestring) &&
                strcmp(text->valuestring, tiers->tier0 ? tiers->tier0 : "") == 0) {
                cJSON *cc = cJSON_CreateObject();
                cJSON_AddStringToObject(cc, "type", "ephemeral");
                cJSON_AddItemToObject(block, "cache_control", cc);
            } else if (tiers && strstr(tiers->tier1 ? tiers->tier1 : "", text->valuestring) &&
                       strcmp(text->valuestring, tiers->tier1 ? tiers->tier1 : "") == 0) {
                cJSON *cc = cJSON_CreateObject();
                cJSON_AddStringToObject(cc, "type", "ephemeral");
                cJSON_AddItemToObject(block, "cache_control", cc);
            }
        }
    }
}

void hpl_adapter_apply_cache_ollama(cJSON *messages,
                                    const hola_prompt_tiers_t *tiers) {
    (void)messages;
    (void)tiers;
}

const hpl_provider_adapter_t *hpl_adapter_get(hpl_provider_t provider) {
    static hpl_provider_adapter_t openai_adapter = {
        "openai",
        hpl_adapter_build_messages_openai,
        hpl_adapter_build_tools_openai,
        hpl_adapter_apply_cache_openai,
    };
    static hpl_provider_adapter_t anthropic_adapter = {
        "anthropic",
        hpl_adapter_build_messages_anthropic,
        hpl_adapter_build_tools_anthropic,
        hpl_adapter_apply_cache_anthropic,
    };
    static hpl_provider_adapter_t ollama_adapter = {
        "ollama",
        hpl_adapter_build_messages_ollama,
        hpl_adapter_build_tools_ollama,
        hpl_adapter_apply_cache_ollama,
    };
    switch (provider) {
    case HPL_PROVIDER_OPENAI:
    case HPL_PROVIDER_VLLM:
        return &openai_adapter;
    case HPL_PROVIDER_ANTHROPIC:
        return &anthropic_adapter;
    case HPL_PROVIDER_OLLAMA:
        return &ollama_adapter;
    default:
        return NULL;
    }
}