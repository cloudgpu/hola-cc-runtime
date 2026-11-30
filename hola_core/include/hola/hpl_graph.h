/*
 * hpl_graph.h — HPL knowledge graph extension layer.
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
#ifndef HOLA_HPL_GRAPH_H
#define HOLA_HPL_GRAPH_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "hola/knowledge_graph.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *path;
    time_t mtime;
    char hash[9];
} hpl_graph_file_state_t;

typedef struct {
    hpl_graph_file_state_t *files;
    size_t count;
    size_t capacity;
} hpl_graph_cache_t;

void hpl_graph_cache_init(hpl_graph_cache_t *cache);
void hpl_graph_cache_free(hpl_graph_cache_t *cache);

int hpl_graph_build_incremental(hola_knowledge_graph_t *graph,
                               hpl_graph_cache_t *cache,
                               const char *project_root);

/* Same scan with explicit limits: at most `max_entries` directory entries and `max_ms` milliseconds. Directories are
 * walked breadth first (dependency directories last) and files already in the cache are skipped, so repeated calls
 * keep making progress through a large tree. *complete (optional) is set to whether the whole tree was covered.
 * Returns 0, or -1 on bad arguments. */
int hpl_graph_build_incremental_ex(hola_knowledge_graph_t *graph,
                                  hpl_graph_cache_t *cache,
                                  const char *project_root,
                                  long max_entries,
                                  unsigned max_ms,
                                  bool *complete);

int hpl_graph_parse(const char *text,
                    hola_knowledge_graph_t *graph);

char *hpl_graph_emit_section(const hola_knowledge_graph_t *graph,
                             unsigned max_nodes);

int hpl_graph_elide_signatures(hola_knowledge_graph_t *graph,
                               const char *file_content,
                               const char *file_path,
                               char **out);

int hpl_graph_elide_imports(hola_knowledge_graph_t *graph,
                            const char *file_content,
                            const char *file_path,
                            char **out);

/* Persisted index: the graph (hpl_graph_emit_section) plus the scan cache, one text file with a format line and a
 * trailer. hpl_graph_index_save writes <path>.<pid>.tmp, fsyncs and renames it over <path>, so a reader never sees a
 * half-written file. hpl_graph_index_load needs an empty graph and cache; it returns 0 only when the file is complete,
 * has format HPL_GRAPH_INDEX_FORMAT and a matching graph schema, and its counts and edges check out. On any other
 * result (missing, truncated, other format, corrupt) it returns -1 and the caller must discard graph and cache. */
#define HPL_GRAPH_INDEX_FORMAT 1
int hpl_graph_index_save(const hola_knowledge_graph_t *graph,
                         const hpl_graph_cache_t *cache,
                         const char *path);
int hpl_graph_index_load(hola_knowledge_graph_t *graph,
                         hpl_graph_cache_t *cache,
                         const char *path);

unsigned hpl_graph_node_count(const hola_knowledge_graph_t *graph);
unsigned hpl_graph_edge_count(const hola_knowledge_graph_t *graph);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_HPL_GRAPH_H */
