/*
 * message.h — Conversation message types.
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
 * message.h — Conversation message types.
 *
 * Mirrors the Python message dicts used by run_agent.py.
 * Intrusive doubly-linked list for O(1) splice/reassembly during
 * context compression.
 */

#ifndef HOLA_MESSAGE_H
#define HOLA_MESSAGE_H

#include <stddef.h>
#include <stdbool.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Roles                                                              */
/* ------------------------------------------------------------------ */

typedef enum {
    HOLA_ROLE_SYSTEM = 0,
    HOLA_ROLE_USER,
    HOLA_ROLE_ASSISTANT,
    HOLA_ROLE_TOOL,
} hola_role_t;

const char *hola_role_str(hola_role_t role);
hola_role_t hola_role_from_str(const char *s);

/* ------------------------------------------------------------------ */
/* Tool call (issued by model)                                        */
/* ------------------------------------------------------------------ */

typedef struct hola_tool_call {
    char *id;
    char *name;
    cJSON *arguments;            /* parsed JSON object; owned */
    struct hola_tool_call *next;
} hola_tool_call_t;

hola_tool_call_t *hola_tool_call_new(const char *id,
                                         const char *name,
                                         const cJSON *arguments);
void hola_tool_call_free(hola_tool_call_t *tc);

/* ------------------------------------------------------------------ */
/* Message                                                            */
/* ------------------------------------------------------------------ */

/* An image attached to a message. Sent to vision-capable models on user
 * messages only; never persisted (see hola_message_text_for_store). */
typedef struct {
    char *mime;                  /* image/png|jpeg|gif|webp; owned */
    char *data_b64;              /* base64 payload, no data: prefix; owned */
} hola_image_t;

#define HOLA_MESSAGE_MAX_IMAGES 8
#define HOLA_IMAGE_MAX_B64_BYTES (8u * 1024u * 1024u)

/* Largest image file read_file / localImage will load (6 MiB of raw bytes,
 * matching the provider-side base64 ceiling with headroom). */
#define HOLA_IMAGE_MAX_FILE_BYTES (6L * 1024L * 1024L)

/* Recognizes the four image formats the providers accept, by magic bytes.
 * Returns a static "image/..." string, or NULL when not a known image. */
const char *hola_image_mime_from_magic(const unsigned char *b, size_t n);

/* Load an image file: regular file, non-empty, at most
 * HOLA_IMAGE_MAX_FILE_BYTES, with a recognized magic. On success stores a
 * malloc'd lowercase mime and bare-base64 payload in mime_out and b64_out
 * (caller frees both) and returns 0. On failure returns non-zero with err
 * set (when err/err_len are given). */
int hola_image_load_file(const char *path, char **mime_out, char **b64_out,
                         char *err, size_t err_len);

typedef struct hola_message {
    hola_role_t role;
    char *content;               /* UTF-8 text; owned; may be NULL */
    hola_image_t *images;        /* attached images; owned; NULL when none */
    size_t image_count;
    char *tool_call_id;          /* for role==TOOL */
    char *name;                  /* for role==TOOL (tool name) */
    hola_tool_call_t *tool_calls; /* for role==ASSISTANT (linked list) */
    char *reasoning;             /* reasoning/thinking text; owned */
    char *finish_reason;         /* e.g. "stop", "tool_calls", "length" */
    unsigned token_count;        /* estimated or actual */
    /* Rebuilt every turn (e.g. the per-request state frame): never a prompt-cache
     * breakpoint, since a prefix ending on it can never be reused. */
    bool volatile_tail;
    /* Control nudge injected by the agent loop (role stays user on the wire).
     * Lives only in the current run: never persisted to the session store and
     * never read as a real user instruction when frames are built. */
    bool control;

    /* intrusive doubly-linked list */
    struct hola_message *prev;
    struct hola_message *next;
} hola_message_t;

/* Attach an image. mime must be image/png, image/jpeg, image/gif or
 * image/webp (case-insensitive); base64_data is the bare base64 payload
 * (no "data:" prefix), non-empty, at most HOLA_IMAGE_MAX_B64_BYTES, and
 * the message holds at most HOLA_MESSAGE_MAX_IMAGES. Returns 0 on success,
 * non-zero when refused (nothing is attached). */
int hola_message_add_image(hola_message_t *msg, const char *mime,
                           const char *base64_data);

/* "data:<mime>;base64,<data>" for an image. Caller frees. NULL on error. */
char *hola_image_data_url(const hola_image_t *img);

/* Text a persisted or spilled copy of the message keeps: its content plus
 * an "[N image(s) attached]" marker. Base64 is never included. Returns NULL
 * when the message has no images (use msg->content as before); the caller
 * frees a non-NULL result. */
char *hola_message_text_for_store(const hola_message_t *msg);

hola_message_t *hola_message_new(hola_role_t role, const char *content);
hola_message_t *hola_message_tool_result(const char *tool_call_id,
                                             const char *name,
                                             const char *content);
/* True for a tool-result message recorded as a failed call (finish_reason
 * "error"). Providers that support it flag the result as an error. */
bool hola_message_tool_failed(const hola_message_t *msg);

void hola_message_free(hola_message_t *msg);

/* Free an entire chain */
void hola_message_chain_free(hola_message_t *head);

/* Count messages in chain */
size_t hola_message_chain_len(const hola_message_t *head);

/* Duplicate a single message (deep copy) */
hola_message_t *hola_message_dup(const hola_message_t *msg);

/* Duplicate an entire chain */
hola_message_t *hola_message_chain_dup(const hola_message_t *head);

/* Splice: detach [start, end] inclusive from chain, return detached head */
hola_message_t *hola_message_chain_splice(hola_message_t *start,
                                               hola_message_t *end);

/* Append src chain to tail of dst chain. Returns new tail or NULL if empty. */
hola_message_t *hola_message_chain_append(hola_message_t *dst_tail,
                                               hola_message_t *src_head);

/* Find the tail of a chain */
hola_message_t *hola_message_chain_tail(hola_message_t *head);

/* ------------------------------------------------------------------ */
/* Response (from provider)                                           */
/* ------------------------------------------------------------------ */

typedef struct hola_response {
    char *content;
    hola_tool_call_t *tools;
    char *finish_reason;
    char *reasoning;             /* model reasoning text */
    unsigned prompt_tokens;
    unsigned completion_tokens;
    unsigned cached_prompt_tokens;
    bool cache_reported;         /* the provider sent cached-token fields (even if 0) */
} hola_response_t;

hola_response_t *hola_response_new(void);
void hola_response_free(hola_response_t *resp);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_MESSAGE_H */
