/*
 * skills.h — Skill loading, activation, and persistence for Hola Agent.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_SKILLS_H
#define HOLA_SKILLS_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque skill collection. */
typedef struct hola_skills hola_skills_t;

/* A single loaded skill. */
typedef struct hola_skill hola_skill_t;

/* Create/destroy a skill collection. New collections start with refcount 1.
   hola_skills_free() decrements the refcount and releases resources when it
   reaches zero. */
hola_skills_t *hola_skills_new(void);
void hola_skills_free(hola_skills_t *skills);

/* Increment the refcount. Returns the same pointer. */
hola_skills_t *hola_skills_ref(hola_skills_t *skills);

/* Load all skills found under a directory. Returns number loaded or -1 on error. */
int hola_skills_load_directory(hola_skills_t *skills, const char *dir);

/* Load from a colon-separated list of directories. Returns total loaded or -1. */
int hola_skills_load_search_paths(hola_skills_t *skills, const char *paths);

/* Accessors. */
size_t hola_skills_count(const hola_skills_t *skills);
const hola_skill_t *hola_skills_get(const hola_skills_t *skills, size_t idx);
const hola_skill_t *hola_skills_find(const hola_skills_t *skills, const char *name);

const char *hola_skill_name(const hola_skill_t *skill);
const char *hola_skill_version(const hola_skill_t *skill);
const char *hola_skill_description(const hola_skill_t *skill);
const char *hola_skill_prompt(const hola_skill_t *skill);
const char *const *hola_skill_toolsets(const hola_skill_t *skill);
const char *const *hola_skill_mcp_servers(const hola_skill_t *skill);

/* Activation controls which skills are injected into the system prompt. */
int hola_skill_activate(hola_skills_t *skills, const char *name);
void hola_skill_deactivate(hola_skills_t *skills, const char *name);
bool hola_skill_is_active(const hola_skills_t *skills, const char *name);

/* Build a markdown block of all active skill prompts. Caller frees result. */
char *hola_skills_build_active_prompt(const hola_skills_t *skills);

/* Resolve explicit skill references in a user message: `$name`, a leading
   `/name`, or the `[skill: name ...]` marker a front-end may emit. Returns a
   new string with each referenced skill's prompt appended (skills already
   active in the system prompt are skipped), or NULL when nothing resolves.
   Caller frees. Only exact names match, so ordinary text and paths are left
   alone. */
char *hola_skills_expand_mentions(const hola_skills_t *skills, const char *text);

/* Build a markdown list of all loaded skills. Caller frees result. */
char *hola_skills_list_markdown(const hola_skills_t *skills);

/* System-prompt section naming every loaded skill with a one-line
   description, sorted by name, so the model knows what skill_view can load.
   NULL when no skills are loaded. Caller frees. */
char *hola_skills_index_prompt(const hola_skills_t *skills);

/* Save (create or overwrite) a skill under the given directory.
   name:     skill id (used for directory name)
   prompt:   SKILL.md content
   meta_json: optional skill.json content; if NULL a default is written.
   Returns 0 on success, -1 on failure. */
int hola_skills_save(const char *dir, const char *name,
                     const char *prompt, const char *meta_json);

/* Convenience: default user skills directory, ~/.hola/skills.
   Returns allocated path or NULL. Caller frees. */
char *hola_skills_default_dir(void);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_SKILLS_H */
