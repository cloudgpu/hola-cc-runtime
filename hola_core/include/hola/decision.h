/*
 * decision.h — Optional local decision provider hook.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * A plugin (e.g. hola-coder's Laya plugin) may register a small, fast,
 * structured-output "decider". The agent core consults it at a few bounded
 * decision points and always has a deterministic fallback, so the core never
 * depends on a decider being present, loaded, or confident.
 */
#ifndef HOLA_DECISION_H
#define HOLA_DECISION_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* request_json: Laya-style typed question request. On success (return 0) the
 * decider stores a malloc'd JSON string in *result_json; the caller frees it
 * with free(). Return non-zero when unavailable (model not ready, error). */
typedef int (*hola_decider_fn)(const char *request_json,
                               char **result_json,
                               void *userdata);

/* Install (or clear with fn == NULL) the process-wide decider. */
void hola_decision_set_provider(hola_decider_fn fn, void *userdata);

/* Optional one-word status for UIs ("ready", "downloading model", ...). */
typedef const char *(*hola_decision_status_fn)(void);
void hola_decision_set_status(hola_decision_status_fn fn);

void hola_decision_claim(hola_decider_fn fn, void *userdata, hola_decision_status_fn status);
const char *hola_decision_status(void);   /* NULL when no decider/status */

/* Non-zero when a decider is installed. */
int hola_decision_available(void);

/* Ask the installed decider. Returns 0 on success, -1 when no decider is
 * installed or it declined/failed. Thread-safe. */
int hola_decision_ask(const char *request_json, char **result_json);

/* Ask one typed question (`type` "choice" or "noul") and return its answer
 * object, or NULL when no decider answers. `state` is copied. `criteria` is a
 * NULL-terminated list of {option, meaning} string pairs. Caller frees the
 * result with cJSON_Delete(). */
cJSON *hola_decision_question(const cJSON *state, const char *name,
                              const char *type, const char *instructions,
                              const char *const *criteria);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_DECISION_H */
