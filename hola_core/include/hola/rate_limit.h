/*
 * rate_limit.h — requests-per-minute pacing shared by every process that uses
 * the same provider key.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_RATE_LIMIT_H
#define HOLA_RATE_LIMIT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Takes a request slot for `key` if fewer than `per_minute` requests went out
 * in the last 60 seconds, and returns 0. Otherwise takes nothing and returns
 * the milliseconds until a slot frees up. The window is a file under
 * <hola home>/rate/, locked while it is read and written, so sessions and
 * delegated workers sharing a key share one budget. per_minute 0 never waits.
 * A file that cannot be opened never blocks a request. */
unsigned hola_rate_limit_take(const char *key, unsigned per_minute);

/* The key for a provider endpoint and credential: a hash of base URL and API
 * key, so profiles that share a key share its limit and the key itself is
 * never written to disk. `out` holds at least 17 bytes. */
void hola_rate_limit_key(const char *base_url, const char *api_key, char *out);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_RATE_LIMIT_H */
