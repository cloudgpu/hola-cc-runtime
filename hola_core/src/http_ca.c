/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * See include/hola/http_ca.h for rationale.
 */
#include "hola/http_ca.h"

#ifndef HOLA_HTTP_WINHTTP
#include <stdio.h>
#include <stdlib.h>

static int file_exists(const char *path) {
    if (!path || !*path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}
#endif

void hola_curl_apply_ca_bundle(CURL *curl) {
    if (!curl) return;

#ifdef HOLA_HTTP_WINHTTP
    /* WinHTTP uses Schannel + the Windows certificate stores by default. */
    (void)curl;
#else
    const char *candidates[] = {
        getenv("HOLA_CA_BUNDLE"),
        getenv("SSL_CERT_FILE"),
        getenv("CURL_CA_BUNDLE"),
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (candidates[i] && file_exists(candidates[i])) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, candidates[i]);
            return;
        }
    }

    /* No override found: leave libcurl's compiled-in default in place. */
#endif
}
