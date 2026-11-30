/*
 * env.h — Environment-variable flag and number grammar shared by core and plugins.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_ENV_H
#define HOLA_ENV_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boolean flag. true for 1, true, yes, y, on; false for 0, false, no, n,
   off (case-insensitive). Unset, empty or any other value gives fallback. */
bool hola_env_bool(const char *name, bool fallback);

const char *hola_env_get(const char *name);
void hola_env_set_default(const char *name, const char *value);

/* Unsigned integer in base 10. A value that is not a whole number, or is
   outside [lo, hi], gives fallback. The value 0 is always accepted (it is
   the usual "off" switch for budgets), even when lo is above it. */
unsigned hola_env_uint_range(const char *name, unsigned fallback,
                             unsigned lo, unsigned hi);

/* Positive unsigned integer in base 10 for settings where 0 is not a valid
   value (timeouts, limits): 0, a non-number or an out-of-range value gives
   fallback, so HOLA_API_TIMEOUT_SECONDS=0 keeps the default timeout. */
unsigned hola_env_uint_positive(const char *name, unsigned fallback);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_ENV_H */
