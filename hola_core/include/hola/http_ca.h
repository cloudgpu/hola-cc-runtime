/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * CA configuration for the portable HTTP transport.
 *
 * Unix-like builds use libcurl and may need an explicit CA bundle override.
 * Windows builds use WinHTTP/Schannel and therefore trust the native Windows
 * certificate stores; no external cacert.pem is required or consulted here.
 */
#ifndef HOLA_HTTP_CA_H
#define HOLA_HTTP_CA_H

#include "hola/http_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Applies a configured CA bundle to libcurl builds.
 *
 * Resolution order on non-Windows platforms:
 *   1. HOLA_CA_BUNDLE
 *   2. SSL_CERT_FILE
 *   3. CURL_CA_BUNDLE
 *
 * On Windows this is intentionally a no-op because WinHTTP delegates TLS
 * validation to Schannel and the OS trust stores.
 */
void hola_curl_apply_ca_bundle(CURL *curl);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HTTP_CA_H */
