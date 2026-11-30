/*
 * hpl_graph.c — HPL knowledge graph extension layer.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later.
 */
#include "hola/hpl_graph.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "hola/fs.h"

static const char SECTION_SIGN[] = "\xC2\xA7";

static void hash8_of(const char *content, char out[9]) {
    unsigned long long h = 1469598103934665603ULL;
    const unsigned char *p = (const unsigned char *)content;
    while (*p) {
        h ^= (unsigned long long)*p++;
        h *= 1099511628211ULL;
    }
    snprintf(out, 9, "%08llx", h & 0xFFFFFFFFULL);
}

static bool path_has_suffix(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static bool is_scannable_source(const char *name) {
    return path_has_suffix(name, ".c") || path_has_suffix(name, ".h") ||
           path_has_suffix(name, ".py") || path_has_suffix(name, ".sh") ||
           path_has_suffix(name, ".zsh") ||
           /* The scan_file_content() heuristic (name immediately before
            * "(" with a brace after, no "return") is C-shaped but matches
            * plain function declarations/methods in these languages too -
            * good enough to give non-C projects a non-empty graph instead
            * of silently getting none. */
           path_has_suffix(name, ".js") || path_has_suffix(name, ".jsx") ||
           path_has_suffix(name, ".ts") || path_has_suffix(name, ".tsx") ||
           path_has_suffix(name, ".mjs") || path_has_suffix(name, ".cjs") ||
           path_has_suffix(name, ".cpp") || path_has_suffix(name, ".cc") ||
           path_has_suffix(name, ".hpp") || path_has_suffix(name, ".java") ||
           path_has_suffix(name, ".go") || path_has_suffix(name, ".rs");
}

static bool is_ignored_dir(const char *name) {
    /* Every hidden directory (.git, .hola, .tools, .venv, ...) is skipped: tools and
     * caches live there, not the project's own source. .hola holds hola's own state -
     * session DBs and, notably, snapshots/ (full backup copies of tracked files taken on
     * every mutation). Recursing into it would scan the project's own history as if it
     * were live source, ballooning node counts with duplicates and, worse, recursing into
     * nested .hola/snapshots/.../.hola/... on a project that has been snapshotted many times. */
    if (name[0] == '.') return true;
    return strcmp(name, "node_modules") == 0 ||
           strcmp(name, "build") == 0 || strcmp(name, "build-asan") == 0 ||
           strcmp(name, "bin") == 0 || strcmp(name, "bin-asan") == 0;
}

/* ------------------------------------------------------------------ */
/* Cache                                                              */
/* ------------------------------------------------------------------ */

void hpl_graph_cache_init(hpl_graph_cache_t *cache) {
    if (!cache) return;
    cache->files = NULL;
    cache->count = 0;
    cache->capacity = 0;
}

void hpl_graph_cache_free(hpl_graph_cache_t *cache) {
    if (!cache) return;
    for (size_t i = 0; i < cache->count; i++)
        free(cache->files[i].path);
    free(cache->files);
    cache->files = NULL;
    cache->count = 0;
    cache->capacity = 0;
}

static hpl_graph_file_state_t *cache_find(hpl_graph_cache_t *cache,
                                          const char *path) {
    for (size_t i = 0; i < cache->count; i++) {
        if (strcmp(cache->files[i].path, path) == 0)
            return &cache->files[i];
    }
    return NULL;
}

static hpl_graph_file_state_t *cache_upsert(hpl_graph_cache_t *cache,
                                            const char *path) {
    hpl_graph_file_state_t *e = cache_find(cache, path);
    if (e) return e;
    if (cache->count >= cache->capacity) {
        size_t new_cap = cache->capacity ? cache->capacity * 2 : 16;
        hpl_graph_file_state_t *tmp =
            realloc(cache->files, new_cap * sizeof(*tmp));
        if (!tmp) return NULL;
        cache->files = tmp;
        cache->capacity = new_cap;
    }
    e = &cache->files[cache->count];
    memset(e, 0, sizeof(*e));
    e->path = strdup(path);
    if (!e->path) return NULL;
    cache->count++;
    return e;
}

/* ------------------------------------------------------------------ */
/* Node/edge removal for a file path                                  */
/* ------------------------------------------------------------------ */

static void remove_node_at(hola_knowledge_graph_t *graph, size_t idx) {
    hola_graph_node_t *node = &graph->nodes[idx];
    free(node->name);
    free(node->file);
    free(node->sig);
    for (size_t a = 0; a < node->attr_count; a++) {
        free(node->attrs[a].key);
        free(node->attrs[a].value);
    }
    free(node->attrs);
    for (size_t i = idx; i < graph->node_count - 1; i++)
        graph->nodes[i] = graph->nodes[i + 1];
    graph->node_count--;
}

static void remove_edges_touching(hola_knowledge_graph_t *graph,
                                  unsigned id) {
    size_t w = 0;
    for (size_t r = 0; r < graph->edge_count; r++) {
        if (graph->edges[r].subject != id && graph->edges[r].object != id)
            graph->edges[w++] = graph->edges[r];
    }
    graph->edge_count = w;
}

static void remove_edges_from(hola_knowledge_graph_t *graph, unsigned id) {
    size_t w = 0;
    for (size_t r = 0; r < graph->edge_count; r++) {
        if (graph->edges[r].subject != id)
            graph->edges[w++] = graph->edges[r];
    }
    graph->edge_count = w;
}

/* A function or struct is one node per name, so a prototype in a header and its definition in a .c file are the same
 * node with an edge from each file. Another file (not `except`) that still defines `sym_id`, or NULL. */
static hola_graph_node_t *other_definer(hola_knowledge_graph_t *graph, unsigned sym_id, unsigned except) {
    for (size_t e = 0; e < graph->edge_count; e++) {
        if (graph->edges[e].object != sym_id || graph->edges[e].predicate != HOLA_GRAPH_PRED_DEFINES ||
            graph->edges[e].subject == except)
            continue;
        hola_graph_node_t *f = hola_graph_get_node(graph, graph->edges[e].subject);
        if (f && f->type == HOLA_GRAPH_NODE_FILE) return f;
    }
    return NULL;
}

/* Forget what a file contributed before it is scanned again (or after it was deleted).
 *   keep_node true  (rescan): the file's node stays, so the include edges that OTHER files have into it survive - those
 *                   files are not rescanned and would otherwise lose them; only its outgoing edges are dropped.
 *   keep_node false (deleted): the node goes, and so do all edges into it.
 * The file's own functions and structs are removed, except one that another file still defines: that stays, re-homed
 * to the other file, so a header edit does not strip the symbol from the .c file that implements it. */
static void remove_file_subtree(hola_knowledge_graph_t *graph,
                                const char *relpath,
                                bool keep_node) {
    unsigned file_id = 0;
    for (size_t i = 0; i < graph->node_count; i++) {
        hola_graph_node_t *n = &graph->nodes[i];
        if (n->type == HOLA_GRAPH_NODE_FILE && n->name && strcmp(n->name, relpath) == 0) { file_id = n->id; break; }
    }
    if (file_id) remove_edges_from(graph, file_id);               /* its DEFINES and IMPORTS */
    for (size_t i = 0; i < graph->node_count; ) {
        hola_graph_node_t *n = &graph->nodes[i];
        bool owned = false;
        if (n->type == HOLA_GRAPH_NODE_FILE && n->name && strcmp(n->name, relpath) == 0)
            owned = !keep_node;
        else if ((n->type == HOLA_GRAPH_NODE_FUNC || n->type == HOLA_GRAPH_NODE_STRUCT) && n->file &&
                 strcmp(n->file, relpath) == 0) {
            hola_graph_node_t *other = other_definer(graph, n->id, file_id);
            if (other) {                                          /* still defined elsewhere: keep, re-home */
                free(n->file);
                n->file = other->name ? strdup(other->name) : NULL;
                n->line = 0;
            } else {
                owned = true;
            }
        }
        if (owned) {
            remove_edges_touching(graph, n->id);
            remove_node_at(graph, i);
        } else {
            i++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Single-file scan (mirrors knowledge_graph.c extraction rules)      */
/* ------------------------------------------------------------------ */

/* A line like "int f(void);" declares, one like "int f(void) {" defines. */
static bool line_is_prototype(const char *line) {
    size_t n = line ? strlen(line) : 0;
    while (n > 0 && isspace((unsigned char)line[n - 1])) n--;
    return n > 0 && line[n - 1] == ';';
}

/* --- function definitions and prototypes --------------------------------------------------------------------------
 * A top-level declaration is the text up to its ';' or its body '{', with comments, strings and preprocessor lines
 * removed. Only text outside every {...} is looked at, so a call inside a body (free(p);) can never be taken for a
 * definition, and the shapes the old line-by-line test missed work: "char **f(", signatures over several lines, and
 * the GNU style with the return type on the line above the name. */

#define HPL_DECL_MAX 4096
#define HPL_NEST_MAX 64

typedef enum { BK_FUNC, BK_AGG, BK_EXTERN } brace_kind_t;

static bool is_id_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

static bool decl_has_word(const char *s, size_t n, const char *word) {
    size_t wl = strlen(word);
    for (size_t i = 0; i + wl <= n; i++) {
        if (strncmp(s + i, word, wl) != 0) continue;
        if ((i == 0 || !is_id_char(s[i - 1])) && (i + wl == n || !is_id_char(s[i + wl]))) return true;
    }
    return false;
}

/* Blank out __attribute__((...)) so its parentheses are not mistaken for a parameter list. */
static void blank_attributes(char *d, size_t n) {
    for (size_t i = 0; i + 13 <= n; i++) {
        if (strncmp(d + i, "__attribute__", 13) != 0) continue;
        size_t j = i + 13;
        while (j < n && d[j] == ' ') j++;
        if (j >= n || d[j] != '(') continue;
        int depth = 0;
        for (; j < n; j++) {
            if (d[j] == '(') depth++;
            else if (d[j] == ')' && --depth == 0) { j++; break; }
        }
        for (size_t k = i; k < j && k < n; k++) if (d[k] != '\n') d[k] = ' ';
        i = j;
    }
}

static void record_function(hola_knowledge_graph_t *graph, unsigned fid, const char *relpath,
                            char *decl, size_t n, unsigned first_line, bool has_body) {
    blank_attributes(decl, n);
    char *lp = memchr(decl, '(', n);
    if (!lp) return;
    size_t name_end = (size_t)(lp - decl);
    while (name_end > 0 && decl[name_end - 1] == ' ') name_end--;
    size_t name_start = name_end;
    while (name_start > 0 && is_id_char(decl[name_start - 1])) name_start--;
    if (name_start == name_end || !(isalpha((unsigned char)decl[name_start]) || decl[name_start] == '_')) return;
    /* what comes before the name: a return type, at least one word, and nothing like '=' or "typedef" */
    size_t hs = 0, he = name_start;
    while (hs < he && isspace((unsigned char)decl[hs])) hs++;
    if (hs >= he) return;                                           /* "FOO(x);": a macro call, not a declaration */
    if (memchr(decl + hs, '=', he - hs) || decl_has_word(decl + hs, he - hs, "typedef")) return;
    bool any_word = false;
    for (size_t i = hs; i < he; i++) if (is_id_char(decl[i])) { any_word = true; break; }
    if (!any_word) return;
    static const char *const not_fns[] = { "if", "while", "for", "switch", "return", "sizeof", "do", "else" };
    for (size_t k = 0; k < sizeof(not_fns) / sizeof(not_fns[0]); k++)
        if (strlen(not_fns[k]) == name_end - name_start && strncmp(decl + name_start, not_fns[k], name_end - name_start) == 0)
            return;

    char fname[256];
    size_t k = name_end - name_start;
    if (k >= sizeof(fname)) return;
    memcpy(fname, decl + name_start, k);
    fname[k] = '\0';
    unsigned line = first_line;
    for (size_t i = 0; i < name_start; i++) if (decl[i] == '\n') line++;
    bool is_static = decl_has_word(decl + hs, he - hs, "static");

    /* the signature as one line */
    char sig[260];
    size_t sl = 0;
    bool space = false;
    for (size_t i = hs; i < n && sl < 240; i++) {
        if (isspace((unsigned char)decl[i])) { space = sl > 0; continue; }
        if (space && sl < 240) sig[sl++] = ' ';
        space = false;
        sig[sl++] = decl[i];
    }
    sig[sl] = '\0';
    strncat(sig, has_body ? " {" : ";", sizeof(sig) - strlen(sig) - 1);

    /* A static function exists once per file, so its node is named by file ("src/a.c::helper"). Anything else is one
     * node per name: a prototype in a header and the definition in a .c file share it. */
    char node_name[600];
    if (is_static) snprintf(node_name, sizeof(node_name), "%s::%s", relpath, fname);
    else snprintf(node_name, sizeof(node_name), "%s", fname);

    unsigned fnid = hola_graph_add_node(graph, HOLA_GRAPH_NODE_FUNC, node_name);
    hola_graph_node_t *fn = hola_graph_get_node(graph, fnid);
    /* The node's location is the definition; a prototype never replaces it, whichever file was scanned last. */
    bool keep_definition = fn && fn->file && fn->sig && !line_is_prototype(fn->sig) &&
                           !has_body && strcmp(fn->file, relpath) != 0;
    if (fn && !keep_definition) {
        free(fn->file);
        fn->file = strdup(relpath);
        fn->line = line;
        free(fn->sig);
        fn->sig = strdup(sig);
    }
    if (fid) hola_graph_add_edge(graph, fid, HOLA_GRAPH_PRED_DEFINES, fnid);
}

static void scan_definitions(hola_knowledge_graph_t *graph, const char *relpath, unsigned fid, const char *content) {
    enum { S_CODE, S_LINE_CMT, S_BLOCK_CMT, S_STR, S_CHR, S_PP } st = S_CODE;
    char decl[HPL_DECL_MAX];
    size_t dn = 0;
    unsigned first_line = 0, line = 1;
    brace_kind_t kinds[HPL_NEST_MAX];
    int sp = 0, nest = 0;
    bool bol = true;

    for (size_t i = 0; content[i]; i++) {
        char c = content[i], nx = content[i + 1];
        bool col0 = (i == 0 || content[i - 1] == '\n');
        if (c == '\n') line++;
        switch (st) {
        case S_LINE_CMT: if (c == '\n') { st = S_CODE; bol = true; } continue;
        case S_BLOCK_CMT: if (c == '*' && nx == '/') { st = S_CODE; i++; } continue;
        case S_PP:
            if (c == '\n') {
                size_t b = i;
                while (b > 0 && content[b - 1] == '\r') b--;
                if (b == 0 || content[b - 1] != '\\') { st = S_CODE; bol = true; }
            }
            continue;
        case S_STR:
        case S_CHR: {
            char q = st == S_STR ? '"' : '\'';
            if (nest == 0 && dn + 1 < HPL_DECL_MAX) decl[dn++] = c;
            if (c == '\\' && nx) { if (nest == 0 && dn + 1 < HPL_DECL_MAX) decl[dn++] = nx; if (nx == '\n') line++; i++; }
            else if (c == q || c == '\n') st = S_CODE;
            continue;
        }
        case S_CODE: break;
        }
        if (c == '/' && nx == '/') { st = S_LINE_CMT; i++; continue; }
        if (c == '/' && nx == '*') { st = S_BLOCK_CMT; i++; continue; }
        if (c == '#' && bol) { st = S_PP; continue; }
        if (c == '\n') { bol = true; }
        else if (c != ' ' && c != '\t' && c != '\r') bol = false;
        if (c == '"' || c == '\'') {
            st = c == '"' ? S_STR : S_CHR;
            if (nest == 0 && dn + 1 < HPL_DECL_MAX) decl[dn++] = c;
            continue;
        }

        if (c == '{') {
            if (sp >= HPL_NEST_MAX) continue;
            if (nest == 0) {
                char *d = decl;
                size_t hn = dn;
                while (hn > 0 && isspace((unsigned char)d[hn - 1])) hn--;
                size_t hs = 0;
                while (hs < hn && isspace((unsigned char)d[hs])) hs++;
                bool paren_close = false;
                for (size_t k = hn; k > hs; k--) { if (d[k - 1] == ')') { paren_close = true; break; } if (!isspace((unsigned char)d[k - 1])) break; }
                if (hn - hs >= 8 && strncmp(d + hs, "extern \"", 8) == 0) {
                    kinds[sp++] = BK_EXTERN;                       /* extern "C" {: transparent, the declarations inside are top level */
                    dn = 0;
                    continue;
                }
                if (paren_close || decl_has_word(d + hs, hn - hs, "__attribute__")) {
                    record_function(graph, fid, relpath, decl, hn, first_line, true);
                    kinds[sp++] = BK_FUNC;
                    dn = 0;
                } else {
                    kinds[sp++] = BK_AGG;                          /* struct/enum/union/initialiser: keep reading to the ';' */
                }
            } else {
                kinds[sp++] = BK_AGG;
            }
            nest++;
            continue;
        }
        if (c == '}') {
            if (col0 && nest > 0) {                                /* a '}' in column 0 ends the top-level construct */
                while (sp > 0 && nest > 0) { if (kinds[--sp] != BK_EXTERN) nest--; }
                dn = 0;
                continue;
            }
            if (sp == 0) continue;
            brace_kind_t k = kinds[--sp];
            if (k == BK_EXTERN) continue;
            nest--;
            if (nest == 0 && k == BK_FUNC) dn = 0;
            continue;
        }
        if (nest > 0) continue;
        if (c == ';') {
            size_t hn = dn;
            while (hn > 0 && isspace((unsigned char)decl[hn - 1])) hn--;
            if (hn > 0) record_function(graph, fid, relpath, decl, hn, first_line, false);
            dn = 0;
            continue;
        }
        if (dn == 0 && isspace((unsigned char)c)) continue;
        if (dn == 0) first_line = line - (c == '\n' ? 1u : 0u);
        if (dn + 1 < HPL_DECL_MAX) decl[dn++] = (c == '\t' || c == '\r') ? ' ' : c;
    }
}

static void scan_file_content(hola_knowledge_graph_t *graph,
                              const char *relpath,
                              const char *content) {
    unsigned fid = hola_graph_add_node(graph, HOLA_GRAPH_NODE_FILE, relpath);
    hola_graph_node_t *fnode = hola_graph_get_node(graph, fid);
    if (fnode) {
        char h[9];
        hash8_of(content, h);
        strncpy(fnode->hash, h, 8);
        fnode->hash[8] = '\0';
    }

    const char *line = content;
    unsigned lineno = 0;
    while (line && *line) {
        lineno++;
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[512];
        size_t cl = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, line, cl);
        buf[cl] = '\0';

        const char *p = buf;
        while (*p == ' ' || *p == '\t') p++;

        if (strncmp(p, "#include", 8) == 0) {
            const char *q = strchr(p, '"');
            if (q) {
                const char *q2 = strchr(q + 1, '"');
                if (q2) {
                    char inc[256];
                    size_t il = (size_t)(q2 - q - 1);
                    if (il < sizeof(inc)) {
                        memcpy(inc, q + 1, il);
                        inc[il] = '\0';
                        unsigned inc_id = hola_graph_add_node(graph,
                            HOLA_GRAPH_NODE_FILE, inc);
                        if (fid)
                            hola_graph_add_edge(graph, fid,
                                HOLA_GRAPH_PRED_IMPORTS, inc_id);
                    }
                }
            }
        } else if (strncmp(p, "typedef", 7) == 0 &&
                   strncmp(p + 7, " struct", 7) == 0) {
            const char *q = p + 14;
            while (*q == ' ' || *q == '\t') q++;
            char sname[256];
            size_t k = 0;
            while (q[k] && (isalnum((unsigned char)q[k]) || q[k] == '_') &&
                   k < sizeof(sname) - 1)
                k++;
            if (k > 0) {
                memcpy(sname, q, k);                                   /* the name was never copied: it was stack junk */
                sname[k] = '\0';
                unsigned sid = hola_graph_add_node(graph,
                    HOLA_GRAPH_NODE_STRUCT, sname);
                hola_graph_node_t *sn = hola_graph_get_node(graph, sid);
                if (sn) {
                    free(sn->file);
                    sn->file = strdup(relpath);
                    sn->line = lineno;
                }
                if (fid)
                    hola_graph_add_edge(graph, fid,
                        HOLA_GRAPH_PRED_DEFINES, sid);
            }
        }

        line = eol ? eol + 1 : NULL;
    }
    scan_definitions(graph, relpath, fid, content);
}

/* ------------------------------------------------------------------ */
/* Incremental build                                                  */
/* ------------------------------------------------------------------ */

/* Hard cap on directory entries visited (stat'd) per
 * hpl_graph_build_incremental() call, reset at the top of that function.
 * Protects against a project_root that turns out to be enormous (e.g. it
 * resolved to $HOME, or a repo with a huge vendored tree an ignore rule
 * doesn't cover yet) - without this, one scan can run for minutes and,
 * combined with hola_graph_add_node()'s linear existing-node search,
 * degrade toward O(n^2) as node_count grows into the tens of thousands. */
#define HPL_GRAPH_SCAN_BUDGET 4000
static long g_hpl_graph_scan_budget = 0;

/* Wall-clock backstop, independent of the file-count budget above.
 * hola_graph_add_node() does a linear scan over every existing node to
 * dedupe by name, so total cost trends toward O(n^2) in node count on a
 * project with many functions - a file-count cap alone can't bound that
 * (a few thousand ordinary source files is enough to make it take many
 * seconds). A hard time limit guarantees REPL startup never stalls on
 * this regardless of project size or shape; the graph is simply "as
 * complete as time allowed" and fills in more via the incremental cache
 * on later runs. */
#define HPL_GRAPH_SCAN_DEADLINE_MS 2500
static struct timespec g_hpl_graph_deadline;

static bool hpl_graph_deadline_passed(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec != g_hpl_graph_deadline.tv_sec)
        return now.tv_sec > g_hpl_graph_deadline.tv_sec;
    return now.tv_nsec > g_hpl_graph_deadline.tv_nsec;
}

/* Directories that usually hold dependencies or generated output rather than the project's own code. They are walked
 * after everything else, so a time or entry limit cuts them off first. */
static bool is_deferred_dir(const char *name) {
    static const char *const names[] = {"dist", "deps", "vendor", "third_party", "thirdparty", "external", "extern",
                                        "target", NULL};
    for (int i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

typedef struct {
    char **v;
    size_t head, n, cap;
} dir_queue_t;

static void dir_queue_push(dir_queue_t *q, const char *rel) {
    if (q->n == q->cap) {
        size_t nc = q->cap ? q->cap * 2 : 64;
        char **p = realloc(q->v, nc * sizeof(*p));
        if (!p) return;
        q->v = p;
        q->cap = nc;
    }
    char *d = strdup(rel);
    if (d) q->v[q->n++] = d;
}

static char *dir_queue_pop(dir_queue_t *q) {
    return q->head < q->n ? q->v[q->head++] : NULL;
}

static void dir_queue_free(dir_queue_t *q) {
    for (size_t i = q->head; i < q->n; i++) free(q->v[i]);
    free(q->v);
}

/* Breadth first, so shallow directories (where a project keeps its own sources) are scanned before deep ones, and
 * dependency directories last. Returns 1 when stopped by the entry budget or the deadline, otherwise 0. */
static int walk_incremental(hola_knowledge_graph_t *graph,
                           hpl_graph_cache_t *cache,
                           const char *root) {
    dir_queue_t first = {0}, later = {0};
    dir_queue_push(&first, "");
    int stopped = 0;

    for (char *relbase; !stopped && ((relbase = dir_queue_pop(&first)) || (relbase = dir_queue_pop(&later)));) {
        char fullpath[4096];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", root, relbase[0] ? relbase : ".");
        DIR *d = opendir(fullpath);
        if (!d) { free(relbase); continue; }

        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            if (g_hpl_graph_scan_budget-- <= 0 || hpl_graph_deadline_passed()) { stopped = 1; break; }

            char child_rel[2048];
            if (relbase[0])
                snprintf(child_rel, sizeof(child_rel), "%.1900s/%.100s", relbase, ent->d_name);
            else
                snprintf(child_rel, sizeof(child_rel), "%.2040s", ent->d_name);

            char child_full[4096];
            snprintf(child_full, sizeof(child_full), "%.2000s/%.100s", fullpath, ent->d_name);

            /* lstat, not stat: a symlink inside the project (to a mounted
             * drive, /etc, a sibling repo, anywhere) must never let the scan
             * leave project_root. Skipping symlinks outright - rather than
             * resolving and re-checking containment - is the simplest way to
             * guarantee that; nothing S_ISLNK is ever followed, in or out. */
            struct stat st;
            if (lstat(child_full, &st) != 0) continue;
            if (S_ISLNK(st.st_mode)) continue;

            if (S_ISDIR(st.st_mode)) {
                if (is_ignored_dir(ent->d_name)) continue;
                dir_queue_push(is_deferred_dir(ent->d_name) ? &later : &first, child_rel);
            } else if (S_ISREG(st.st_mode) && is_scannable_source(ent->d_name)) {
                hpl_graph_file_state_t *cached = cache_find(cache, child_rel);
                if (cached && cached->mtime == st.st_mtime) continue;

                remove_file_subtree(graph, child_rel, true);
                char *content = hola_read_file(child_full, 0, NULL);
                char h[9];
                if (content) {
                    scan_file_content(graph, child_rel, content);
                    hash8_of(content, h);
                    free(content);
                } else {
                    hash8_of("", h);
                }

                hpl_graph_file_state_t *slot = cache_upsert(cache, child_rel);
                if (slot) {
                    slot->mtime = st.st_mtime;
                    memcpy(slot->hash, h, 9);
                }
            }
        }
        closedir(d);
        free(relbase);
    }
    dir_queue_free(&first);
    dir_queue_free(&later);
    return stopped;
}

static void purge_deleted(hola_knowledge_graph_t *graph,
                          hpl_graph_cache_t *cache,
                          const char *root) {
    for (size_t i = 0; i < cache->count; ) {
        char fullpath[4096];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", root, cache->files[i].path);
        struct stat st;
        if (stat(fullpath, &st) != 0) {
            remove_file_subtree(graph, cache->files[i].path, false);
            free(cache->files[i].path);
            for (size_t j = i; j < cache->count - 1; j++)
                cache->files[j] = cache->files[j + 1];
            cache->count--;
        } else {
            i++;
        }
    }
}

int hpl_graph_build_incremental_ex(hola_knowledge_graph_t *graph,
                                  hpl_graph_cache_t *cache,
                                  const char *project_root,
                                  long max_entries,
                                  unsigned max_ms,
                                  bool *complete) {
    if (!graph || !cache || !project_root) return -1;
    struct stat root_st;
    if (stat(project_root, &root_st) != 0 || !S_ISDIR(root_st.st_mode)) return -1;
    g_hpl_graph_scan_budget = max_entries;
    clock_gettime(CLOCK_MONOTONIC, &g_hpl_graph_deadline);
    g_hpl_graph_deadline.tv_nsec += (long)(max_ms % 1000) * 1000000L;
    g_hpl_graph_deadline.tv_sec += max_ms / 1000 + g_hpl_graph_deadline.tv_nsec / 1000000000L;
    g_hpl_graph_deadline.tv_nsec %= 1000000000L;
    purge_deleted(graph, cache, project_root);
    int stopped = walk_incremental(graph, cache, project_root);
    if (complete) *complete = stopped == 0;
    return 0;
}

int hpl_graph_build_incremental(hola_knowledge_graph_t *graph,
                               hpl_graph_cache_t *cache,
                               const char *project_root) {
    return hpl_graph_build_incremental_ex(graph, cache, project_root, HPL_GRAPH_SCAN_BUDGET,
                                          HPL_GRAPH_SCAN_DEADLINE_MS, NULL);
}

/* ------------------------------------------------------------------ */
/* Parse                                                              */
/* ------------------------------------------------------------------ */

static bool parse_id(const char *tok, unsigned *out) {
    if (!tok || tok[0] != 'n') return false;
    char *end = NULL;
    long v = strtol(tok + 1, &end, 10);
    if (end == tok + 1 || *end != '\0' || v <= 0) return false;
    *out = (unsigned)v;
    return true;
}

/* Names and attribute values are written with a backslash before '\', '[' and ']' (see eb_ap_esc), so a path such as
 * pages/[id].tsx survives the round trip and cannot end an attribute early. */
static char *unescape_dup(const char *src, size_t n) {
    char *out = malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '\\' && i + 1 < n) i++;
        out[o++] = src[i];
    }
    out[o] = '\0';
    return out;
}

/* Index just past an escaped run: stops at an unescaped byte equal to stop or at the end of the string. */
static const char *scan_escaped(const char *p, char stop) {
    while (*p && *p != stop) {
        if (*p == '\\' && p[1]) p += 2;
        else p++;
    }
    return p;
}

static void parse_node_line(const char *line, hola_knowledge_graph_t *graph) {
    const char *eq = strstr(line, " = ");
    if (!eq || eq - line >= 32) return;
    char idtok[32];
    memcpy(idtok, line, (size_t)(eq - line));
    idtok[eq - line] = '\0';
    unsigned id = 0;
    if (!parse_id(idtok, &id)) return;

    const char *rest = eq + 3;
    const char *colon = strchr(rest, ':');
    if (!colon || colon - rest >= 32) return;
    char type_name[32];
    memcpy(type_name, rest, (size_t)(colon - rest));
    type_name[colon - rest] = '\0';
    hola_graph_node_type_t type;
    if (hola_graph_node_type_from_name(type_name, &type) != 0) return;

    const char *name_start = colon + 1;
    const char *q = scan_escaped(name_start, '[');
    size_t nl = (size_t)(q - name_start);
    while (nl && name_start[nl - 1] == ' ') nl--;   /* the space before the first attribute */
    char *name = unescape_dup(name_start, nl);
    if (!name) return;
    unsigned nid = hola_graph_restore_node(graph, id, type, name);
    free(name);
    if (!nid || graph->node_count == 0) return;
    hola_graph_node_t *node = &graph->nodes[graph->node_count - 1];

    while (*q) {
        if (*q == ' ') { q++; continue; }
        if (*q != '[') break;
        const char *a = q + 1;
        const char *e = scan_escaped(a, ']');
        if (*e != ']') break;
        q = e + 1;
        char *kv = unescape_dup(a, (size_t)(e - a));
        if (!kv) break;
        char *val = strchr(kv, '=');
        if (val) {
            *val++ = '\0';
            if (strcmp(kv, "file") == 0) {
                free(node->file);
                node->file = strdup(val);
            } else if (strcmp(kv, "line") == 0) {
                node->line = (unsigned)atoi(val);
            } else if (strcmp(kv, "sig") == 0) {
                free(node->sig);
                node->sig = strdup(val);
            } else if (strcmp(kv, "hash") == 0) {
                strncpy(node->hash, val, 8);
                node->hash[8] = '\0';
            } else {
                hola_graph_node_set_attr(node, kv, val);
            }
        }
        free(kv);
    }
}

static void parse_edge_line(const char *line, hola_knowledge_graph_t *graph) {
    char *work = strdup(line);
    if (!work) return;
    char *save = NULL;
    char *s_tok = strtok_r(work, " \t", &save);
    char *p_tok = strtok_r(NULL, " \t", &save);
    char *o_tok = strtok_r(NULL, " \t", &save);
    if (s_tok && p_tok && o_tok) {
        unsigned s = 0, o = 0;
        hola_graph_predicate_t pred;
        if (parse_id(s_tok, &s) && parse_id(o_tok, &o) &&
            hola_graph_predicate_from_name(p_tok, &pred) == 0)
            hola_graph_restore_edge(graph, s, pred, o);
    }
    free(work);
}

int hpl_graph_parse(const char *text,
                    hola_knowledge_graph_t *graph) {
    if (!text || !graph) return -1;

    const char *cursor = text;
    while (cursor && *cursor) {
        const char *eol = strchr(cursor, '\n');
        size_t len = eol ? (size_t)(eol - cursor) : strlen(cursor);
        char line[4096];
        size_t cl = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, cursor, cl);
        line[cl] = '\0';

        while (cl > 0 && (line[cl - 1] == '\r' || line[cl - 1] == ' '))
            line[--cl] = '\0';

        if (line[0] == 'n' && line[1] >= '0' && line[1] <= '9') {
            if (strstr(line, " = ") != NULL)
                parse_node_line(line, graph);
            else
                parse_edge_line(line, graph);
        } else if (strncmp(line, SECTION_SIGN, 2) == 0) {
            char *v = strstr(line, "version=");
            if (v) graph->version = (unsigned)atoi(v + 8);
        }

        cursor = eol ? eol + 1 : NULL;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Emit                                                               */
/* ------------------------------------------------------------------ */

typedef struct { char *d; size_t len, cap; } emitbuf_t;

static void eb_init(emitbuf_t *b) {
    b->cap = 4096;
    b->d = malloc(b->cap);
    b->d[0] = '\0';
    b->len = 0;
}
static void eb_ens(emitbuf_t *b, size_t e) {
    if (b->len + e + 1 > b->cap) {
        while (b->len + e + 1 > b->cap) b->cap *= 2;
        b->d = realloc(b->d, b->cap);
    }
}
static void eb_ap(emitbuf_t *b, const char *t) {
    size_t n = strlen(t);
    eb_ens(b, n);
    memcpy(b->d + b->len, t, n);
    b->len += n;
    b->d[b->len] = '\0';
}
static void eb_apf(emitbuf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[1024];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) eb_ap(b, tmp);
}

/* Appends s with '\\', '[' and ']' backslash-escaped (see unescape_dup). */
static void eb_ap_esc(emitbuf_t *b, const char *s) {
    if (!s) return;
    for (; *s; s++) {
        char t[3] = { *s, '\0', '\0' };
        if (*s == '\\' || *s == '[' || *s == ']') { t[0] = '\\'; t[1] = *s; }
        eb_ap(b, t);
    }
}

char *hpl_graph_emit_section(const hola_knowledge_graph_t *graph,
                             unsigned max_nodes) {
    if (!graph) return NULL;
    emitbuf_t b;
    eb_init(&b);
    eb_apf(&b, "%sgraph: nodes=%u edges=%u version=%u",
           SECTION_SIGN,
           (unsigned)graph->node_count,
           (unsigned)graph->edge_count,
           graph->version);
    if (max_nodes != HOLA_GRAPH_DEFAULT_MAX_NODES)
        eb_apf(&b, " max_nodes=%u", max_nodes);
    eb_ap(&b, "\n");

    for (size_t i = 0; i < graph->node_count; i++) {
        const hola_graph_node_t *n = &graph->nodes[i];
        eb_apf(&b, "n%u = %s:", n->id, hola_graph_node_type_name(n->type));
        eb_ap_esc(&b, n->name);
        for (size_t a = 0; a < n->attr_count; a++) {
            eb_ap(&b, " [");
            eb_ap_esc(&b, n->attrs[a].key);
            eb_ap(&b, "=");
            eb_ap_esc(&b, n->attrs[a].value);
            eb_ap(&b, "]");
        }
        if (n->file) { eb_ap(&b, " [file="); eb_ap_esc(&b, n->file); eb_ap(&b, "]"); }
        if (n->line > 0) eb_apf(&b, " [line=%u]", n->line);
        if (n->sig) { eb_ap(&b, " [sig="); eb_ap_esc(&b, n->sig); eb_ap(&b, "]"); }
        if (n->hash[0]) { eb_ap(&b, " [hash="); eb_ap_esc(&b, n->hash); eb_ap(&b, "]"); }
        eb_ap(&b, "\n");
    }

    for (size_t i = 0; i < graph->edge_count; i++) {
        const hola_graph_edge_t *e = &graph->edges[i];
        eb_apf(&b, "n%u %s n%u\n", e->subject,
               hola_graph_predicate_name(e->predicate), e->object);
    }

    return b.d;
}

/* ------------------------------------------------------------------ */
/* Persisted index                                                    */
/* ------------------------------------------------------------------ */

#define HPL_INDEX_MAX_BYTES (256L * 1024L * 1024L)

static int cmp_u32(const void *a, const void *b) {
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

int hpl_graph_index_save(const hola_knowledge_graph_t *graph,
                         const hpl_graph_cache_t *cache,
                         const char *path) {
    if (!graph || !cache || !path || !*path) return -1;
    char *body = hpl_graph_emit_section(graph, HOLA_GRAPH_DEFAULT_MAX_NODES);
    if (!body) return -1;

    char tmp[4096];
    if (snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", path, (long)getpid()) >= (int)sizeof(tmp)) {
        free(body);
        return -1;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(body); return -1; }

    int ok = fprintf(f, "#hola-knowledge-index format=%d\n", HPL_GRAPH_INDEX_FORMAT) > 0 &&
             fputs(body, f) >= 0 &&
             fprintf(f, "#files=%zu\n", cache->count) > 0;
    for (size_t i = 0; ok && i < cache->count; i++) {
        const hpl_graph_file_state_t *e = &cache->files[i];
        ok = fprintf(f, "f %lld %s %s\n", (long long)e->mtime, e->hash, e->path) > 0;
    }
    ok = ok && fputs("#end\n", f) >= 0 && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = (fclose(f) == 0) && ok;
    free(body);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Reads one "f <mtime> <hash8> <path>" line into the cache. Returns 0 when it is well formed. */
static int index_parse_file_line(const char *line, hpl_graph_cache_t *cache) {
    const char *p = line + 2;
    char *end = NULL;
    long long mt = strtoll(p, &end, 10);
    if (end == p || *end != ' ') return -1;
    p = end + 1;
    size_t hl = strcspn(p, " ");
    if (hl != 8 || p[hl] != ' ') return -1;
    const char *path = p + hl + 1;
    if (!*path || *path == '/' || strstr(path, "..") != NULL) return -1;
    hpl_graph_file_state_t *slot = NULL;
    for (size_t i = 0; i < cache->count; i++)
        if (strcmp(cache->files[i].path, path) == 0) return -1;  /* a duplicate entry is corrupt */
    if (cache->count >= cache->capacity) {
        size_t nc = cache->capacity ? cache->capacity * 2 : 16;
        hpl_graph_file_state_t *tmp = realloc(cache->files, nc * sizeof(*tmp));
        if (!tmp) return -1;
        cache->files = tmp;
        cache->capacity = nc;
    }
    slot = &cache->files[cache->count];
    memset(slot, 0, sizeof(*slot));
    slot->path = strdup(path);
    if (!slot->path) return -1;
    slot->mtime = (time_t)mt;
    memcpy(slot->hash, p, 8);
    slot->hash[8] = '\0';
    cache->count++;
    return 0;
}

int hpl_graph_index_load(hola_knowledge_graph_t *graph,
                         hpl_graph_cache_t *cache,
                         const char *path) {
    if (!graph || !cache || !path) return -1;
    size_t len = 0;
    char *text = hola_read_file(path, HPL_INDEX_MAX_BYTES, &len);
    if (!text) return -1;

    int rc = -1;
    unsigned want_nodes = 0, want_edges = 0, want_version = 0;
    size_t want_files = 0, got_files = 0;
    bool header = false, graph_line = false, trailer = false;
    unsigned fmt = 0;

    /* First pass: the header and trailer, the counts, and the cache lines. The graph lines are parsed afterwards. */
    for (char *cur = text; cur && *cur; ) {
        char *eol = strchr(cur, '\n');
        if (eol) *eol = '\0';
        size_t l = strlen(cur);
        if (l && cur[l - 1] == '\r') cur[--l] = '\0';

        if (!header) {
            if (sscanf(cur, "#hola-knowledge-index format=%u", &fmt) != 1 || fmt != HPL_GRAPH_INDEX_FORMAT) goto out;
            header = true;
        } else if (!graph_line && strncmp(cur, "\xC2\xA7graph: ", 2 + 7) == 0) {
            if (sscanf(cur, "\xC2\xA7graph: nodes=%u edges=%u version=%u",
                       &want_nodes, &want_edges, &want_version) != 3)
                goto out;
            graph_line = true;
        } else if (strncmp(cur, "#files=", 7) == 0) {
            want_files = (size_t)strtoul(cur + 7, NULL, 10);
        } else if (cur[0] == 'f' && cur[1] == ' ') {
            if (index_parse_file_line(cur, cache) != 0) goto out;
            got_files++;
        } else if (strcmp(cur, "#end") == 0) {
            trailer = true;
        }

        if (!eol) break;
        *eol = '\n';   /* the graph pass below reads the whole text */
        cur = eol + 1;
    }
    if (!header || !graph_line || !trailer || want_version != HOLA_GRAPH_SCHEMA_VERSION) goto out;
    if (got_files != want_files || cache->count != want_files) goto out;

    /* Second pass: the graph. Parsing ignores the cache and trailer lines. */
    if (hpl_graph_parse(text, graph) != 0) goto out;
    if (graph->node_count != want_nodes || graph->edge_count != want_edges) goto out;

    /* Every node id must be unique and every edge must name existing nodes, or the graph is corrupt. */
    unsigned *ids = malloc((graph->node_count ? graph->node_count : 1) * sizeof(*ids));
    if (!ids) goto out;
    for (size_t i = 0; i < graph->node_count; i++) ids[i] = graph->nodes[i].id;
    qsort(ids, graph->node_count, sizeof(*ids), cmp_u32);
    bool ok = true;
    for (size_t i = 1; ok && i < graph->node_count; i++)
        if (ids[i] == ids[i - 1]) ok = false;
    for (size_t i = 0; ok && i < graph->edge_count; i++) {
        const hola_graph_edge_t *e = &graph->edges[i];
        ok = bsearch(&e->subject, ids, graph->node_count, sizeof(*ids), cmp_u32) &&
             bsearch(&e->object, ids, graph->node_count, sizeof(*ids), cmp_u32);
    }
    free(ids);
    if (ok) rc = 0;

out:
    free(text);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Elision                                                            */
/* ------------------------------------------------------------------ */

static bool node_belongs_to_file(const hola_graph_node_t *n,
                                 const char *file_path) {
    if (!n->file) return false;
    const char *base = strrchr(file_path, '/');
    const char *rel = base ? base + 1 : file_path;
    if (strcmp(n->file, file_path) == 0 || strcmp(n->file, rel) == 0)
        return true;
    size_t fl = strlen(file_path);
    if (n->file[0] != '/' && strlen(n->file) > fl + 1 &&
        strcmp(n->file + strlen(n->file) - fl - 1, file_path) == 0 &&
        n->file[strlen(n->file) - fl - 1] == '/')
        return true;
    return false;
}

int hpl_graph_elide_signatures(hola_knowledge_graph_t *graph,
                               const char *file_content,
                               const char *file_path,
                               char **out) {
    if (!graph || !file_content || !file_path || !out) return -1;
    *out = NULL;

    bool any = false;
    for (size_t i = 0; i < graph->node_count && !any; i++) {
        const hola_graph_node_t *n = &graph->nodes[i];
        if (n->type == HOLA_GRAPH_NODE_FUNC &&
            node_belongs_to_file(n, file_path))
            any = true;
    }
    if (!any) return 0;

    emitbuf_t b;
    eb_init(&b);
    const char *line = file_content;
    bool first = true;
    while (line && *line) {
        if (!first) eb_ap(&b, "\n");
        first = false;
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[512];
        size_t cl = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, line, cl);
        buf[cl] = '\0';

        bool replaced = false;
        for (size_t i = 0; i < graph->node_count && !replaced; i++) {
            const hola_graph_node_t *n = &graph->nodes[i];
            if (n->type != HOLA_GRAPH_NODE_FUNC ||
                !node_belongs_to_file(n, file_path) || !n->name)
                continue;
            size_t nl = strlen(n->name);
            const char *hit = strstr(buf, n->name);
            if (hit && hit + nl <= buf + strlen(buf)) {
                const char *paren = strchr(hit + nl, '(');
                const char *brace = strchr(buf, '{');
                if (paren && (!brace || paren < brace)) {
                    eb_apf(&b, "/* see \xC2\xA7graph n%u */", n->id);
                    replaced = true;
                }
            }
        }
        if (!replaced) eb_ap(&b, buf);

        line = eol ? eol + 1 : NULL;
    }
    eb_ap(&b, "\n");
    *out = b.d;
    return 1;
}

int hpl_graph_elide_imports(hola_knowledge_graph_t *graph,
                            const char *file_content,
                            const char *file_path,
                            char **out) {
    if (!graph || !file_content || !file_path || !out) return -1;
    *out = NULL;

    hola_graph_node_t *fnode = hola_graph_find_node(
        (hola_knowledge_graph_t *)graph, HOLA_GRAPH_NODE_FILE, file_path);
    if (!fnode) {
        const char *base = strrchr(file_path, '/');
        if (base) fnode = hola_graph_find_node(
            (hola_knowledge_graph_t *)graph, HOLA_GRAPH_NODE_FILE, base + 1);
    }
    if (!fnode) return 0;

    emitbuf_t b;
    eb_init(&b);
    const char *line = file_content;
    bool first = true;
    while (line && *line) {
        if (!first) eb_ap(&b, "\n");
        first = false;
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[512];
        size_t cl = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, line, cl);
        buf[cl] = '\0';

        const char *p = buf;
        while (*p == ' ' || *p == '\t') p++;

        bool replaced = false;
        if (strncmp(p, "#include", 8) == 0) {
            for (size_t i = 0; i < graph->edge_count && !replaced; i++) {
                const hola_graph_edge_t *e = &graph->edges[i];
                if (e->subject != fnode->id ||
                    e->predicate != HOLA_GRAPH_PRED_IMPORTS)
                    continue;
                hola_graph_node_t *target = hola_graph_get_node(
                    (hola_knowledge_graph_t *)graph, e->object);
                if (!target || !target->name) continue;
                const char *q = strstr(p, target->name);
                if (q) {
                    eb_apf(&b, "/* includes elided: see \xC2\xA7graph n%u imports n%u */",
                           e->subject, e->object);
                    replaced = true;
                }
            }
        }
        if (!replaced) eb_ap(&b, buf);

        line = eol ? eol + 1 : NULL;
    }
    eb_ap(&b, "\n");
    *out = b.d;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Accessors                                                          */
/* ------------------------------------------------------------------ */

unsigned hpl_graph_node_count(const hola_knowledge_graph_t *graph) {
    return graph ? (unsigned)graph->node_count : 0;
}

unsigned hpl_graph_edge_count(const hola_knowledge_graph_t *graph) {
    return graph ? (unsigned)graph->edge_count : 0;
}
