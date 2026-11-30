/*
 * knowledge_graph.h — Semantic knowledge graph for HPL prompt compression.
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
 * knowledge_graph.h — Semantic knowledge graph for HPL prompt compression.
 *
 * Encodes entity-relationship metadata about the codebase as a compact
 * triple store (subject, predicate, object).  The graph lets the prompt
 * compiler elide redundant information (signatures, imports, type bodies)
 * from the files section, reducing total token count.
 *
 * See design/prompt-lang.md §4.7 for the full specification.
 */

#ifndef HOLA_KNOWLEDGE_GRAPH_H
#define HOLA_KNOWLEDGE_GRAPH_H

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Node types                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    HOLA_GRAPH_NODE_FILE    = 0,
    HOLA_GRAPH_NODE_DIR,
    HOLA_GRAPH_NODE_FUNC,
    HOLA_GRAPH_NODE_STRUCT,
    HOLA_GRAPH_NODE_TYPE,
    HOLA_GRAPH_NODE_MACRO,
    HOLA_GRAPH_NODE_VAR,
    HOLA_GRAPH_NODE_SKILL,
    HOLA_GRAPH_NODE_TOOL,
    HOLA_GRAPH_NODE_PLUGIN,
    HOLA_GRAPH_NODE_TEST,
    HOLA_GRAPH_NODE_TASK,
    HOLA_GRAPH_NODE_CONCEPT,
    HOLA_GRAPH_NODE_EXTERN
} hola_graph_node_type_t;

/* ------------------------------------------------------------------ */
/* Predicates (edge types)                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    HOLA_GRAPH_PRED_DEFINES      = 0,
    HOLA_GRAPH_PRED_DECLARES,
    HOLA_GRAPH_PRED_CALLS,
    HOLA_GRAPH_PRED_USES,
    HOLA_GRAPH_PRED_CONTAINS,
    HOLA_GRAPH_PRED_DEPENDS_ON,
    HOLA_GRAPH_PRED_IMPLEMENTS,
    HOLA_GRAPH_PRED_TESTS,
    HOLA_GRAPH_PRED_RELATES_TO,
    HOLA_GRAPH_PRED_IMPORTS,
    HOLA_GRAPH_PRED_OVERRIDES,
    HOLA_GRAPH_PRED_TRIGGERS,
    HOLA_GRAPH_PRED_DOCUMENTS,
    HOLA_GRAPH_PRED_CONFIGURES,
    HOLA_GRAPH_PRED_MAPS_TO
} hola_graph_predicate_t;

/* ------------------------------------------------------------------ */
/* Attribute (key-value metadata on a node)                           */
/* ------------------------------------------------------------------ */

typedef struct hola_graph_attr {
    char *key;
    char *value;
} hola_graph_attr_t;

/* ------------------------------------------------------------------ */
/* Node                                                               */
/* ------------------------------------------------------------------ */

typedef struct hola_graph_node {
    unsigned id;                     /* stable within session (n1, n2, ...) */
    hola_graph_node_type_t type;
    char *name;                      /* e.g. "src/agent.c", "hola_agent_run" */
    char *file;                      /* file where defined (optional) */
    unsigned line;                   /* line number (0 = N/A) */
    char *sig;                       /* function signature (optional) */
    char hash[9];                    /* 8-char content hash + NUL (optional) */

    hola_graph_attr_t *attrs;        /* array of metadata attributes */
    size_t attr_count;

    double relevance;                /* computed during pruning */
} hola_graph_node_t;

/* ------------------------------------------------------------------ */
/* Edge                                                               */
/* ------------------------------------------------------------------ */

typedef struct hola_graph_edge {
    unsigned subject;                /* node ID */
    hola_graph_predicate_t predicate;
    unsigned object;                 /* node ID */
} hola_graph_edge_t;

/* ------------------------------------------------------------------ */
/* Knowledge graph                                                    */
/* ------------------------------------------------------------------ */

#define HOLA_GRAPH_DEFAULT_MAX_NODES  512
#define HOLA_GRAPH_DEFAULT_MAX_EDGES  2048
#define HOLA_GRAPH_SCHEMA_VERSION     2

typedef struct hola_knowledge_graph {
    hola_graph_node_t *nodes;
    size_t node_count;
    size_t node_capacity;

    hola_graph_edge_t *edges;
    size_t edge_count;
    size_t edge_capacity;

    unsigned next_id;                /* next available node ID */
    unsigned version;
} hola_knowledge_graph_t;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

/**
 * Create a new empty knowledge graph.
 */
hola_knowledge_graph_t *hola_graph_new(void);

