/*
 * message.c — Message types and chain operations.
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
 * message.c — Message types and chain operations.
 */

#include "hola/message.h"
#include "hola/base64.h"
#include "hola/json_utils.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

const char *hola_role_str(hola_role_t role) {
    switch (role) {
        case HOLA_ROLE_SYSTEM:    return "system";
        case HOLA_ROLE_USER:      return "user";
        case HOLA_ROLE_ASSISTANT: return "assistant";
        case HOLA_ROLE_TOOL:      return "tool";
    }
    return "user";
}

hola_role_t hola_role_from_str(const char *s) {
    if (!s) return HOLA_ROLE_USER;
    if (strcmp(s, "system") == 0)    return HOLA_ROLE_SYSTEM;
    if (strcmp(s, "assistant") == 0) return HOLA_ROLE_ASSISTANT;
    if (strcmp(s, "tool") == 0)      return HOLA_ROLE_TOOL;
    return HOLA_ROLE_USER;
}

/* ------------------------------------------------------------------ */
/* Tool call                                                          */
/* ------------------------------------------------------------------ */

hola_tool_call_t *hola_tool_call_new(const char *id,
                                         const char *name,
                                         const cJSON *arguments) {
    hola_tool_call_t *tc = calloc(1, sizeof(*tc));
    if (!tc) return NULL;
    tc->id = strdup(id);
    tc->name = strdup(name);
    tc->arguments = arguments ? cJSON_Duplicate(arguments, 1) : cJSON_CreateObject();
    return tc;
}

void hola_tool_call_free(hola_tool_call_t *tc) {
    while (tc) {
        hola_tool_call_t *next = tc->next;
        free(tc->id);
        free(tc->name);
        cJSON_Delete(tc->arguments);
        free(tc);
        tc = next;
    }
}

/* ------------------------------------------------------------------ */
/* Message                                                            */
/* ------------------------------------------------------------------ */

hola_message_t *hola_message_new(hola_role_t role, const char *content) {
    hola_message_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->role = role;
    /* Every text that enters a conversation passes here or through
     * hola_message_tool_result(), so history (and every request built from it,
     * including a session loaded from the database) is well-formed UTF-8. */
    m->content = hola_utf8_valid_dup(content);
    return m;
}

hola_message_t *hola_message_tool_result(const char *tool_call_id,
                                             const char *name,
                                             const char *content) {
    hola_message_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->role = HOLA_ROLE_TOOL;
    m->tool_call_id = tool_call_id ? strdup(tool_call_id) : NULL;
    m->name = name ? strdup(name) : NULL;
    m->content = hola_utf8_valid_dup(content);
    return m;
}

bool hola_message_tool_failed(const hola_message_t *m) {
    return m && m->role == HOLA_ROLE_TOOL && m->finish_reason &&
           strcmp(m->finish_reason, "error") == 0;
}

static bool image_mime_ok(const char *mime) {
    static const char *const allowed[] =
        { "image/png", "image/jpeg", "image/gif", "image/webp", NULL };
    if (!mime) return false;
    for (int i = 0; allowed[i]; i++) {
        const char *a = allowed[i];
        const char *b = mime;
        while (*a && *b && tolower((unsigned char)*b) == *a) { a++; b++; }
        if (!*a && !*b) return true;
    }
    return false;
}

static bool base64_payload_ok(const char *s) {
    if (!*s) return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '+' || c == '/' || c == '=')) return false;
    }
    return true;
}

int hola_message_add_image(hola_message_t *m, const char *mime,
                           const char *base64_data) {
    if (!m || !image_mime_ok(mime) || !base64_data) return -1;
    size_t len = strlen(base64_data);
    if (len == 0 || len > HOLA_IMAGE_MAX_B64_BYTES) return -1;
    if (m->image_count >= HOLA_MESSAGE_MAX_IMAGES) return -1;
    if (!base64_payload_ok(base64_data)) return -1;

    /* Store the canonical lower-case MIME type. */
    char *canon = strdup(mime);
    if (!canon) return -1;
    for (char *p = canon; *p; p++) *p = (char)tolower((unsigned char)*p);
    char *data = strdup(base64_data);
    hola_image_t *grown = realloc(m->images, (m->image_count + 1) * sizeof(*grown));
    if (!data || !grown) {
        free(canon);
        free(data);
        if (grown) m->images = grown;
        return -1;
    }
    m->images = grown;
    m->images[m->image_count].mime = canon;
    m->images[m->image_count].data_b64 = data;
    m->image_count++;
    return 0;
}

char *hola_image_data_url(const hola_image_t *img) {
    if (!img || !img->mime || !img->data_b64) return NULL;
    size_t n = strlen(img->mime) + strlen(img->data_b64) + sizeof("data:;base64,");
    char *out = malloc(n);
    if (!out) return NULL;
    snprintf(out, n, "data:%s;base64,%s", img->mime, img->data_b64);
    return out;
}

const char *hola_image_mime_from_magic(const unsigned char *b, size_t n) {
    if (!b) return NULL;
    if (n >= 8 && memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0) return "image/png";
    if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "image/jpeg";
    if (n >= 6 && (memcmp(b, "GIF87a", 6) == 0 || memcmp(b, "GIF89a", 6) == 0)) return "image/gif";
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) return "image/webp";
    return NULL;
}

