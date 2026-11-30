/*
 * command_safety.h — Command risk classification and secret redaction.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_COMMAND_SAFETY_H
#define HOLA_COMMAND_SAFETY_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum hola_command_risk {
    HOLA_RISK_SAFE = 0,
    HOLA_RISK_LOW,
    HOLA_RISK_MEDIUM,
    HOLA_RISK_HIGH,
    HOLA_RISK_DANGEROUS
} hola_command_risk_t;

/* Classify a shell command. Returns the highest risk level detected. */
hola_command_risk_t hola_command_classify(const char *command);

/* Human-readable risk label. */
const char *hola_command_risk_name(hola_command_risk_t risk);

/* Whether this risk level requires explicit approval under normal policy. */
bool hola_command_risk_needs_approval(hola_command_risk_t risk);

/* Redact likely secrets/tokens from a command string. Returns newly allocated string. */
char *hola_command_redact_secrets(const char *command);

/* Shell-quote a single argument for /bin/sh -c. Caller frees. */
char *hola_shell_quote(const char *arg);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_COMMAND_SAFETY_H */
