/*
 * error_classifier.h — Error classification and recovery strategies.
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
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/**
 * error_classifier.h — Error classification and recovery strategies.
 *
 * Port of agent/error_classifier.py.
 */

#ifndef HOLA_ERROR_CLASSIFIER_H
#define HOLA_ERROR_CLASSIFIER_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Error categories                                                   */
/* ------------------------------------------------------------------ */

typedef enum {
    HOLA_ERR_OK = 0,
    HOLA_ERR_RATE_LIMIT,
    HOLA_ERR_BILLING,
    HOLA_ERR_OVERLOADED,
    HOLA_ERR_CONTEXT_OVERFLOW,
    HOLA_ERR_PAYLOAD_TOO_LARGE,
    HOLA_ERR_AUTH,
    HOLA_ERR_UNAUTHORIZED_MODEL,
    HOLA_ERR_IMAGE_TOO_LARGE,
    /* The model/endpoint rejected image input. Not retryable: the user must
     * switch to a vision-capable model or drop the images. */
    HOLA_ERR_IMAGES_UNSUPPORTED,
    HOLA_ERR_THINKING_SIGNATURE,
    HOLA_ERR_GRAMMAR_PATTERN,
    HOLA_ERR_NETWORK,
    HOLA_ERR_TIMEOUT,
    HOLA_ERR_UNKNOWN,
} hola_error_category_t;

/* ------------------------------------------------------------------ */
/* Classification                                                     */
/* ------------------------------------------------------------------ */

/**
 * Classify an error from HTTP status + body text + provider name.
 */
hola_error_category_t hola_classify_error(long http_status,
                                               const char *body,
                                               const char *provider);

/**
 * Return a human-readable error name.
 */
const char *hola_error_category_name(hola_error_category_t cat);

/* ------------------------------------------------------------------ */
/* Recovery strategies                                                */
/* ------------------------------------------------------------------ */

typedef enum {
    HOLA_RECOVER_RETRY,
    HOLA_RECOVER_COMPRESS,
    HOLA_RECOVER_FALLBACK,
    HOLA_RECOVER_REFRESH_AUTH,
    HOLA_RECOVER_STRIP_IMAGES,
    HOLA_RECOVER_SHRINK_IMAGES,
    HOLA_RECOVER_STRIP_REASONING,
    HOLA_RECOVER_STRIP_SCHEMA_PATTERN,
    HOLA_RECOVER_SANITIZE_UNICODE,
    HOLA_RECOVER_ABORT,
} hola_recovery_action_t;

/**
 * Given an error category, return the recommended recovery action.
 */
hola_recovery_action_t hola_recommend_recovery(hola_error_category_t cat);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_ERROR_CLASSIFIER_H */