/**
 * Free graph and all owned memory.
 */
void hola_graph_free(hola_knowledge_graph_t *graph);

/* ------------------------------------------------------------------ */
/* Node operations                                                    */
/* ------------------------------------------------------------------ */

/**
 * Add a node to the graph.  Returns the node ID (0 on failure).
 * If a node with the same type+name already exists, returns its ID
 * without creating a duplicate.
 */
unsigned hola_graph_add_node(hola_knowledge_graph_t *graph,
                             hola_graph_node_type_t type,
                             const char *name);

/**
 * Look up a node by type and name.  Returns the node or NULL.
 */
hola_graph_node_t *hola_graph_find_node(hola_knowledge_graph_t *graph,
                                        hola_graph_node_type_t type,
                                        const char *name);

/**
 * Look up a node by ID.  Returns the node or NULL.
 */
hola_graph_node_t *hola_graph_get_node(hola_knowledge_graph_t *graph,
                                       unsigned id);

/**
 * Set a metadata attribute on a node.  Replaces existing value if
 * the key already exists.
 */
int hola_graph_node_set_attr(hola_graph_node_t *node,
                             const char *key, const char *value);

/**
 * Get a metadata attribute from a node.  Returns NULL if not found.
 */
const char *hola_graph_node_get_attr(const hola_graph_node_t *node,
                                     const char *key);

/* ------------------------------------------------------------------ */
/* Edge operations                                                    */
/* ------------------------------------------------------------------ */

/**
 * Add an edge between two nodes.  Returns 0 on success, -1 on failure.
 * If the edge already exists, returns 0 (idempotent).
 */
int hola_graph_add_edge(hola_knowledge_graph_t *graph,
                        unsigned subject,
                        hola_graph_predicate_t predicate,
                        unsigned object);

/*
 * Restore a saved node with its saved id. No duplicate scan and no id allocation, so loading a large saved graph is
 * linear. The caller must give unique ids and names (a saved graph has them). Returns the id, or 0 on failure.
 * hola_graph_restore_edge appends without checking that its nodes exist; the caller validates the ids afterwards.
 */
unsigned hola_graph_restore_node(hola_knowledge_graph_t *graph,
                                 unsigned id,
                                 hola_graph_node_type_t type,
                                 const char *name);
int hola_graph_restore_edge(hola_knowledge_graph_t *graph,
                            unsigned subject,
                            hola_graph_predicate_t predicate,
                            unsigned object);

/* ------------------------------------------------------------------ */
/* Build / scan                                                       */
/* ------------------------------------------------------------------ */

/**
 * Build or update the knowledge graph by scanning a project directory.
 * On first call, performs a full scan.  On subsequent calls, only
 * re-scans files whose mtime changed since the last call.
 *
 * \param graph       The graph to populate (must be non-NULL).
 * \param project_root  Root directory to scan (e.g. "." or "/path/to/proj").
 * \return 0 on success, -1 on error.
 */
int hola_graph_build(hola_knowledge_graph_t *graph,
                     const char *project_root);

/**
 * Prune low-relevance nodes when graph exceeds max_nodes.
 * Computes relevance scores and removes nodes below threshold.
 *
 * \param graph         The graph to prune.
 * \param max_nodes     Target maximum node count.
 * \param task_keywords Space-delimited keywords from the current task
 *                      (may be NULL).
 * \return Number of nodes pruned, or -1 on error.
 */
int hola_graph_prune(hola_knowledge_graph_t *graph,
                     unsigned max_nodes,
                     const char *task_keywords);

/* ------------------------------------------------------------------ */
/* Serialization                                                      */
/* ------------------------------------------------------------------ */

/**
 * Serialize graph to HPL §graph section text.
 * Returns a newly-allocated string.  Caller frees.
 */
char *hola_graph_emit(const hola_knowledge_graph_t *graph);

/* ------------------------------------------------------------------ */
/* Utility                                                            */
/* ------------------------------------------------------------------ */

/**
 * Get the string name of a node type.
 */
const char *hola_graph_node_type_name(hola_graph_node_type_t type);

/**
 * Get the string name of a predicate.
 */
const char *hola_graph_predicate_name(hola_graph_predicate_t pred);

/**
 * Parse a node type name string into the enum value.
 * Returns -1 if the name is unknown.
 */
int hola_graph_node_type_from_name(const char *name,
                                   hola_graph_node_type_t *out);

/**
 * Parse a predicate name string into the enum value.
 * Returns -1 if the name is unknown.
 */
int hola_graph_predicate_from_name(const char *name,
                                   hola_graph_predicate_t *out);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_KNOWLEDGE_GRAPH_H */