int hola_image_load_file(const char *path, char **mime_out, char **b64_out,
                         char *err, size_t err_len) {
    if (mime_out) *mime_out = NULL;
    if (b64_out) *b64_out = NULL;
    if (!path || !*path) {
        if (err && err_len) snprintf(err, err_len, "%s", "image path is empty");
        return -1;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err && err_len) snprintf(err, err_len, "%s", "image is not a readable regular file");
        return -1;
    }
    if (st.st_size <= 0 || st.st_size > HOLA_IMAGE_MAX_FILE_BYTES) {
        if (err && err_len) snprintf(err, err_len, "%s", "image must be a non-empty file of at most 6 MiB");
        return -1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (err && err_len) snprintf(err, err_len, "%s", "image cannot be opened");
        return -1;
    }
    unsigned char *buf = malloc((size_t)st.st_size);
    size_t got = buf ? fread(buf, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    if (!buf || got != (size_t)st.st_size) {
        free(buf);
        if (err && err_len) snprintf(err, err_len, "%s", "image cannot be read");
        return -1;
    }
    const char *mime = hola_image_mime_from_magic(buf, got);
    if (!mime) {
        free(buf);
        if (err && err_len) snprintf(err, err_len, "%s", "image is not a png, jpeg, gif or webp image");
        return -1;
    }
    char *b64 = hola_base64_encode(buf, got);
    free(buf);
    if (!b64) {
        if (err && err_len) snprintf(err, err_len, "%s", "out of memory");
        return -1;
    }
    char *mimed = strdup(mime);
    if (!mimed) {
        free(b64);
        if (err && err_len) snprintf(err, err_len, "%s", "out of memory");
        return -1;
    }
    if (mime_out) *mime_out = mimed;
    else free(mimed);
    if (b64_out) *b64_out = b64;
    else free(b64);
    return 0;
}

char *hola_message_text_for_store(const hola_message_t *m) {
    if (!m || m->image_count == 0) return NULL;
    const char *content = m->content ? m->content : "";
    char marker[64];
    snprintf(marker, sizeof(marker), "[%zu image%s attached]",
             m->image_count, m->image_count == 1 ? "" : "s");
    size_t n = strlen(content) + strlen(marker) + 2;
    char *out = malloc(n);
    if (!out) return NULL;
    if (*content) snprintf(out, n, "%s\n%s", content, marker);
    else snprintf(out, n, "%s", marker);
    return out;
}

void hola_message_free(hola_message_t *m) {
    if (!m) return;
    for (size_t i = 0; i < m->image_count; i++) {
        free(m->images[i].mime);
        free(m->images[i].data_b64);
    }
    free(m->images);
    free(m->content);
    free(m->tool_call_id);
    free(m->name);
    free(m->reasoning);
    free(m->finish_reason);
    hola_tool_call_free(m->tool_calls);
    free(m);
}

void hola_message_chain_free(hola_message_t *head) {
    while (head) {
        hola_message_t *next = head->next;
        hola_message_free(head);
        head = next;
    }
}

size_t hola_message_chain_len(const hola_message_t *head) {
    size_t n = 0;
    for (; head; head = head->next) n++;
    return n;
}

hola_message_t *hola_message_dup(const hola_message_t *msg) {
    if (!msg) return NULL;
    hola_message_t *m = calloc(1, sizeof(*m));
    m->role = msg->role;
    m->content = msg->content ? strdup(msg->content) : NULL;
    m->tool_call_id = msg->tool_call_id ? strdup(msg->tool_call_id) : NULL;
    m->name = msg->name ? strdup(msg->name) : NULL;
    m->reasoning = msg->reasoning ? strdup(msg->reasoning) : NULL;
    m->finish_reason = msg->finish_reason ? strdup(msg->finish_reason) : NULL;
    m->token_count = msg->token_count;
    m->volatile_tail = msg->volatile_tail;
    m->control = msg->control;
    for (size_t i = 0; i < msg->image_count; i++) {
        if (hola_message_add_image(m, msg->images[i].mime, msg->images[i].data_b64) != 0) {
            hola_message_free(m);
            return NULL;
        }
    }
    /* Deep copy tool calls */
    hola_tool_call_t *tail = NULL;
    for (hola_tool_call_t *tc = msg->tool_calls; tc; tc = tc->next) {
        hola_tool_call_t *cpy = hola_tool_call_new(tc->id, tc->name, tc->arguments);
        if (!m->tool_calls) m->tool_calls = cpy;
        if (tail) tail->next = cpy;
        tail = cpy;
    }
    return m;
}

hola_message_t *hola_message_chain_dup(const hola_message_t *head) {
    hola_message_t *new_head = NULL, *tail = NULL;
    for (const hola_message_t *m = head; m; m = m->next) {
        hola_message_t *cpy = hola_message_dup(m);
        if (!new_head) new_head = cpy;
        if (tail) { tail->next = cpy; cpy->prev = tail; }
        tail = cpy;
    }
    return new_head;
}

hola_message_t *hola_message_chain_splice(hola_message_t *start,
                                               hola_message_t *end) {
    if (!start || !end) return NULL;
    if (start->prev) start->prev->next = end->next;
    if (end->next) end->next->prev = start->prev;
    start->prev = NULL;
    end->next = NULL;
    return start;
}

hola_message_t *hola_message_chain_append(hola_message_t *dst_tail,
                                               hola_message_t *src_head) {
    if (!dst_tail) return src_head;
    if (!src_head) return dst_tail;
    dst_tail->next = src_head;
    src_head->prev = dst_tail;
    return hola_message_chain_tail(src_head);
}

hola_message_t *hola_message_chain_tail(hola_message_t *head) {
    if (!head) return NULL;
    while (head->next) head = head->next;
    return head;
}

/* ------------------------------------------------------------------ */
/* Response                                                           */
/* ------------------------------------------------------------------ */

hola_response_t *hola_response_new(void) {
    return calloc(1, sizeof(hola_response_t));
}

void hola_response_free(hola_response_t *resp) {
    if (!resp) return;
    free(resp->content);
    free(resp->finish_reason);
    free(resp->reasoning);
    hola_tool_call_free(resp->tools);
    free(resp);
}
