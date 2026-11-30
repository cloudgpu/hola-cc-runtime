/*
 * knowledge_graph.c — Semantic knowledge graph implementation.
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
 * knowledge_graph.c — Semantic knowledge graph for HPL prompt compression.
 *
 * See design/prompt-lang.md §4.7 for the full specification.
 */

#include "hola/knowledge_graph.h"
#include "hola/strbuf.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <regex.h>
#include <stdarg.h>
#include "hola/fs.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

/* ------------------------------------------------------------------ */
/* Name tables                                                        */
/* ------------------------------------------------------------------ */

static const char *const NODE_TYPE_NAMES[] = {
    "file", "dir", "func", "struct", "type", "macro",
    "var", "skill", "tool", "plugin", "test", "task",
    "concept", "extern"
};
#define NODE_TYPE_COUNT (sizeof(NODE_TYPE_NAMES) / sizeof(NODE_TYPE_NAMES[0]))

static const char *const PREDICATE_NAMES[] = {
    "defines", "declares", "calls", "uses", "contains",
    "depends_on", "implements", "tests", "relates_to", "imports",
    "overrides", "triggers", "documents", "configures", "maps_to"
};
#define PREDICATE_COUNT (sizeof(PREDICATE_NAMES) / sizeof(PREDICATE_NAMES[0]))

/* ------------------------------------------------------------------ */
/* Utility: name <-> enum                                             */
/* ------------------------------------------------------------------ */

const char *hola_graph_node_type_name(hola_graph_node_type_t type) {
    if ((size_t)type < NODE_TYPE_COUNT)
        return NODE_TYPE_NAMES[type];
    return "unknown";
}

const char *hola_graph_predicate_name(hola_graph_predicate_t pred) {
    if ((size_t)pred < PREDICATE_COUNT)
        return PREDICATE_NAMES[pred];
    return "unknown";
}

int hola_graph_node_type_from_name(const char *name,
                                   hola_graph_node_type_t *out) {
    if (!name || !out) return -1;
    for (size_t i = 0; i < NODE_TYPE_COUNT; i++) {
        if (strcmp(name, NODE_TYPE_NAMES[i]) == 0) {
            *out = (hola_graph_node_type_t)i;
            return 0;
        }
    }
    return -1;
}

