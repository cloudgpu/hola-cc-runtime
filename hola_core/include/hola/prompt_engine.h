/*
 * prompt_engine.h — Unified prompt generation: agent system prompts (HPL)
 * and brief/engine-template expansion (task/image/video/foto-kit).
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_PROMPT_ENGINE_H
#define HOLA_PROMPT_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include "agent_config.h"
#include "tool_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum hola_prompt_kind {
    HOLA_PROMPT_KIND_AGENT_SYSTEM = 0, /* HPL agent system prompt */
    HOLA_PROMPT_KIND_TASK,             /* brief -> full task prompt for an agent CLI */
    HOLA_PROMPT_KIND_IMAGE,
    HOLA_PROMPT_KIND_VIDEO,
    HOLA_PROMPT_KIND_FOTO_KIT
} hola_prompt_kind_t;

typedef struct hola_prompt_request {
    hola_prompt_kind_t kind;
    const char *brief;          /* short input for TASK/IMAGE/VIDEO/FOTO_KIT */
    const char *engine_name;    /* IMAGE/VIDEO only; NULL/"auto" = default engine */
    const char *foto_kind;      /* FOTO_KIT only: character | place | product */
    const char *foto_mode;      /* FOTO_KIT only: prompt | expand | upload */
    const char *foto_title;     /* FOTO_KIT only, may be NULL */
    const char *foto_refs;      /* FOTO_KIT only, comma-separated URLs, may be NULL */
} hola_prompt_request_t;

/* Opaque ADK-pluggable engine-profile registry. API shape mirrors
 * hola_skills_t (hola/skills.h) exactly: bundled/env/user/project
 * directories loaded in order, later directories override earlier
 * profiles of the same name. */
typedef struct hola_prompt_engines hola_prompt_engines_t;

hola_prompt_engines_t *hola_prompt_engines_new(void);
void hola_prompt_engines_free(hola_prompt_engines_t *engines);

/* Registers the compiled-in mode skeletons and engine profiles (the
 * current hola-prompt ENGINE_PROFILES[] table). Always call this first;
 * later _load_directory/_load_search_paths calls override by name. */
int hola_prompt_engines_load_builtin(hola_prompt_engines_t *engines);

/* Load all engine profiles found under a directory (one subdirectory per
 * profile: <dir>/<name>/ENGINE.md + <dir>/<name>/engine.json). Returns
 * number loaded/overridden, or -1 on error. Missing dir is not an error
 * (returns 0), matching hola_skills_load_directory(). */
int hola_prompt_engines_load_directory(hola_prompt_engines_t *engines, const char *dir);

/* Load from a colon-separated list of directories. Returns total loaded
 * or -1. */
int hola_prompt_engines_load_search_paths(hola_prompt_engines_t *engines, const char *paths);

/* Find a profile by exact name ("auto" if name is NULL/empty), or NULL if
 * not found. */
const char *hola_prompt_engines_find_media(const hola_prompt_engines_t *engines, const char *name);
const char *hola_prompt_engines_find_guidance(const hola_prompt_engines_t *engines, const char *name);
bool hola_prompt_engines_has(const hola_prompt_engines_t *engines, const char *name);

/* Registers or overrides one profile at runtime (e.g. a Hola Foto model
 * id discovered via a live API call, not from disk or the built-in
 * table). Same override-by-name semantics as the loaders above. */
void hola_prompt_engines_adopt(hola_prompt_engines_t *engines, const char *name,
                               const char *media, const char *guidance);

/* Iterate every loaded profile (name, media) in load order, for
 * --list-engines-style output. */
void hola_prompt_engines_list(const hola_prompt_engines_t *engines,
                              void (*cb)(const char *name, const char *media, void *ud),
                              void *ud);

/* Convenience: default user prompt-engines directory, ~/.hola/prompt-engines.
 * Returns allocated path or NULL. Caller frees. */
char *hola_prompt_engines_default_dir(void);

/* True if `name` matches a live Hola Foto model id pattern
 * (photo-create-*, photo-edit-*, video-*) rather than a static engine
 * table entry. */
bool hola_prompt_engine_is_hola_foto_model_id(const char *name);

/* "image" | "video" | "both", inferred from a Hola Foto model id's
 * prefix. Returns "both" if name is NULL or doesn't match a known
 * prefix. */
const char *hola_prompt_engine_hola_foto_model_media(const char *name);

/* Builds the requested prompt.
 *
 * HOLA_PROMPT_KIND_AGENT_SYSTEM: dispatches to hola_prompt_build_hpl()
 * using cfg->knowledge_graph; `engines`, `req->brief`, and the other
 * request fields are ignored.
 *
 * TASK/IMAGE/VIDEO/FOTO_KIT: looks up req->engine_name (TASK ignores it)
 * in `engines`, renders the matching built-in mode-skeleton template with
 * the profile's guidance text (and, for TASK, a tool-name hint built from
 * `registry`), and returns the rendered system-prompt string.
 *
 * Returns a malloc'd string, or NULL with *out_error set (also malloc'd;
 * caller frees) on failure (e.g. unknown engine name for IMAGE/VIDEO). */
char *hola_prompt_engine_build(const hola_agent_config_t *cfg,
                                const hola_tool_registry_t *registry,
                                const hola_prompt_engines_t *engines,
                                const hola_prompt_request_t *req,
                                char **out_error);

/* Builds the user-turn message to send alongside the system prompt from
 * hola_prompt_engine_build() (e.g. "Write a full Hola agent task prompt
 * (markdown) for this brief:\n\n<brief>" for TASK). Returns a malloc'd
 * string, or NULL on allocation failure. */
char *hola_prompt_engine_build_user_message(const hola_prompt_request_t *req,
                                            const char *engine_name_or_auto);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PROMPT_ENGINE_H */
