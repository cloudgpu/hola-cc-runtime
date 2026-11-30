/*
 * hpl_frame.h — HPL continuation frame (§state).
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
 * A continuation frame is the smallest prompt text that tells a model where a
 * long task stands: the goal, the plan position, a bounded trail of what it
 * already did, and the names of the tools that hold older state. It is rebuilt
 * every turn and is capped, so it never grows with the length of the task.
 */
#ifndef HOLA_HPL_FRAME_H
#define HOLA_HPL_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include "task_planner.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HOLA_HPL_FRAME_TRAIL_MAX 16
#define HOLA_HPL_FRAME_DEFAULT_TOKENS 800
#define HOLA_HPL_FRAME_OUTCOME_MAX 80
#define HOLA_HPL_FRAME_CHANGED_MAX 10

typedef struct hola_hpl_frame hola_hpl_frame_t;

hola_hpl_frame_t *hola_hpl_frame_new(void);
void hola_hpl_frame_free(hola_hpl_frame_t *frame);

/* Forget the trail (new task). */
void hola_hpl_frame_reset(hola_hpl_frame_t *frame);

/* Record one executed tool call. `arguments_json` may be NULL; the most
 * identifying argument (path, command, query, ...) is kept, shortened.
 * `result_text` is what the tool returned; a one-line outcome (first useful
 * line, non-zero exit code, error reason) of at most OUTCOME_MAX chars is kept.
 * `changed` marks a call that modified the project; its target is added to
 * the never-trimmed changed list. `shell` marks a shell-exec call; only runs
 * of those trigger the "stuck probing" warning (reading many different files
 * in a row is progress, not a loop). */
void hola_hpl_frame_record(hola_hpl_frame_t *frame,
                           const char *tool,
                           const char *arguments_json,
                           bool ok,
                           const char *result_text,
                           bool changed,
                           bool shell);

/* Reduce a tool result to a one-line outcome (exposed for tests). */
void hola_hpl_frame_outcome(const char *result_text, char *out, size_t cap);

/* Number of calls recorded since reset (not capped). */
unsigned hola_hpl_frame_total(const hola_hpl_frame_t *frame);

/* Render the §state section. `goal` is the session objective; `now` the current request (omitted when
 * NULL or equal to goal). Either, and `plan`, may be NULL. `plan_tools` and
 * `history_tools` are NULL-terminated name lists naming the tools that manage
 * the plan and that recover archived history; only tools actually usable
 * should be passed. The output is trimmed (oldest trail lines first) to fit
 * `max_tokens` (0 = HOLA_HPL_FRAME_DEFAULT_TOKENS). Caller frees. */
char *hola_hpl_frame_render(const hola_hpl_frame_t *frame,
                            const char *goal,
                            const char *now,
                            const hola_task_plan_t *plan,
                            const char *const *plan_tools,
                            const char *const *history_tools,
                            unsigned max_tokens);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HPL_FRAME_H */
