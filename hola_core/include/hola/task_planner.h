/*
 * task_planner.h — Task planning and plan persistence for agentic workflows.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_TASK_PLANNER_H
#define HOLA_TASK_PLANNER_H

#include "provider.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum hola_task_status {
    HOLA_TASK_PENDING = 0,
    HOLA_TASK_ACTIVE,
    HOLA_TASK_DONE,
    HOLA_TASK_FAILED
} hola_task_status_t;

typedef struct hola_task {
    char *id;
    char *title;
    char *description;
    hola_task_status_t status;
    int priority;                 /* higher = more important */
    char **depends_on;            /* NULL-terminated array of task ids */
    char *created_at;
    char *completed_at;
} hola_task_t;

typedef struct hola_task_plan {
    char *id;
    char *goal;
    hola_task_t *tasks;
    size_t task_count;
    size_t task_cap;
    char *created_at;
    char *session;   /* chat (session id) that created the plan; NULL = unbound */
} hola_task_plan_t;

/* Create/destroy plans and tasks */
hola_task_plan_t *hola_task_plan_create(const char *goal);
void hola_task_plan_free(hola_task_plan_t *plan);

/* Bind a plan to a chat (session id). NULL or empty clears the binding. */
void hola_task_plan_set_session(hola_task_plan_t *plan, const char *session_id);

/* Add a task. Returns the new task id or NULL. */
const char *hola_task_plan_add_task(hola_task_plan_t *plan,
                                    const char *title,
                                    const char *description,
                                    int priority,
                                    const char *const *depends_on);

/* Persistence under root/.hola/tasks/<plan_id>.json */
int hola_task_plan_save(const char *project_root, const hola_task_plan_t *plan);
hola_task_plan_t *hola_task_plan_load(const char *project_root,
                                      const char *plan_id);

/* Load the most recently created plan, or NULL if none.
   session_id non-empty: only plans bound to that session count (unbound legacy
   plans and other chats' plans are never returned; NULL when there is none).
   session_id NULL or empty: the newest plan in the project, bound or not. */
hola_task_plan_t *hola_task_plan_load_current(const char *project_root,
                                              const char *session_id);

/* Mark a task's status. Writes disk. Returns 0 on success. */
int hola_task_plan_mark_status(const char *project_root,
                               const char *plan_id,
                               const char *task_id,
                               hola_task_status_t status);

/* Return tasks left ACTIVE by a run that was interrupted or failed to PENDING
   and save. Returns the number reset, or -1 when the plan cannot be loaded. */
int hola_task_plan_reset_active(const char *project_root, const char *plan_id);

/* Return the next pending task (respects depends_on), mark it active, and save.
   Returned pointer is borrowed from the plan; free the plan when done. */
hola_task_t *hola_task_plan_next_pending(hola_task_plan_t *plan);

/* Format the plan as a compact markdown list. Caller frees. */
char *hola_task_plan_to_markdown(const hola_task_plan_t *plan);

/* Simple heuristic planner: one task containing the goal. */
hola_task_plan_t *hola_task_planner_plan_simple(const char *goal);

/* LLM-assisted planner. Falls back to simple plan on failure.
   Context may be NULL. */
hola_task_plan_t *hola_task_planner_plan_with_provider(
    hola_provider_t *provider,
    const char *model,
    const char *goal,
    const char *context);

const char *hola_task_status_name(hola_task_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_TASK_PLANNER_H */
