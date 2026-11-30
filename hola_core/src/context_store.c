/* context_store.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/*
 * context_store.c — Durable cold context with bounded lexical retrieval.
 *
 * The store intentionally starts simple: structured JSONL + deterministic
 * lexical ranking. Embeddings can be added later without changing the tool
 * contract or putting a vector database on the hot path.
 */
#include "hola/context_store.h"
#include "cJSON.h"
#include <pthread.h>
#include <stdbool.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct hola_context_store {
    char *path;
    unsigned long next_seq;
    pthread_mutex_t lock;
};

static unsigned long scan_next_seq(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    unsigned long max_seq = 0;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        cJSON *row = cJSON_Parse(line);
        if (!row) continue;
        cJSON *seq = cJSON_GetObjectItemCaseSensitive(row, "seq");
        if (cJSON_IsNumber(seq) && seq->valuedouble > (double)max_seq)
            max_seq = (unsigned long)seq->valuedouble;
        cJSON_Delete(row);
    }
    free(line);
    fclose(f);
    return max_seq + 1;
}

hola_context_store_t *hola_context_store_open(const char *project_root) {
    if (!project_root || !*project_root) return NULL;
    char dir[PATH_MAX], path[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/.hola", project_root);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return NULL;
    snprintf(path, sizeof(path), "%s/.hola/context-store.jsonl", project_root);

    hola_context_store_t *store = calloc(1, sizeof(*store));
    if (!store) return NULL;
    store->path = strdup(path);
    if (!store->path) { free(store); return NULL; }
    pthread_mutex_init(&store->lock, NULL);
    store->next_seq = scan_next_seq(path);
    return store;
}

void hola_context_store_close(hola_context_store_t *store) {
    if (!store) return;
    pthread_mutex_destroy(&store->lock);
    free(store->path);
    free(store);
}

char *hola_context_store_add(hola_context_store_t *store,
                             const char *kind,
                             const char *source,
                             const char *scope,
                             const char *content) {
    if (!store || !content || !*content) return NULL;
    pthread_mutex_lock(&store->lock);
    unsigned long seq = store->next_seq++;
    char id[48];
    snprintf(id, sizeof(id), "ctx-%08lu", seq);

    cJSON *row = cJSON_CreateObject();
    cJSON_AddStringToObject(row, "id", id);
    cJSON_AddNumberToObject(row, "seq", (double)seq);
    cJSON_AddStringToObject(row, "kind", kind && *kind ? kind : "context");
    cJSON_AddStringToObject(row, "source", source && *source ? source : "conversation");
    cJSON_AddStringToObject(row, "scope", scope && *scope ? scope : "");
    cJSON_AddStringToObject(row, "content", content);
    char *json = cJSON_PrintUnformatted(row);
    cJSON_Delete(row);

    bool ok = false;
    if (json) {
        FILE *f = fopen(store->path, "ab");
        if (f) {
            ok = fputs(json, f) >= 0 && fputc('\n', f) != EOF;
            fclose(f);
        }
        free(json);
    }
    pthread_mutex_unlock(&store->lock);
    return ok ? strdup(id) : NULL;
}

typedef struct context_hit {
    char *id;
    char *kind;
    char *source;
    char *content;
    int score;
    unsigned long seq;
} context_hit_t;

static void hit_clear(context_hit_t *h) {
    if (!h) return;
    free(h->id); free(h->kind); free(h->source); free(h->content);
    memset(h, 0, sizeof(*h));
}

static int lexical_score(const char *query, const char *source, const char *content) {
    if (!query || !*query) return 0;
    int score = 0;
    if (source && strcasestr(source, query)) score += 80;
    if (content && strcasestr(content, query)) score += 50;

    char *copy = strdup(query);
    if (!copy) return score;
    for (char *p = copy; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') *p = ' ';
    }
    char *save = NULL;
    for (char *tok = strtok_r(copy, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
        if (strlen(tok) < 2) continue;
        if (source && strcasestr(source, tok)) score += 16;
        if (content && strcasestr(content, tok)) score += 7;
    }
    free(copy);
    return score;
}

static bool hit_better(const context_hit_t *a, const context_hit_t *b) {
    if (a->score != b->score) return a->score > b->score;
    return a->seq > b->seq;
}

static int compare_hits(const void *ap, const void *bp) {
    const context_hit_t *a = ap, *b = bp;
    if (a->score != b->score) return b->score - a->score;
    if (a->seq < b->seq) return 1;
    if (a->seq > b->seq) return -1;
    return 0;
}

static char *make_excerpt(const char *content, size_t max_bytes) {
    if (!content) return strdup("");
    if (max_bytes < 128) max_bytes = 128;
    size_t len = strlen(content);
    if (len <= max_bytes) return strdup(content);
    const char *marker = "\n[... omitted ...]\n";
    size_t ml = strlen(marker);
    size_t room = max_bytes > ml ? max_bytes - ml : max_bytes;
    size_t head = room * 2 / 3;
    size_t tail = room - head;
    char *out = malloc(head + tail + ml + 1);
    if (!out) return NULL;
    memcpy(out, content, head);
    memcpy(out + head, marker, ml);
    memcpy(out + head + ml, content + len - tail, tail);
    out[head + ml + tail] = '\0';
    return out;
}

/* Search previews should show the matching passage. A head/tail preview of a
 * large file page often hid the only matching line, making a hit unusable. */
static char *make_search_excerpt(const char *content, const char *query,
                                 size_t max_bytes) {
    if (!content || !query) return make_excerpt(content, max_bytes);
    const char *match = strcasestr(content, query);
    if (!match) {
        char *copy = strdup(query);
        if (copy) {
            size_t best_len = 0;
            for (char *p = copy; *p; p++)
                if (!isalnum((unsigned char)*p)) *p = ' ';
            char *save = NULL;
            for (char *tok = strtok_r(copy, " ", &save); tok;
                 tok = strtok_r(NULL, " ", &save)) {
                size_t len = strlen(tok);
                const char *found = len >= 3 ? strcasestr(content, tok) : NULL;
                if (found && len > best_len) { match = found; best_len = len; }
            }
            free(copy);
        }
    }
    if (!match) return make_excerpt(content, max_bytes);
    size_t len = strlen(content);
    if (len <= max_bytes) return strdup(content);
    size_t pos = (size_t)(match - content);
    size_t start = pos > max_bytes / 3 ? pos - max_bytes / 3 : 0;
    if (start + max_bytes > len) start = len - max_bytes;
    size_t end = start + max_bytes;
    const char *marker = "[... omitted ...]\n";
    size_t prefix = start ? strlen(marker) : 0;
    size_t suffix = end < len ? strlen(marker) : 0;
    size_t room = max_bytes - prefix - suffix;
    if (start + room > len) start = len - room;
    char *out = malloc(max_bytes + 1);
    if (!out) return NULL;
    size_t off = 0;
    if (prefix) { memcpy(out, marker, prefix); off += prefix; }
    memcpy(out + off, content + start, room); off += room;
    if (suffix) { memcpy(out + off, marker, suffix); off += suffix; }
    out[off] = '\0';
    return out;
}

char *hola_context_store_search(hola_context_store_t *store,
                                const char *query,
                                const char *scope,
                                unsigned limit,
                                size_t excerpt_bytes) {
    if (!store || !query || !*query)
        return strdup("{\"results\":[],\"count\":0,\"error\":\"query is required\"}");
    if (limit == 0) limit = 6;
    if (limit > 12) limit = 12;
    if (excerpt_bytes == 0) excerpt_bytes = 480;
    if (excerpt_bytes > 2048) excerpt_bytes = 2048;

    enum { MAX_HITS = 32 };
    context_hit_t hits[MAX_HITS] = {{0}};
    size_t hit_count = 0;

    pthread_mutex_lock(&store->lock);
    FILE *f = fopen(store->path, "rb");
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, f) >= 0) {
            cJSON *row = cJSON_Parse(line);
            if (!row) continue;
            cJSON *id = cJSON_GetObjectItemCaseSensitive(row, "id");
            cJSON *kind = cJSON_GetObjectItemCaseSensitive(row, "kind");
            cJSON *source = cJSON_GetObjectItemCaseSensitive(row, "source");
            cJSON *row_scope = cJSON_GetObjectItemCaseSensitive(row, "scope");
            cJSON *content = cJSON_GetObjectItemCaseSensitive(row, "content");
            cJSON *seqj = cJSON_GetObjectItemCaseSensitive(row, "seq");
            if (!cJSON_IsString(id) || !cJSON_IsString(content)) { cJSON_Delete(row); continue; }
            if (scope && *scope && (!cJSON_IsString(row_scope) || strcmp(row_scope->valuestring, scope) != 0)) {
                cJSON_Delete(row); continue;
            }
            const char *src = cJSON_IsString(source) ? source->valuestring : "";
            const char *kind_str = cJSON_IsString(kind) ? kind->valuestring : "";
            /* Score assistant records on their visible text only. The private
             * "[reasoning]" block restates whatever the query mentions, so it
             * would outrank the actual tool output that holds the evidence. */
            const char *scored = content->valuestring;
            char *visible = NULL;
            if (!strcmp(kind_str, "assistant")) {
                const char *m = strstr(scored, "[reasoning]");
                if (m) {
                    visible = strndup(scored, (size_t)(m - scored));
                    if (visible) scored = visible;
                }
            }
            int score = lexical_score(query, src, scored);
            free(visible);
            if (score <= 0) { cJSON_Delete(row); continue; }
            /* Real tool output is the evidence context_search exists to recover. */
            if (!strcmp(kind_str, "tool_result")) score += 12;
            context_hit_t candidate = {
                .id = strdup(id->valuestring),
                .kind = strdup(cJSON_IsString(kind) ? kind->valuestring : "context"),
                .source = strdup(src),
                .content = strdup(content->valuestring),
                .score = score,
                .seq = cJSON_IsNumber(seqj) ? (unsigned long)seqj->valuedouble : 0
            };
            if (hit_count < MAX_HITS) {
                hits[hit_count++] = candidate;
            } else {
                size_t worst = 0;
                for (size_t i = 1; i < hit_count; i++)
                    if (hit_better(&hits[worst], &hits[i])) worst = i;
                if (hit_better(&candidate, &hits[worst])) {
                    hit_clear(&hits[worst]);
                    hits[worst] = candidate;
                } else {
                    hit_clear(&candidate);
                }
            }
            cJSON_Delete(row);
        }
        free(line);
        fclose(f);
    }
    pthread_mutex_unlock(&store->lock);

    qsort(hits, hit_count, sizeof(*hits), compare_hits);
    cJSON *out = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(out, "results");
    unsigned emitted = 0;
    for (size_t i = 0; i < hit_count && emitted < limit; i++) {
        cJSON *r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "id", hits[i].id ? hits[i].id : "");
        cJSON_AddStringToObject(r, "kind", hits[i].kind ? hits[i].kind : "context");
        cJSON_AddStringToObject(r, "source", hits[i].source ? hits[i].source : "");
        cJSON_AddNumberToObject(r, "score", hits[i].score);
        char *excerpt = make_search_excerpt(hits[i].content, query, excerpt_bytes);
        cJSON_AddStringToObject(r, "excerpt", excerpt ? excerpt : "");
        free(excerpt);
        cJSON_AddItemToArray(arr, r);
        emitted++;
    }
    cJSON_AddNumberToObject(out, "count", emitted);
    cJSON_AddStringToObject(out, "note",
        "Use context_get with a returned id only when the exact archived evidence is needed.");
    char *json = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    for (size_t i = 0; i < hit_count; i++) hit_clear(&hits[i]);
    return json ? json : strdup("{\"results\":[],\"count\":0}");
}

