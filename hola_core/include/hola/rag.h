/* rag.h — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
#ifndef HOLA_RAG_H
#define HOLA_RAG_H

#include <stddef.h>
#include <stdbool.h>
#include "hola/knowledge_graph.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HOLA_RAG_MAGIC "HRAG"
#define HOLA_RAG_FORMAT_VERSION 1u
#define HOLA_RAG_MAX_ID_LEN 256u
#define HOLA_RAG_DEFAULT_LIMIT 10u

typedef enum {
    HOLA_RAG_OK = 0,
    HOLA_RAG_ERR_INVALID = -1,
    HOLA_RAG_ERR_NOT_FOUND = -2,
    HOLA_RAG_ERR_DUPLICATE = -3,
    HOLA_RAG_ERR_OOM = -4,
    HOLA_RAG_ERR_IO = -5,
    HOLA_RAG_ERR_BAD_MAGIC = -6,
    HOLA_RAG_ERR_BAD_VERSION = -7,
    HOLA_RAG_ERR_TRUNCATED = -8,
    HOLA_RAG_ERR_CORRUPT = -9,
    HOLA_RAG_ERR_LIMIT = -10
} hola_rag_status_t;

typedef enum {
    HOLA_RAG_SOURCE_TEXT = 0,
    HOLA_RAG_SOURCE_GRAPH_NODE = 1
} hola_rag_source_t;

typedef struct {
    char *id;
    char *text;
    hola_rag_source_t source;
    unsigned graph_node_id;
    unsigned term_count;
} hola_rag_entry_t;

typedef struct {
    char *id;
    double score;
    hola_rag_entry_t *entry;
} hola_rag_result_t;

typedef struct hola_rag_index hola_rag_index_t;

hola_rag_index_t *hola_rag_index_new(void);
void hola_rag_index_free(hola_rag_index_t *index);

hola_rag_status_t hola_rag_add_text(hola_rag_index_t *index,
                                    const char *id,
                                    const char *text);

hola_rag_status_t hola_rag_add_graph_node(hola_rag_index_t *index,
                                          const char *id,
                                          const hola_knowledge_graph_t *graph,
                                          unsigned node_id);

hola_rag_status_t hola_rag_get(const hola_rag_index_t *index,
                               const char *id,
                               hola_rag_entry_t **out_entry);

hola_rag_status_t hola_rag_list_ids(const hola_rag_index_t *index,
                                    char ***out_ids,
                                    size_t *out_count);

void hola_rag_free_id_list(char **ids, size_t count);

hola_rag_status_t hola_rag_query(const hola_rag_index_t *index,
                                 const char *query,
                                 size_t limit,
                                 hola_rag_result_t **out_results,
                                 size_t *out_count);

void hola_rag_free_results(hola_rag_result_t *results, size_t count);

hola_rag_status_t hola_rag_update_text(hola_rag_index_t *index,
                                       const char *id,
                                       const char *text);

hola_rag_status_t hola_rag_update_graph_node(hola_rag_index_t *index,
                                             const char *id,
                                             const hola_knowledge_graph_t *graph,
                                             unsigned node_id);

hola_rag_status_t hola_rag_delete(hola_rag_index_t *index,
                                  const char *id);

hola_rag_status_t hola_rag_save(const hola_rag_index_t *index,
                                const char *path);

hola_rag_status_t hola_rag_load(hola_rag_index_t **out_index,
                                const char *path);

hola_rag_status_t hola_rag_entry_count(const hola_rag_index_t *index,
                                       size_t *out_count);

hola_rag_status_t hola_rag_stats(const hola_rag_index_t *index,
                                 size_t *out_entry_count,
                                 size_t *out_unique_terms,
                                 size_t *out_total_postings);

const char *hola_rag_status_str(hola_rag_status_t status);

#ifdef __cplusplus
}
#endif

#endif
