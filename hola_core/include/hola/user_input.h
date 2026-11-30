/*
 * user_input.h — Hook for asking the interactive user a question mid-turn.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * A front end (the hola-coder app server, for example) installs a handler that
 * shows the questions to the user and waits for the answers. Tools call
 * hola_user_input_ask() and get no answer when no handler is installed, so the
 * core never depends on an interactive client being present.
 */
#ifndef HOLA_USER_INPUT_H
#define HOLA_USER_INPUT_H

#ifdef __cplusplus
extern "C" {
#endif

/* questions_json: a JSON array of questions in the client protocol shape
 * (id, header, question, options, multiSelect, isOther, isSecret). On success
 * (return 0) the handler stores a malloc'd JSON object in *answers_json, in the
 * shape {"answers":{"<id>":{"answers":["..."]}}}; the caller frees it with
 * free(). Return non-zero when the user could not be asked (interrupted,
 * shutting down, client gone). */
typedef int (*hola_user_input_fn)(const char *questions_json,
                                  char **answers_json,
                                  void *userdata);

/* Install (or clear with fn == NULL) the process-wide handler. */
void hola_user_input_set_handler(hola_user_input_fn fn, void *userdata);

/* Non-zero when a handler is installed. */
int hola_user_input_available(void);

/* Ask the installed handler. Returns 0 and a malloc'd answers_json on success,
 * -1 when no handler is installed or it failed. Thread-safe. */
int hola_user_input_ask(const char *questions_json, char **answers_json);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_USER_INPUT_H */