int hola_graph_predicate_from_name(const char *name,
                                   hola_graph_predicate_t *out) {
    if (!name || !out) return -1;
    for (size_t i = 0; i < PREDICATE_COUNT; i++) {
        if (strcmp(name, PREDICATE_NAMES[i]) == 0) {
            *out = (hola_graph_predicate_t)i;
            return 0;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

hola_knowledge_graph_t *hola_graph_new(void) {
    hola_knowledge_graph_t *g = calloc(1, sizeof(*g));
    if (!g) return NULL;

    g->node_capacity = 64;
    g->nodes = calloc(g->node_capacity, sizeof(hola_graph_node_t));
    if (!g->nodes) { free(g); return NULL; }

    g->edge_capacity = 256;
    g->edges = calloc(g->edge_capacity, sizeof(hola_graph_edge_t));
    if (!g->edges) { free(g->nodes); free(g); return NULL; }

    g->next_id = 1;
    g->version = HOLA_GRAPH_SCHEMA_VERSION;
    return g;
}

static void free_node(hola_graph_node_t *node) {
    free(node->name);
    free(node->file);
    free(node->sig);
    for (size_t i = 0; i < node->attr_count; i++) {
        free(node->attrs[i].key);
        free(node->attrs[i].value);
    }
    free(node->attrs);
    memset(node, 0, sizeof(*node));
}

void hola_graph_free(hola_knowledge_graph_t *graph) {
    if (!graph) return;
    for (size_t i = 0; i < graph->node_count; i++)
        free_node(&graph->nodes[i]);
    free(graph->nodes);
    free(graph->edges);
    free(graph);
}

/* ------------------------------------------------------------------ */
/* Node operations                                                    */
/* ------------------------------------------------------------------ */

unsigned hola_graph_add_node(hola_knowledge_graph_t *graph,
                             hola_graph_node_type_t type,
                             const char *name) {
    if (!graph || !name) return 0;

    /* Check for existing node with same type+name */
    unsigned existing = hola_graph_find_node(graph, type, name) ? 0 : 0;
    hola_graph_node_t *found = NULL;
    for (size_t i = 0; i < graph->node_count; i++) {
        if (graph->nodes[i].type == type &&
            graph->nodes[i].name &&
            strcmp(graph->nodes[i].name, name) == 0) {
            found = &graph->nodes[i];
            break;
        }
    }
    (void)existing;
    if (found) return found->id;

    /* Grow array if needed */
    if (graph->node_count >= graph->node_capacity) {
        size_t new_cap = graph->node_capacity * 2;
        hola_graph_node_t *tmp = realloc(graph->nodes,
                                          new_cap * sizeof(hola_graph_node_t));
        if (!tmp) return 0;
        graph->nodes = tmp;
        graph->node_capacity = new_cap;
    }

    hola_graph_node_t *node = &graph->nodes[graph->node_count];
    memset(node, 0, sizeof(*node));
    node->id = graph->next_id++;
    node->type = type;
    node->name = strdup(name);
    if (!node->name) return 0;
    node->line = 0;
    node->hash[0] = '\0';
    node->relevance = 0.0;

    graph->node_count++;
    return node->id;
}

hola_graph_node_t *hola_graph_find_node(hola_knowledge_graph_t *graph,
                                        hola_graph_node_type_t type,
                                        const char *name) {
    if (!graph || !name) return NULL;
    for (size_t i = 0; i < graph->node_count; i++) {
        if (graph->nodes[i].type == type &&
            graph->nodes[i].name &&
            strcmp(graph->nodes[i].name, name) == 0)
            return &graph->nodes[i];
    }
    return NULL;
}

hola_graph_node_t *hola_graph_get_node(hola_knowledge_graph_t *graph,
                                       unsigned id) {
    if (!graph || id == 0) return NULL;
    for (size_t i = 0; i < graph->node_count; i++) {
        if (graph->nodes[i].id == id)
            return &graph->nodes[i];
    }
    return NULL;
}

int hola_graph_node_set_attr(hola_graph_node_t *node,
                             const char *key, const char *value) {
    if (!node || !key) return -1;

    /* Check if key exists */
    for (size_t i = 0; i < node->attr_count; i++) {
        if (strcmp(node->attrs[i].key, key) == 0) {
            char *newval = value ? strdup(value) : NULL;
            if (value && !newval) return -1;
            free(node->attrs[i].value);
            node->attrs[i].value = newval;
            return 0;
        }
    }

    /* Add new attr */
    hola_graph_attr_t *tmp = realloc(node->attrs,
        (node->attr_count + 1) * sizeof(hola_graph_attr_t));
    if (!tmp) return -1;
    node->attrs = tmp;

    hola_graph_attr_t *a = &node->attrs[node->attr_count];
    a->key = strdup(key);
    a->value = value ? strdup(value) : NULL;
    if (!a->key || (value && !a->value)) {
        free(a->key);
        free(a->value);
        return -1;
    }
    node->attr_count++;
    return 0;
}

const char *hola_graph_node_get_attr(const hola_graph_node_t *node,
                                     const char *key) {
    if (!node || !key) return NULL;
    for (size_t i = 0; i < node->attr_count; i++) {
        if (strcmp(node->attrs[i].key, key) == 0)
            return node->attrs[i].value;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Edge operations                                                    */
/* ------------------------------------------------------------------ */

unsigned hola_graph_restore_node(hola_knowledge_graph_t *graph,
                                 unsigned id,
                                 hola_graph_node_type_t type,
                                 const char *name) {
    if (!graph || !name || id == 0) return 0;
    if (graph->node_count >= graph->node_capacity) {
        size_t new_cap = graph->node_capacity ? graph->node_capacity * 2 : 64;
        hola_graph_node_t *tmp = realloc(graph->nodes, new_cap * sizeof(hola_graph_node_t));
        if (!tmp) return 0;
        graph->nodes = tmp;
        graph->node_capacity = new_cap;
    }
    hola_graph_node_t *node = &graph->nodes[graph->node_count];
    memset(node, 0, sizeof(*node));
    node->name = strdup(name);
    if (!node->name) return 0;
    node->id = id;
    node->type = type;
    if (id >= graph->next_id) graph->next_id = id + 1;
    graph->node_count++;
    return id;
}

int hola_graph_restore_edge(hola_knowledge_graph_t *graph,
                            unsigned subject,
                            hola_graph_predicate_t predicate,
                            unsigned object) {
    if (!graph) return -1;
    if (graph->edge_count >= graph->edge_capacity) {
        size_t new_cap = graph->edge_capacity ? graph->edge_capacity * 2 : 256;
        hola_graph_edge_t *tmp = realloc(graph->edges, new_cap * sizeof(hola_graph_edge_t));
        if (!tmp) return -1;
        graph->edges = tmp;
        graph->edge_capacity = new_cap;
    }
    graph->edges[graph->edge_count].subject = subject;
    graph->edges[graph->edge_count].predicate = predicate;
    graph->edges[graph->edge_count].object = object;
    graph->edge_count++;
    return 0;
}

int hola_graph_add_edge(hola_knowledge_graph_t *graph,
                        unsigned subject,
                        hola_graph_predicate_t predicate,
                        unsigned object) {
    if (!graph || subject == 0 || object == 0) return -1;

    /* Validate that both nodes exist */
    if (!hola_graph_get_node(graph, subject) ||
        !hola_graph_get_node(graph, object))
        return -1;

    /* Check for duplicate */
    for (size_t i = 0; i < graph->edge_count; i++) {
        if (graph->edges[i].subject == subject &&
            graph->edges[i].predicate == predicate &&
            graph->edges[i].object == object)
            return 0; /* idempotent */
    }

    /* Grow array if needed */
    if (graph->edge_count >= graph->edge_capacity) {
        size_t new_cap = graph->edge_capacity * 2;
        hola_graph_edge_t *tmp = realloc(graph->edges,
            new_cap * sizeof(hola_graph_edge_t));
        if (!tmp) return -1;
        graph->edges = tmp;
        graph->edge_capacity = new_cap;
    }

    graph->edges[graph->edge_count].subject = subject;
    graph->edges[graph->edge_count].predicate = predicate;
    graph->edges[graph->edge_count].object = object;
    graph->edge_count++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* File scanning helpers                                              */
/* ------------------------------------------------------------------ */

static bool has_suffix(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static bool is_source_file(const char *name) {
    return has_suffix(name, ".c") || has_suffix(name, ".h") ||
           has_suffix(name, ".py") || has_suffix(name, ".sh") ||
           has_suffix(name, ".zsh") ||
           has_suffix(name, ".js") || has_suffix(name, ".jsx") ||
           has_suffix(name, ".ts") || has_suffix(name, ".tsx") ||
           has_suffix(name, ".mjs") || has_suffix(name, ".cjs") ||
           has_suffix(name, ".cpp") || has_suffix(name, ".cc") ||
           has_suffix(name, ".hpp") || has_suffix(name, ".java") ||
           has_suffix(name, ".go") || has_suffix(name, ".rs");
}

static char *compute_hash8(const char *content) {
    /* Simple FNV-1a hash, 8 hex chars */
    unsigned long long h = 1469598103934665603ULL;
    const unsigned char *p = (const unsigned char *)content;
    while (*p) {
        h ^= (unsigned long long)*p++;
        h *= 1099511628211ULL;
    }
    char *out = malloc(9);
    if (!out) return NULL;
    snprintf(out, 9, "%08llx", h & 0xFFFFFFFFULL);
    return out;
}

/* Regex-based extraction of C function definitions.
 * Pattern: optional static, return type, function name, ( ... ) {
 * POSIX ERE does not support (?:...) non-capturing groups, so we use
 * alternation with regular capturing groups and check the right one. */
static void scan_c_file(hola_knowledge_graph_t *graph,
                        const char *relpath,
                        const char *content) {
    /* Function definitions: type name(...) { at start of line.
     * We use two groups: group 1 = optional static, group 2 = func name.
     * POSIX ERE requires all alternatives in a group to be valid. */
    regex_t re_func;
    const char *func_pat =
        "^[[:space:]]*(static[[:space:]]+)?"
        "(int|void|char|bool|size_t|unsigned|double|float|long|short|"
        "cJSON|hola_[a-z_]+_t|struct[[:space:]]+[a-z_]+)[[:space:]]+"
        "\\*?[[:space:]]*"
        "([a-z_][a-z0-9_]*)[[:space:]]*\\(";

    if (regcomp(&re_func, func_pat, REG_EXTENDED | REG_NEWLINE) == 0) {
        const char *cursor = content;
        regmatch_t m[4];
        while (regexec(&re_func, cursor, 4, m, 0) == 0) {
            /* Group 3 is the function name (group 1=static, group 2=return type) */
            if (m[3].rm_so >= 0) {
                size_t len = (size_t)(m[3].rm_eo - m[3].rm_so);
                char fname[256];
                size_t cl = len < sizeof(fname) - 1 ? len : sizeof(fname) - 1;
                memcpy(fname, cursor + m[3].rm_so, cl);
                fname[cl] = '\0';

                unsigned fid = hola_graph_add_node(graph,
                    HOLA_GRAPH_NODE_FUNC, fname);

                /* Find file node we already added */
                hola_graph_node_t *fn = hola_graph_find_node(graph,
                    HOLA_GRAPH_NODE_FILE, relpath);
                if (fn) {
                    hola_graph_add_edge(graph, fn->id,
                        HOLA_GRAPH_PRED_DEFINES, fid);
                }
            }
            cursor += m[0].rm_eo > 0 ? (size_t)m[0].rm_eo : 1;
            if (*cursor == '\0') break;
        }
        regfree(&re_func);
    }

    /* #include directives */
    regex_t re_inc;
    if (regcomp(&re_inc,
                "^[[:space:]]*#[[:space:]]*include[[:space:]]+\"([^\"]+)\"",
                REG_EXTENDED | REG_NEWLINE) == 0) {
        const char *cursor = content;
        regmatch_t m[2];
        while (regexec(&re_inc, cursor, 2, m, 0) == 0) {
            if (m[1].rm_so >= 0) {
                size_t len = (size_t)(m[1].rm_eo - m[1].rm_so);
                char incname[256];
                size_t cl = len < sizeof(incname) - 1 ? len : sizeof(incname) - 1;
                memcpy(incname, cursor + m[1].rm_so, cl);
                incname[cl] = '\0';

                /* Add include as a file node and create imports edge */
                unsigned inc_id = hola_graph_add_node(graph,
                    HOLA_GRAPH_NODE_FILE, incname);
                hola_graph_node_t *fn = hola_graph_find_node(graph,
                    HOLA_GRAPH_NODE_FILE, relpath);
                if (fn) {
                    hola_graph_add_edge(graph, fn->id,
                        HOLA_GRAPH_PRED_IMPORTS, inc_id);
                }
            }
            cursor += m[0].rm_eo > 0 ? (size_t)m[0].rm_eo : 1;
            if (*cursor == '\0') break;
        }
        regfree(&re_inc);
    }

    /* struct/typedef definitions */
    regex_t re_struct;
    if (regcomp(&re_struct,
                "^[[:space:]]*typedef[[:space:]]+struct[[:space:]]+([a-z_][a-z0-9_]*)",
                REG_EXTENDED | REG_NEWLINE | REG_ICASE) == 0) {
        const char *cursor = content;
        regmatch_t m[2];
        while (regexec(&re_struct, cursor, 2, m, 0) == 0) {
            if (m[1].rm_so >= 0) {
                size_t len = (size_t)(m[1].rm_eo - m[1].rm_so);
                char sname[256];
                size_t cl = len < sizeof(sname) - 1 ? len : sizeof(sname) - 1;
                memcpy(sname, cursor + m[1].rm_so, cl);
                sname[cl] = '\0';

                unsigned sid = hola_graph_add_node(graph,
                    HOLA_GRAPH_NODE_STRUCT, sname);
                hola_graph_node_t *fn = hola_graph_find_node(graph,
                    HOLA_GRAPH_NODE_FILE, relpath);
                if (fn) {
                    hola_graph_add_edge(graph, fn->id,
                        HOLA_GRAPH_PRED_DEFINES, sid);
                }
            }
            cursor += m[0].rm_eo > 0 ? (size_t)m[0].rm_eo : 1;
            if (*cursor == '\0') break;
        }
        regfree(&re_struct);
    }
}

/* ------------------------------------------------------------------ */
/* Build / scan                                                       */
/* ------------------------------------------------------------------ */

static void scan_directory(hola_knowledge_graph_t *graph,
                           const char *root,
                           const char *relbase) {
    char fullpath[4096];
    snprintf(fullpath, sizeof(fullpath), "%s/%s", root, relbase[0] ? relbase : ".");
    DIR *d = opendir(fullpath);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        if (ent->d_name[0] == '.' ||  /* hidden: .git, .hola, .tools, .venv, ... */
            strcmp(ent->d_name, "node_modules") == 0 ||
            strcmp(ent->d_name, "build") == 0 ||
            strcmp(ent->d_name, "build-asan") == 0)
            continue;

        char child_rel[4096];
        if (relbase[0])
            snprintf(child_rel, sizeof(child_rel), "%s/%s", relbase, ent->d_name);
        else
            snprintf(child_rel, sizeof(child_rel), "%s", ent->d_name);

        char child_full[4096];
        snprintf(child_full, sizeof(child_full), "%s/%s", fullpath, ent->d_name);

        struct stat st;
        if (stat(child_full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            unsigned did = hola_graph_add_node(graph,
                HOLA_GRAPH_NODE_DIR, child_rel);
            /* Add contains edge from parent dir */
            if (relbase[0]) {
                hola_graph_node_t *parent = hola_graph_find_node(graph,
                    HOLA_GRAPH_NODE_DIR, relbase);
                if (parent)
                    hola_graph_add_edge(graph, parent->id,
                        HOLA_GRAPH_PRED_CONTAINS, did);
            }
            scan_directory(graph, root, child_rel);
        } else if (S_ISREG(st.st_mode) && is_source_file(ent->d_name)) {
            unsigned fid = hola_graph_add_node(graph,
                HOLA_GRAPH_NODE_FILE, child_rel);

            /* Compute hash */
            char *content = hola_read_file(child_full, 0, NULL);
            if (content) {
                char *h = compute_hash8(content);
                if (h) {
                    hola_graph_node_t *node = hola_graph_get_node(graph, fid);
                    if (node) {
                        strncpy(node->hash, h, 8);
                        node->hash[8] = '\0';
                    }
                    free(h);
                }

                /* Scan content for functions, includes, structs */
                scan_c_file(graph, child_rel, content);
                free(content);
            }

            /* Add contains edge from parent dir */
            if (relbase[0]) {
                hola_graph_node_t *parent = hola_graph_find_node(graph,
                    HOLA_GRAPH_NODE_DIR, relbase);
                if (parent)
                    hola_graph_add_edge(graph, parent->id,
                        HOLA_GRAPH_PRED_CONTAINS, fid);
            }
        }
    }
    closedir(d);
}

int hola_graph_build(hola_knowledge_graph_t *graph,
                     const char *project_root) {
    if (!graph || !project_root) return -1;
    scan_directory(graph, project_root, "");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Relevance scoring and pruning                                      */
/* ------------------------------------------------------------------ */

static unsigned count_edges_for_node(const hola_knowledge_graph_t *graph,
                                     unsigned id) {
    unsigned count = 0;
    for (size_t i = 0; i < graph->edge_count; i++) {
        if (graph->edges[i].subject == id || graph->edges[i].object == id)
            count++;
    }
    return count;
}

static bool contains_keyword(const char *name, const char *keywords) {
    if (!name || !keywords || !*keywords) return false;
    const char *k = keywords;
    while (*k) {
        /* Extract next keyword */
        const char *start = k;
        while (*k && !isspace((unsigned char)*k)) k++;
        size_t len = (size_t)(k - start);
        if (len > 0) {
            char kw[128];
            size_t cl = len < sizeof(kw) - 1 ? len : sizeof(kw) - 1;
            memcpy(kw, start, cl);
            kw[cl] = '\0';
            /* Case-insensitive substring search */
            if (strcasestr(name, kw)) return true;
        }
        while (*k && isspace((unsigned char)*k)) k++;
    }
    return false;
}

static double node_type_priority(hola_graph_node_type_t type) {
    switch (type) {
    case HOLA_GRAPH_NODE_FUNC:    return 1.0;
    case HOLA_GRAPH_NODE_STRUCT: return 0.8;
    case HOLA_GRAPH_NODE_FILE:    return 0.6;
    case HOLA_GRAPH_NODE_DIR:     return 0.4;
    case HOLA_GRAPH_NODE_CONCEPT: return 0.3;
    default:                      return 0.5;
    }
}

int hola_graph_prune(hola_knowledge_graph_t *graph,
                     unsigned max_nodes,
                     const char *task_keywords) {
    if (!graph || max_nodes == 0) return -1;
    if (graph->node_count <= max_nodes) return 0;

    /* Compute relevance scores */
    for (size_t i = 0; i < graph->node_count; i++) {
        hola_graph_node_t *node = &graph->nodes[i];
        double score = 0.0;

        /* Edge degree (0.25 weight, normalized) */
        unsigned deg = count_edges_for_node(graph, node->id);
        score += 0.25 * (deg > 0 ? 1.0 / (1.0 + 10.0 / (double)deg) : 0.0);

        /* Task relevance (0.20 weight) */
        if (task_keywords && contains_keyword(node->name, task_keywords))
            score += 0.20;

        /* Node type priority (0.10 weight) */
        score += 0.10 * node_type_priority(node->type);

        /* Recency (0.35 weight) - nodes with hash set were recently scanned */
        if (node->hash[0]) score += 0.35;

        /* Depth from root (0.10 weight) - shallower = better */
        if (node->name) {
            int depth = 0;
            for (const char *p = node->name; *p; p++)
                if (*p == '/') depth++;
            score += 0.10 * (1.0 / (1.0 + (double)depth));
        }

        node->relevance = score;
    }

    /* Simple selection: mark nodes for removal */
    unsigned to_prune = (unsigned)graph->node_count - max_nodes;
    int pruned = 0;

    /* Find the lowest-scoring nodes and remove them */
    while ((unsigned)pruned < to_prune && graph->node_count > 0) {
        size_t min_idx = 0;
        double min_score = graph->nodes[0].relevance;
        for (size_t i = 1; i < graph->node_count; i++) {
            if (graph->nodes[i].relevance < min_score) {
                min_score = graph->nodes[i].relevance;
                min_idx = i;
            }
        }

        unsigned removed_id = graph->nodes[min_idx].id;

        /* Remove edges connected to this node */
        size_t w = 0;
        for (size_t r = 0; r < graph->edge_count; r++) {
            if (graph->edges[r].subject != removed_id &&
                graph->edges[r].object != removed_id) {
                graph->edges[w++] = graph->edges[r];
            }
        }
        graph->edge_count = w;

        /* Remove the node */
        free_node(&graph->nodes[min_idx]);
        /* Shift remaining nodes down */
        for (size_t i = min_idx; i < graph->node_count - 1; i++)
            graph->nodes[i] = graph->nodes[i + 1];
        graph->node_count--;

        pruned++;
    }

    return pruned;
}

/* ------------------------------------------------------------------ */
/* Serialization                                                      */
/* ------------------------------------------------------------------ */

/* Canonical node ordering for emit: identical repo state must produce
 * byte-identical output regardless of directory scan order or the
 * add/remove churn of incremental rebuilds (both of which otherwise
 * shuffle graph->nodes[] and reassign node ids). Without this, the
 * knowledge-graph section of the HPL prompt changes on nearly every
 * run, breaking provider-side prompt caching for everything after it. */
static int emit_str_cmp(const char *a, const char *b) {
    return strcmp(a ? a : "", b ? b : "");
}

static int emit_node_cmp(const void *pa, const void *pb) {
    const hola_graph_node_t *const *aa = pa;
    const hola_graph_node_t *const *bb = pb;
    const hola_graph_node_t *a = *aa, *b = *bb;
    if (a->type != b->type) return (int)a->type - (int)b->type;
    int c = emit_str_cmp(a->name, b->name);
    if (c) return c;
    c = emit_str_cmp(a->file, b->file);
    if (c) return c;
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    return emit_str_cmp(a->sig, b->sig);
}

typedef struct { unsigned s, o; int pred; } emit_edge_t;

static int emit_edge_cmp(const void *pa, const void *pb) {
    const emit_edge_t *a = pa, *b = pb;
    if (a->s != b->s) return a->s < b->s ? -1 : 1;
    if (a->pred != b->pred) return a->pred - b->pred;
    if (a->o != b->o) return a->o < b->o ? -1 : 1;
    return 0;
}

char *hola_graph_emit(const hola_knowledge_graph_t *graph) {
    if (!graph) return NULL;

    hola_sb_t sb;
    hola_sb_init(&sb);

    size_t nn = graph->node_count;

    /* Sort a view of the nodes by a stable key, then assign canonical
     * emit ids (1..N) in that order and remap every edge through them. */
    const hola_graph_node_t **sorted = nn ? malloc(nn * sizeof(*sorted)) : NULL;
    unsigned id_max = graph->next_id;
    unsigned *canon = (id_max ? calloc(id_max, sizeof(*canon)) : NULL);
    if (nn && (!sorted || !canon)) {
        free(sorted); free(canon); hola_sb_free(&sb);
        return NULL;
    }
    for (size_t i = 0; i < nn; i++) sorted[i] = &graph->nodes[i];
    qsort(sorted, nn, sizeof(*sorted), emit_node_cmp);
    for (size_t i = 0; i < nn; i++) {
        if (sorted[i]->id < id_max) canon[sorted[i]->id] = (unsigned)(i + 1);
    }

    /* Section header */
    hola_sb_addf(&sb, "\xC2\xA7graph: nodes=%zu edges=%zu version=%u",
        graph->node_count, graph->edge_count, graph->version);

    /* Nodes */
    hola_sb_addf(&sb, "\n# Nodes\n");
    for (size_t i = 0; i < nn; i++) {
        const hola_graph_node_t *node = sorted[i];
        hola_sb_addf(&sb, "n%u = %s:%s",
            (unsigned)(i + 1), hola_graph_node_type_name(node->type),
            node->name ? node->name : "");

        /* Metadata attributes */
        for (size_t a = 0; a < node->attr_count; a++) {
            hola_sb_addf(&sb, " [%s=%s]",
                node->attrs[a].key,
                node->attrs[a].value ? node->attrs[a].value : "");
        }

        /* Built-in fields */
        if (node->file) {
            hola_sb_addf(&sb, " [file=%s]", node->file);
        }
        if (node->line > 0) {
            hola_sb_addf(&sb, " [line=%u]", node->line);
        }
        if (node->sig) {
            hola_sb_addf(&sb, " [sig=%s]", node->sig);
        }
        if (node->hash[0]) {
            hola_sb_addf(&sb, " [hash=%s]", node->hash);
        }

        hola_sb_addf(&sb, "\n");
    }

    /* Edges — remapped to canonical ids and sorted. */
    hola_sb_addf(&sb, "# Edges\n");
    emit_edge_t *edges = graph->edge_count
        ? malloc(graph->edge_count * sizeof(*edges)) : NULL;
    size_t ne = 0;
    if (edges) {
        for (size_t i = 0; i < graph->edge_count; i++) {
            const hola_graph_edge_t *e = &graph->edges[i];
            unsigned s = (e->subject < id_max) ? canon[e->subject] : 0;
            unsigned o = (e->object < id_max) ? canon[e->object] : 0;
            if (!s || !o) continue; /* endpoint pruned/unknown */
            edges[ne].s = s;
            edges[ne].o = o;
            edges[ne].pred = (int)e->predicate;
            ne++;
        }
        qsort(edges, ne, sizeof(*edges), emit_edge_cmp);
        for (size_t i = 0; i < ne; i++) {
            hola_sb_addf(&sb, "n%u %s n%u\n",
                edges[i].s,
                hola_graph_predicate_name((hola_graph_predicate_t)edges[i].pred),
                edges[i].o);
        }
    }

    free(edges);
    free(sorted);
    free(canon);
    return hola_sb_take(&sb);
}