char *hola_context_store_get(hola_context_store_t *store,
                             const char *id,
                             size_t max_bytes) {
    if (!store || !id || !*id) return strdup("{\"error\":\"id is required\"}");
    if (max_bytes == 0) max_bytes = 8192;
    if (max_bytes < 512) max_bytes = 512;
    if (max_bytes > 32768) max_bytes = 32768;

    cJSON *found = NULL;
    pthread_mutex_lock(&store->lock);
    FILE *f = fopen(store->path, "rb");
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, f) >= 0) {
            cJSON *row = cJSON_Parse(line);
            if (!row) continue;
            cJSON *rid = cJSON_GetObjectItemCaseSensitive(row, "id");
            if (cJSON_IsString(rid) && strcmp(rid->valuestring, id) == 0) {
                found = row;
                break;
            }
            cJSON_Delete(row);
        }
        free(line);
        fclose(f);
    }
    pthread_mutex_unlock(&store->lock);

    if (!found) return strdup("{\"error\":\"context record not found\"}");
    cJSON *content = cJSON_GetObjectItemCaseSensitive(found, "content");
    if (cJSON_IsString(content) && strlen(content->valuestring) > max_bytes) {
        char *bounded = make_excerpt(content->valuestring, max_bytes);
        if (bounded) cJSON_ReplaceItemInObject(found, "content", cJSON_CreateString(bounded));
        free(bounded);
        cJSON_AddBoolToObject(found, "truncated", 1);
    }
    char *json = cJSON_PrintUnformatted(found);
    cJSON_Delete(found);
    return json ? json : strdup("{\"error\":\"context serialization failed\"}");
}
