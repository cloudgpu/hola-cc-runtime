/*
 * context_store.h — Cold context store for token-efficient agent runs.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 */
#ifndef HOLA_CONTEXT_STORE_H
#define HOLA_CONTEXT_STORE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hola_context_store hola_context_store_t;

/* Store lives at <project_root>/.hola/context-store.jsonl. */
hola_context_store_t *hola_context_store_open(const char *project_root);
void hola_context_store_close(hola_context_store_t *store);

/* Append one durable record. Returns an allocated ctx-* id or NULL. */
char *hola_context_store_add(hola_context_store_t *store,
                             const char *kind,
                             const char *source,
                             const char *scope,
                             const char *content);

/* Search by lexical relevance. scope==NULL searches the whole project store.
 * Returned JSON is allocated and must be freed by the caller. */
char *hola_context_store_search(hola_context_store_t *store,
                                const char *query,
                                const char *scope,
                                unsigned limit,
                                size_t excerpt_bytes);

/* Fetch one exact record by id. Content is bounded to max_bytes (0 = default).
 * Returned JSON is allocated and must be freed by the caller. */
char *hola_context_store_get(hola_context_store_t *store,
                             const char *id,
                             size_t max_bytes);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_CONTEXT_STORE_H */
