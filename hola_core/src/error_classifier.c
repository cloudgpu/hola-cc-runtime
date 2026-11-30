/*
 * error_classifier.c — Error classification and recovery.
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
 * error_classifier.c — Error classification and recovery.
 */

#include "hola/error_classifier.h"
#include <string.h>
#include <stdlib.h>

const char *hola_error_category_name(hola_error_category_t cat) {
    switch (cat) {
        case HOLA_ERR_OK:                return "ok";
        case HOLA_ERR_RATE_LIMIT:        return "rate_limit";
        case HOLA_ERR_BILLING:           return "billing";
        case HOLA_ERR_OVERLOADED:        return "overloaded";
        case HOLA_ERR_CONTEXT_OVERFLOW:  return "context_overflow";
        case HOLA_ERR_PAYLOAD_TOO_LARGE: return "payload_too_large";
        case HOLA_ERR_AUTH:              return "auth";
        case HOLA_ERR_UNAUTHORIZED_MODEL:return "unauthorized_model";
        case HOLA_ERR_IMAGE_TOO_LARGE:   return "image_too_large";
        case HOLA_ERR_IMAGES_UNSUPPORTED:return "images_unsupported";
        case HOLA_ERR_THINKING_SIGNATURE:return "thinking_signature";
        case HOLA_ERR_GRAMMAR_PATTERN:   return "grammar_pattern";
        case HOLA_ERR_NETWORK:           return "network";
        case HOLA_ERR_TIMEOUT:           return "timeout";
        case HOLA_ERR_UNKNOWN:           return "unknown";
    }
    return "unknown";
}

hola_error_category_t hola_classify_error(long http_status,
                                               const char *body,
                                               const char *provider) {
    (void)provider;
    if (!body) body = "";

    if (http_status == 429) {
        if (strstr(body, "billing") || strstr(body, "payment") || strstr(body, "exceeded your quota"))
            return HOLA_ERR_BILLING;
        if (strstr(body, "context") || strstr(body, "1m-2025") || strstr(body, "long-context"))
            return HOLA_ERR_CONTEXT_OVERFLOW;
        return HOLA_ERR_RATE_LIMIT;
    }
    if (http_status == 401 || http_status == 403) {
        if (strstr(body, "model") || strstr(body, "not available") || strstr(body, "unauthorized_model"))
            return HOLA_ERR_UNAUTHORIZED_MODEL;
        return HOLA_ERR_AUTH;
    }
    /* 402 Payment Required (out of credits on a metered gateway): retrying cannot help, so it is a billing stop. */
    if (http_status == 402) return HOLA_ERR_BILLING;
    if (http_status == 413) return HOLA_ERR_PAYLOAD_TOO_LARGE;
    if (http_status == 500 || http_status == 502 || http_status == 503 || http_status == 504)
        return HOLA_ERR_OVERLOADED;
    if (http_status == 0) return HOLA_ERR_NETWORK;

    if (strstr(body, "context length") || strstr(body, "maximum context") ||
        strstr(body, "too many tokens") || strstr(body, "ContextWindowExceeded") ||
        strstr(body, "context window") || strstr(body, "context_length_exceeded"))
        return HOLA_ERR_CONTEXT_OVERFLOW;
    if (strstr(body, "thinking") && strstr(body, "signature"))
        return HOLA_ERR_THINKING_SIGNATURE;
    if (strstr(body, "grammar") || strstr(body, "GBNF") || strstr(body, "pattern"))
        return HOLA_ERR_GRAMMAR_PATTERN;
    if (strstr(body, "image") && (strstr(body, "too large") || strstr(body, "size")))
        return HOLA_ERR_IMAGE_TOO_LARGE;
    /* The image itself was rejected (dimensions, format, undecodable): a different fix from "this model takes no images". */
    if ((http_status == 400 || http_status == 422) && strstr(body, "image") &&
        (strstr(body, "length and width") || strstr(body, "pixel") || strstr(body, "dimension") ||
         strstr(body, "resolution") || strstr(body, "too small") || strstr(body, "invalid_image") ||
         strstr(body, "image was rejected") || strstr(body, "decode")))
        return HOLA_ERR_IMAGE_TOO_LARGE;
    if ((http_status == 400 || http_status == 422) &&
        (strstr(body, "image") || strstr(body, "vision") ||
         strstr(body, "multimodal") || strstr(body, "content type")))
        return HOLA_ERR_IMAGES_UNSUPPORTED;
    if (strstr(body, "timeout") || strstr(body, "timed out"))
        return HOLA_ERR_TIMEOUT;

    return HOLA_ERR_UNKNOWN;
}

hola_recovery_action_t hola_recommend_recovery(hola_error_category_t cat) {
    switch (cat) {
        case HOLA_ERR_RATE_LIMIT:        return HOLA_RECOVER_FALLBACK;
        case HOLA_ERR_BILLING:           return HOLA_RECOVER_ABORT;
        case HOLA_ERR_OVERLOADED:        return HOLA_RECOVER_RETRY;
        case HOLA_ERR_CONTEXT_OVERFLOW:  return HOLA_RECOVER_COMPRESS;
        case HOLA_ERR_PAYLOAD_TOO_LARGE: return HOLA_RECOVER_COMPRESS;
        case HOLA_ERR_AUTH:              return HOLA_RECOVER_REFRESH_AUTH;
        case HOLA_ERR_UNAUTHORIZED_MODEL:return HOLA_RECOVER_FALLBACK;
        case HOLA_ERR_IMAGE_TOO_LARGE:   return HOLA_RECOVER_SHRINK_IMAGES;
        case HOLA_ERR_IMAGES_UNSUPPORTED:return HOLA_RECOVER_ABORT;
        case HOLA_ERR_THINKING_SIGNATURE:return HOLA_RECOVER_STRIP_REASONING;
        case HOLA_ERR_GRAMMAR_PATTERN:   return HOLA_RECOVER_STRIP_SCHEMA_PATTERN;
        case HOLA_ERR_NETWORK:           return HOLA_RECOVER_RETRY;
        case HOLA_ERR_TIMEOUT:           return HOLA_RECOVER_RETRY;
        default:                           return HOLA_RECOVER_RETRY;
    }
}
