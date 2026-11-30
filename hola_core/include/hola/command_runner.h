/*
 * command_runner.h — Safer subprocess execution with timeout and output limits.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_COMMAND_RUNNER_H
#define HOLA_COMMAND_RUNNER_H

#include "hola/command_safety.h"
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Approval callback: return true to allow the command, false to block it. */
typedef bool (*hola_command_approval_cb_t)(const char *command,
                                            hola_command_risk_t risk,
                                            const char *reason,
                                            void *userdata);

typedef struct hola_command_options {
    const char *cwd;             /* working directory, or NULL for current */
    char **env;                  /* NULL-terminated KEY=VALUE overrides, or NULL */
    unsigned timeout_ms;         /* 0 for default (30min hard ceiling) */
    size_t max_output_bytes;     /* 0 for default (128 KiB) */
    bool capture_stderr;         /* combine stderr into stdout (default true) */
    hola_command_risk_t risk;    /* pre-classified risk; DANGEROUS blocks */
    bool block_dangerous;        /* default true */
    bool require_approval;       /* if true and risk needs approval, fail without callback */
    hola_command_approval_cb_t on_approval_required;
    void *approval_userdata;
} hola_command_options_t;

typedef struct hola_command_result {
    int exit_code;
    char *output;                /* stdout (+ stderr if capture_stderr) */
    size_t output_len;
    bool truncated;
    bool timed_out;
    bool killed;
    bool blocked;
    hola_command_risk_t risk;
    char *blocked_reason;
    unsigned runtime_ms;
} hola_command_result_t;

static inline hola_command_options_t hola_command_options_default(void) {
    hola_command_options_t o = {0};
    o.timeout_ms = 30u * 60u * 1000u;
    o.max_output_bytes = 128 * 1024;
    o.capture_stderr = true;
    o.risk = HOLA_RISK_LOW;
    o.block_dangerous = true;
    o.require_approval = false;
    o.on_approval_required = NULL;
    o.approval_userdata = NULL;
    return o;
}

void hola_command_result_free(hola_command_result_t *r);

/* Run a shell command safely. Options may be NULL for defaults. */
hola_command_result_t *hola_command_run(const char *command,
                                        const hola_command_options_t *options);

/* Return true if a simple command token exists in PATH or as a shell builtin.
 * Returns true for complex/ambiguous tokens so callers do not block them. */
bool hola_command_exists(const char *cmd);

/* Extract the first executable command token from a command line, skipping
 * common prefixes (sudo, env, nice, etc.) and variable assignments.
 * Returns NULL if the line starts with a shell keyword or is too complex.
 * Caller frees the returned string. */
char *hola_command_first_token(const char *cmdline);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_COMMAND_RUNNER_H */
