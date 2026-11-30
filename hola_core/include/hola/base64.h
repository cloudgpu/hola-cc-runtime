/*
 * base64.h — Standard base64 encoding (RFC 4648, padded).
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef HOLA_BASE64_H
#define HOLA_BASE64_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Encodes n bytes. Caller frees. NULL on allocation failure. */
char *hola_base64_encode(const unsigned char *data, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_BASE64_H */
