/* rag.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
#include "hola/rag.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <ctype.h>
#include <math.h>
#include "hola/fs.h"

#define HOLA_RAG_MIN_TERM_LEN 2
#define HOLA_RAG_MAX_TERM_LEN 64
#define HOLA_RAG_TERM_TABLE_INIT 256
#define HOLA_RAG_ENTRY_INIT 16
#define HOLA_RAG_POSTINGS_INIT 4
#define HOLA_RAG_QUERY_MAX_TERMS 64
#define HOLA_RAG_TMP_SUFFIX ".tmp"
#define HOLA_RAG_MAX_STR (16u * 1024u * 1024u)
#define HOLA_RAG_MAX_ENTRIES 1000000u

typedef struct {
    char *term;
    uint32_t *ids;
    size_t count;
    size_t capacity;
    uint32_t df;
} posting_list_t;

typedef struct {
    posting_list_t *slots;
    size_t capacity;
    size_t count;
} term_table_t;

struct hola_rag_index {
    hola_rag_entry_t *entries;
    size_t count;
    size_t capacity;
    term_table_t terms;
};

static uint32_t crc32_update(uint32_t crc, const unsigned char *data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static uint64_t fnv1a(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (uint64_t)(unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static size_t term_slot(const term_table_t *t, const char *term) {
    return (size_t)(fnv1a(term) % t->capacity);
}

static int term_table_init(term_table_t *t) {
    t->slots = calloc(HOLA_RAG_TERM_TABLE_INIT, sizeof(posting_list_t));
    if (!t->slots) return -1;
    t->capacity = HOLA_RAG_TERM_TABLE_INIT;
    t->count = 0;
    return 0;
}

static void term_table_free(term_table_t *t) {
    for (size_t i = 0; i < t->capacity; i++) {
        free(t->slots[i].term);
        free(t->slots[i].ids);
    }
    free(t->slots);
    t->slots = NULL;
    t->capacity = 0;
    t->count = 0;
}

static posting_list_t *term_table_find(const term_table_t *t, const char *term) {
    if (t->capacity == 0) return NULL;
    size_t start = term_slot(t, term);
    size_t i = start;
    while (t->slots[i].term) {
        if (strcmp(t->slots[i].term, term) == 0) return &t->slots[i];
        i = (i + 1) % t->capacity;
        if (i == start) break;
    }
    return NULL;
}

static int posting_list_reserve(posting_list_t *pl, size_t need) {
    if (pl->count + need <= pl->capacity) return 0;
    size_t new_cap = pl->capacity ? pl->capacity * 2 : HOLA_RAG_POSTINGS_INIT;
    while (new_cap < pl->count + need) new_cap *= 2;
    uint32_t *p = realloc(pl->ids, new_cap * sizeof(uint32_t));
    if (!p) return -1;
    pl->ids = p;
    pl->capacity = new_cap;
    return 0;
}

static int term_table_grow(term_table_t *t) {
    size_t new_cap = t->capacity * 2;
    posting_list_t *ns = calloc(new_cap, sizeof(posting_list_t));
    if (!ns) return -1;
    for (size_t i = 0; i < t->capacity; i++) {
        if (!t->slots[i].term) continue;
        size_t j = (size_t)(fnv1a(t->slots[i].term) % new_cap);
        while (ns[j].term) j = (j + 1) % new_cap;
        ns[j] = t->slots[i];
    }
    free(t->slots);
    t->slots = ns;
    t->capacity = new_cap;
    return 0;
}

static posting_list_t *term_table_intern(term_table_t *t, const char *term) {
    if (t->count * 2 >= t->capacity && term_table_grow(t) != 0) return NULL;
    size_t i = term_slot(t, term);
    while (t->slots[i].term) {
        if (strcmp(t->slots[i].term, term) == 0) return &t->slots[i];
        i = (i + 1) % t->capacity;
    }
    size_t tlen = strlen(term);
    char *copy = malloc(tlen + 1);
    if (!copy) return NULL;
    memcpy(copy, term, tlen + 1);
    if (posting_list_reserve(&t->slots[i], 1) != 0) {
        free(copy);
        return NULL;
    }
    t->slots[i].term = copy;
    t->slots[i].count = 0;
    t->slots[i].df = 0;
    t->count++;
    return &t->slots[i];
}

static int entry_find(const hola_rag_index_t *idx, const char *id, size_t *out_pos) {
    for (size_t i = 0; i < idx->count; i++) {
        if (strcmp(idx->entries[i].id, id) == 0) {
            if (out_pos) *out_pos = i;
            return 1;
        }
    }
    return 0;
}

static int ptr_cmp(const void *a, const void *b) {
    char *const *pa = a;
    char *const *pb = b;
    return strcmp(*pa, *pb);
}

static void results_free_partial(hola_rag_result_t *results, size_t count) {
    for (size_t i = 0; i < count; i++) free(results[i].id);
    free(results);
}

static int result_cmp(const void *a, const void *b) {
    const hola_rag_result_t *ra = a;
    const hola_rag_result_t *rb = b;
    if (ra->score > rb->score) return -1;
    if (ra->score < rb->score) return 1;
    return strcmp(ra->id, rb->id);
}

static bool term_ok(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static void normalize_query(const char *text,
                            char terms[][HOLA_RAG_MAX_TERM_LEN],
                            size_t max_terms,
                            size_t *out_count) {
    *out_count = 0;
    if (!text) return;
    const char *p = text;
    while (*p && *out_count < max_terms) {
        while (*p && !term_ok(*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && term_ok(*p)) p++;
        size_t len = (size_t)(p - start);
        if (len < HOLA_RAG_MIN_TERM_LEN || len >= HOLA_RAG_MAX_TERM_LEN) continue;
        char buf[HOLA_RAG_MAX_TERM_LEN];
        for (size_t j = 0; j < len; j++) buf[j] = (char)tolower((unsigned char)start[j]);
        buf[len] = '\0';
        bool dup = false;
        for (size_t j = 0; j < *out_count; j++) {
            if (strcmp(terms[j], buf) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        memcpy(terms[*out_count], buf, len + 1);
        (*out_count)++;
    }
}

static size_t count_terms(const char *text) {
    size_t n = 0;
    const char *p = text;
    while (*p) {
        while (*p && !term_ok(*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && term_ok(*p)) p++;
        size_t len = (size_t)(p - start);
        if (len >= HOLA_RAG_MIN_TERM_LEN && len < HOLA_RAG_MAX_TERM_LEN) n++;
    }
    return n;
}

static int postings_append(posting_list_t *pl, uint32_t id) {
    if (pl->count > 0 && pl->ids[pl->count - 1] == id) return 0;
    if (posting_list_reserve(pl, 1) != 0) return -1;
    pl->ids[pl->count++] = id;
    pl->df = (uint32_t)pl->count;
    return 0;
}

static int index_add_terms(hola_rag_index_t *idx, uint32_t num_id, const char *text) {
    const char *p = text;
    while (*p) {
        while (*p && !term_ok(*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && term_ok(*p)) p++;
        size_t len = (size_t)(p - start);
        if (len < HOLA_RAG_MIN_TERM_LEN || len >= HOLA_RAG_MAX_TERM_LEN) continue;
        char term[HOLA_RAG_MAX_TERM_LEN];
        for (size_t j = 0; j < len; j++) term[j] = (char)tolower((unsigned char)start[j]);
        term[len] = '\0';
        posting_list_t *pl = term_table_intern(&idx->terms, term);
        if (!pl) return -1;
        if (postings_append(pl, num_id) != 0) return -1;
    }
    return 0;
}

static void index_remove_entry_terms(hola_rag_index_t *idx, uint32_t num_id) {
    for (size_t i = 0; i < idx->terms.capacity; i++) {
        posting_list_t *pl = &idx->terms.slots[i];
        if (!pl->term) continue;
        size_t w = 0;
        for (size_t j = 0; j < pl->count; j++) {
            if (pl->ids[j] != num_id) {
                pl->ids[w++] = pl->ids[j];
            }
        }
        pl->count = w;
        pl->df = (uint32_t)w;
        if (w == 0) {
            free(pl->term);
            pl->term = NULL;
            free(pl->ids);
            pl->ids = NULL;
            pl->capacity = 0;
            idx->terms.count--;
        }
    }
}

static int entry_reserve(hola_rag_index_t *idx) {
    if (idx->count < idx->capacity) return 0;
    size_t new_cap = idx->capacity ? idx->capacity * 2 : HOLA_RAG_ENTRY_INIT;
    hola_rag_entry_t *p = realloc(idx->entries, new_cap * sizeof(hola_rag_entry_t));
    if (!p) return -1;
    idx->entries = p;
    idx->capacity = new_cap;
    return 0;
}

hola_rag_index_t *hola_rag_index_new(void) {
    hola_rag_index_t *idx = calloc(1, sizeof(*idx));
    if (!idx) return NULL;
    if (term_table_init(&idx->terms) != 0) {
        free(idx);
        return NULL;
    }
    return idx;
}

void hola_rag_index_free(hola_rag_index_t *idx) {
    if (!idx) return;
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->entries[i].id);
        free(idx->entries[i].text);
    }
    free(idx->entries);
    term_table_free(&idx->terms);
    free(idx);
}

hola_rag_status_t hola_rag_add_text(hola_rag_index_t *idx, const char *id, const char *text) {
    if (!idx || !id || !text) return HOLA_RAG_ERR_INVALID;
    if (id[0] == '\0') return HOLA_RAG_ERR_INVALID;
    if (strlen(id) >= HOLA_RAG_MAX_ID_LEN) return HOLA_RAG_ERR_INVALID;
    if (entry_find(idx, id, NULL)) return HOLA_RAG_ERR_DUPLICATE;
    if (entry_reserve(idx) != 0) return HOLA_RAG_ERR_OOM;
    hola_rag_entry_t *e = &idx->entries[idx->count];
    e->id = strdup(id);
    e->text = strdup(text);
    if (!e->id || !e->text) {
        free(e->id);
        free(e->text);
        return HOLA_RAG_ERR_OOM;
    }
    e->source = HOLA_RAG_SOURCE_TEXT;
    e->graph_node_id = 0;
    e->term_count = 0;
    if (index_add_terms(idx, (uint32_t)idx->count, e->text) != 0) {
        index_remove_entry_terms(idx, (uint32_t)idx->count);
        free(e->id);
        free(e->text);
        return HOLA_RAG_ERR_OOM;
    }
    e->term_count = count_terms(e->text);
    idx->count++;
    return HOLA_RAG_OK;
}

static hola_rag_status_t build_node_text(const hola_graph_node_t *node, char **out_text) {
    size_t total = 1;
    if (node->name) total += strlen(node->name) + 1;
    if (node->file) total += strlen(node->file) + 1;
    if (node->sig) total += strlen(node->sig) + 1;
    for (size_t i = 0; i < node->attr_count; i++) {
        if (node->attrs[i].key) total += strlen(node->attrs[i].key) + 1;
        if (node->attrs[i].value) total += strlen(node->attrs[i].value) + 1;
    }
    char *text = malloc(total);
    if (!text) return HOLA_RAG_ERR_OOM;
    size_t off = 0;
    if (node->name) {
        size_t n = strlen(node->name);
        memcpy(text + off, node->name, n);
        off += n;
        text[off++] = '\n';
    }
    if (node->file) {
        size_t n = strlen(node->file);
        memcpy(text + off, node->file, n);
        off += n;
        text[off++] = '\n';
    }
    if (node->sig) {
        size_t n = strlen(node->sig);
        memcpy(text + off, node->sig, n);
        off += n;
        text[off++] = '\n';
    }
    for (size_t i = 0; i < node->attr_count; i++) {
        if (node->attrs[i].key) {
            size_t n = strlen(node->attrs[i].key);
            memcpy(text + off, node->attrs[i].key, n);
            off += n;
            text[off++] = '\n';
        }
        if (node->attrs[i].value) {
            size_t n = strlen(node->attrs[i].value);
            memcpy(text + off, node->attrs[i].value, n);
            off += n;
            text[off++] = '\n';
        }
    }
    text[off] = '\0';
    *out_text = text;
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_add_graph_node(hola_rag_index_t *idx,
                                          const char *id,
                                          const hola_knowledge_graph_t *graph,
                                          unsigned node_id) {
    if (!idx || !id || !graph) return HOLA_RAG_ERR_INVALID;
    hola_graph_node_t *node = hola_graph_get_node((hola_knowledge_graph_t *)graph, node_id);
    if (!node) return HOLA_RAG_ERR_NOT_FOUND;
    if (id[0] == '\0') return HOLA_RAG_ERR_INVALID;
    if (strlen(id) >= HOLA_RAG_MAX_ID_LEN) return HOLA_RAG_ERR_INVALID;
    if (entry_find(idx, id, NULL)) return HOLA_RAG_ERR_DUPLICATE;
    char *text = NULL;
    hola_rag_status_t st = build_node_text(node, &text);
    if (st != HOLA_RAG_OK) return st;
    st = hola_rag_add_text(idx, id, text);
    free(text);
    if (st != HOLA_RAG_OK) return st;
    for (size_t i = 0; i < idx->count; i++) {
        if (strcmp(idx->entries[i].id, id) == 0) {
            idx->entries[i].source = HOLA_RAG_SOURCE_GRAPH_NODE;
            idx->entries[i].graph_node_id = node_id;
            break;
        }
    }
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_get(const hola_rag_index_t *idx, const char *id, hola_rag_entry_t **out_entry) {
    if (!idx || !id || !out_entry) return HOLA_RAG_ERR_INVALID;
    size_t pos = 0;
    if (!entry_find(idx, id, &pos)) return HOLA_RAG_ERR_NOT_FOUND;
    *out_entry = &idx->entries[pos];
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_list_ids(const hola_rag_index_t *idx, char ***out_ids, size_t *out_count) {
    if (!idx || !out_ids || !out_count) return HOLA_RAG_ERR_INVALID;
    *out_ids = NULL;
    *out_count = 0;
    if (idx->count == 0) return HOLA_RAG_OK;
    char **ids = calloc(idx->count, sizeof(char *));
    if (!ids) return HOLA_RAG_ERR_OOM;
    for (size_t i = 0; i < idx->count; i++) {
        const char *eid = idx->entries[i].id;
        ids[i] = eid ? strdup(eid) : NULL;
        if (!ids[i]) {
            for (size_t j = 0; j < i; j++) free(ids[j]);
            free(ids);
            return HOLA_RAG_ERR_OOM;
        }
    }
    qsort(ids, idx->count, sizeof(char *), ptr_cmp);
    *out_ids = ids;
    *out_count = idx->count;
    return HOLA_RAG_OK;
}

void hola_rag_free_id_list(char **ids, size_t count) {
    if (!ids) return;
    for (size_t i = 0; i < count; i++) free(ids[i]);
    free(ids);
}

hola_rag_status_t hola_rag_query(const hola_rag_index_t *idx,
                                 const char *query,
                                 size_t limit,
                                 hola_rag_result_t **out_results,
                                 size_t *out_count) {
    if (!idx || !query || !out_results || !out_count) return HOLA_RAG_ERR_INVALID;
    *out_results = NULL;
    *out_count = 0;
    char terms[HOLA_RAG_QUERY_MAX_TERMS][HOLA_RAG_MAX_TERM_LEN];
    size_t qcount = 0;
    normalize_query(query, terms, HOLA_RAG_QUERY_MAX_TERMS, &qcount);
    if (qcount == 0) return HOLA_RAG_ERR_INVALID;
    if (idx->count == 0) return HOLA_RAG_OK;
    if (limit == 0) limit = HOLA_RAG_DEFAULT_LIMIT;
    unsigned char *seen = calloc(idx->count, 1);
    double *scores = calloc(idx->count, sizeof(double));
    if (!seen || !scores) {
        free(seen);
        free(scores);
        return HOLA_RAG_ERR_OOM;
    }
    size_t ncand = 0;
    for (size_t t = 0; t < qcount; t++) {
        const posting_list_t *pl = term_table_find(&idx->terms, terms[t]);
        if (!pl) continue;
        double idf = log((double)(idx->count + 1) / (double)(pl->df + 1)) + 1.0;
        for (size_t j = 0; j < pl->count; j++) {
            uint32_t pos = pl->ids[j];
            if ((size_t)pos >= idx->count) continue;
            if (!seen[pos]) {
                seen[pos] = 1;
                ncand++;
            }
            scores[pos] += idf;
        }
    }
    if (ncand == 0) {
        free(seen);
        free(scores);
        return HOLA_RAG_OK;
    }
    hola_rag_result_t *results = calloc(ncand, sizeof(hola_rag_result_t));
    if (!results) {
        free(seen);
        free(scores);
        return HOLA_RAG_ERR_OOM;
    }
    size_t n = 0;
    for (size_t i = 0; i < idx->count; i++) {
        if (!seen[i]) continue;
        double tf_bonus = 0.0;
        for (size_t t = 0; t < qcount; t++) {
            const char *p = idx->entries[i].text;
            size_t tlen = strlen(terms[t]);
            while ((p = strstr(p, terms[t])) != NULL) {
                char before = (p == idx->entries[i].text) ? ' ' : *(p - 1);
                char after = *(p + tlen);
                if (!term_ok(before) && !term_ok(after)) tf_bonus += 1.0;
                p += tlen;
            }
        }
        results[n].id = idx->entries[i].id ? strdup(idx->entries[i].id) : NULL;
        if (!results[n].id) {
            results_free_partial(results, n);
            free(seen);
            free(scores);
            return HOLA_RAG_ERR_OOM;
        }
        results[n].score = scores[i] + tf_bonus * 0.001;
        results[n].entry = &idx->entries[i];
        n++;
    }
    free(seen);
    free(scores);
    qsort(results, n, sizeof(hola_rag_result_t), result_cmp);
    if (n > limit) {
        for (size_t i = limit; i < n; i++) free(results[i].id);
        n = limit;
    }
    *out_results = results;
    *out_count = n;
    return HOLA_RAG_OK;
}

void hola_rag_free_results(hola_rag_result_t *results, size_t count) {
    if (!results) return;
    for (size_t i = 0; i < count; i++) free(results[i].id);
    free(results);
}

static hola_rag_status_t rag_deserialize(const unsigned char *buf, size_t size, hola_rag_index_t **out_index);

typedef struct {
    FILE *f;
    uint32_t crc;
} rag_writer_t;

static hola_rag_status_t w_bytes(rag_writer_t *w, const void *data, size_t len) {
    if (len > 0 && fwrite(data, 1, len, w->f) != len) return HOLA_RAG_ERR_IO;
    w->crc = crc32_update(w->crc, data, len);
    return HOLA_RAG_OK;
}

static hola_rag_status_t w_u32le(rag_writer_t *w, uint32_t v) {
    unsigned char b[4];
    b[0] = (unsigned char)(v & 0xffu);
    b[1] = (unsigned char)((v >> 8) & 0xffu);
    b[2] = (unsigned char)((v >> 16) & 0xffu);
    b[3] = (unsigned char)((v >> 24) & 0xffu);
    return w_bytes(w, b, 4);
}

static hola_rag_status_t w_str(rag_writer_t *w, const char *s) {
    size_t len = strlen(s);
    if (len > HOLA_RAG_MAX_STR) return HOLA_RAG_ERR_LIMIT;
    hola_rag_status_t st = w_u32le(w, (uint32_t)len);
    if (st != HOLA_RAG_OK) return st;
    return w_bytes(w, s, len);
}

typedef struct {
    const unsigned char *buf;
    size_t size;
    size_t off;
} rag_reader_t;

static hola_rag_status_t r_bytes(rag_reader_t *r, void *out, size_t len) {
    if (len > r->size - r->off) return HOLA_RAG_ERR_TRUNCATED;
    if (len > 0) memcpy(out, r->buf + r->off, len);
    r->off += len;
    return HOLA_RAG_OK;
}

static hola_rag_status_t r_u32le(rag_reader_t *r, uint32_t *out) {
    unsigned char b[4];
    hola_rag_status_t st = r_bytes(r, b, 4);
    if (st != HOLA_RAG_OK) return st;
    *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return HOLA_RAG_OK;
}

static hola_rag_status_t r_str(rag_reader_t *r, char **out) {
    uint32_t len = 0;
    hola_rag_status_t st = r_u32le(r, &len);
    if (st != HOLA_RAG_OK) return st;
    if (len >= HOLA_RAG_MAX_STR) return HOLA_RAG_ERR_CORRUPT;
    char *buf = malloc((size_t)len + 1);
    if (!buf) return HOLA_RAG_ERR_OOM;
    st = r_bytes(r, buf, len);
    if (st != HOLA_RAG_OK) {
        free(buf);
        return st;
    }
    buf[len] = '\0';
    *out = buf;
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_save(const hola_rag_index_t *idx, const char *path) {
    if (!idx || !path || !*path) return HOLA_RAG_ERR_INVALID;
    size_t plen = strlen(path);
    char *tmp = malloc(plen + sizeof(HOLA_RAG_TMP_SUFFIX));
    if (!tmp) return HOLA_RAG_ERR_OOM;
    snprintf(tmp, plen + sizeof(HOLA_RAG_TMP_SUFFIX), "%s%s", path, HOLA_RAG_TMP_SUFFIX);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(tmp);
        return HOLA_RAG_ERR_IO;
    }
    rag_writer_t w;
    w.f = f;
    w.crc = 0;
    hola_rag_status_t st = w_bytes(&w, HOLA_RAG_MAGIC, 4);
    if (st == HOLA_RAG_OK) st = w_u32le(&w, HOLA_RAG_FORMAT_VERSION);
    if (st == HOLA_RAG_OK) st = w_u32le(&w, (uint32_t)idx->count);
    for (size_t i = 0; st == HOLA_RAG_OK && i < idx->count; i++) {
        const hola_rag_entry_t *e = &idx->entries[i];
        st = w_str(&w, e->id);
        if (st == HOLA_RAG_OK) st = w_str(&w, e->text ? e->text : "");
        if (st == HOLA_RAG_OK) st = w_u32le(&w, (uint32_t)e->source);
        if (st == HOLA_RAG_OK) st = w_u32le(&w, e->graph_node_id);
        if (st == HOLA_RAG_OK) st = w_u32le(&w, (uint32_t)e->term_count);
    }
    if (st == HOLA_RAG_OK) st = w_u32le(&w, w.crc);
    if (fclose(f) != 0 && st == HOLA_RAG_OK) st = HOLA_RAG_ERR_IO;
    if (st != HOLA_RAG_OK) {
        remove(tmp);
        free(tmp);
        return st;
    }
    if (rename(tmp, path) != 0) {
        remove(tmp);
        free(tmp);
        return HOLA_RAG_ERR_IO;
    }
    free(tmp);
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_load(hola_rag_index_t **out_index, const char *path) {
    if (!out_index || !path || !*path) return HOLA_RAG_ERR_INVALID;
    *out_index = NULL;
    size_t size = 0;
    unsigned char *buf = (unsigned char *)hola_read_file(path, 0, &size);
    if (!buf) return HOLA_RAG_ERR_IO;
    hola_rag_index_t *idx = NULL;
    hola_rag_status_t st = rag_deserialize(buf, size, &idx);
    free(buf);
    if (st != HOLA_RAG_OK) return st;
    *out_index = idx;
    return HOLA_RAG_OK;
}

static hola_rag_status_t rag_deserialize(const unsigned char *buf, size_t size, hola_rag_index_t **out_index) {
    if (size < 4) return HOLA_RAG_ERR_TRUNCATED;
    if (memcmp(buf, HOLA_RAG_MAGIC, 4) != 0) return HOLA_RAG_ERR_BAD_MAGIC;
    if (size < 8) return HOLA_RAG_ERR_TRUNCATED;
    rag_reader_t r;
    r.buf = buf;
    r.size = size;
    r.off = 4;
    uint32_t version = 0;
    hola_rag_status_t st = r_u32le(&r, &version);
    if (st != HOLA_RAG_OK) return st;
    if (version != HOLA_RAG_FORMAT_VERSION) return HOLA_RAG_ERR_BAD_VERSION;
    if (size < 12) return HOLA_RAG_ERR_TRUNCATED;
    uint32_t count = 0;
    st = r_u32le(&r, &count);
    if (st != HOLA_RAG_OK) return st;
    if (count > HOLA_RAG_MAX_ENTRIES) return HOLA_RAG_ERR_CORRUPT;
    if (size < 16) return HOLA_RAG_ERR_TRUNCATED;
    hola_rag_index_t *idx = hola_rag_index_new();
    if (!idx) return HOLA_RAG_ERR_OOM;
    for (uint32_t i = 0; i < count; i++) {
        char *id = NULL;
        char *text = NULL;
        uint32_t source = 0;
        uint32_t node_id = 0;
        uint32_t term_count = 0;
        st = r_str(&r, &id);
        if (st == HOLA_RAG_OK) st = r_str(&r, &text);
        if (st == HOLA_RAG_OK) st = r_u32le(&r, &source);
        if (st == HOLA_RAG_OK) st = r_u32le(&r, &node_id);
        if (st == HOLA_RAG_OK) st = r_u32le(&r, &term_count);
        if (st != HOLA_RAG_OK) {
            free(id);
            free(text);
            hola_rag_index_free(idx);
            return st;
        }
        if (id[0] == '\0' || strlen(id) >= HOLA_RAG_MAX_ID_LEN ||
            (source != (uint32_t)HOLA_RAG_SOURCE_TEXT &&
             source != (uint32_t)HOLA_RAG_SOURCE_GRAPH_NODE)) {
            free(id);
            free(text);
            hola_rag_index_free(idx);
            return HOLA_RAG_ERR_CORRUPT;
        }
        if (entry_find(idx, id, NULL)) {
            free(id);
            free(text);
            hola_rag_index_free(idx);
            return HOLA_RAG_ERR_CORRUPT;
        }
        if (entry_reserve(idx) != 0) {
            free(id);
            free(text);
            hola_rag_index_free(idx);
            return HOLA_RAG_ERR_OOM;
        }
        hola_rag_entry_t *e = &idx->entries[idx->count];
        e->id = id;
        e->text = text;
        e->source = (hola_rag_source_t)source;
        e->graph_node_id = node_id;
        e->term_count = term_count;
        if (index_add_terms(idx, (uint32_t)idx->count, e->text) != 0) {
            index_remove_entry_terms(idx, (uint32_t)idx->count);
            free(e->id);
            free(e->text);
            hola_rag_index_free(idx);
            return HOLA_RAG_ERR_OOM;
        }
        idx->count++;
    }
    uint32_t stored_crc = 0;
    st = r_u32le(&r, &stored_crc);
    if (st != HOLA_RAG_OK) {
        hola_rag_index_free(idx);
        return st;
    }
    if (crc32_update(0, buf, size - 4) != stored_crc) {
        hola_rag_index_free(idx);
        return HOLA_RAG_ERR_CORRUPT;
    }
    *out_index = idx;
    return HOLA_RAG_OK;
}

static size_t entry_slot(const hola_rag_index_t *idx, const char *id) {
    for (size_t i = 0; i < idx->count; i++) {
        if (strcmp(idx->entries[i].id, id) == 0) return i;
    }
    return SIZE_MAX;
}

hola_rag_status_t hola_rag_update_text(hola_rag_index_t *idx, const char *id, const char *text) {
    if (!idx || !id || !text) return HOLA_RAG_ERR_INVALID;
    size_t pos = entry_slot(idx, id);
    if (pos == SIZE_MAX) return HOLA_RAG_ERR_NOT_FOUND;
    if (text[0] == '\0') return HOLA_RAG_ERR_INVALID;
    if (strlen(text) > HOLA_RAG_MAX_STR) return HOLA_RAG_ERR_LIMIT;
    term_table_t *t = &idx->terms;
    for (size_t i = 0; i < t->capacity; i++) {
        posting_list_t *pl = &t->slots[i];
        if (!pl->term) continue;
        size_t w2 = 0;
        for (size_t j = 0; j < pl->count; j++) {
            if (pl->ids[j] != pos) pl->ids[w2++] = pl->ids[j];
        }
        pl->count = w2;
        pl->df = (uint32_t)w2;
        if (w2 == 0) {
            free(pl->term);
            pl->term = NULL;
            free(pl->ids);
            pl->ids = NULL;
            pl->capacity = 0;
            t->count--;
        }
    }
    if (index_add_terms(idx, (uint32_t)pos, text) != 0) {
        index_remove_entry_terms(idx, (uint32_t)pos);
        return HOLA_RAG_ERR_OOM;
    }
    char *nt = strdup(text);
    if (!nt) {
        index_remove_entry_terms(idx, (uint32_t)pos);
        return HOLA_RAG_ERR_OOM;
    }
    free(idx->entries[pos].text);
    idx->entries[pos].text = nt;
    idx->entries[pos].term_count = count_terms(text);
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_update_graph_node(hola_rag_index_t *idx,
                                             const char *id,
                                             const hola_knowledge_graph_t *graph,
                                             unsigned node_id) {
    if (!idx || !id || !graph) return HOLA_RAG_ERR_INVALID;
    hola_graph_node_t *node = hola_graph_get_node((hola_knowledge_graph_t *)graph, node_id);
    if (!node) return HOLA_RAG_ERR_NOT_FOUND;
    size_t pos = entry_slot(idx, id);
    if (pos == SIZE_MAX) return HOLA_RAG_ERR_NOT_FOUND;
    char *text = NULL;
    hola_rag_status_t st = build_node_text(node, &text);
    if (st != HOLA_RAG_OK) return st;
    st = hola_rag_update_text(idx, id, text);
    free(text);
    return st;
}

hola_rag_status_t hola_rag_delete(hola_rag_index_t *idx, const char *id) {
    if (!idx || !id) return HOLA_RAG_ERR_INVALID;
    size_t pos = entry_slot(idx, id);
    if (pos == SIZE_MAX) return HOLA_RAG_ERR_NOT_FOUND;
    index_remove_entry_terms(idx, (uint32_t)pos);
    free(idx->entries[pos].id);
    free(idx->entries[pos].text);
    if (pos < idx->count - 1) {
        memmove(&idx->entries[pos], &idx->entries[pos + 1],
                (idx->count - pos - 1) * sizeof(hola_rag_entry_t));
    }
    idx->count--;
    for (size_t i = 0; i < idx->terms.capacity; i++) {
        posting_list_t *pl = &idx->terms.slots[i];
        if (!pl->term) continue;
        for (size_t j = 0; j < pl->count; j++) {
            if (pl->ids[j] > pos) pl->ids[j]--;
        }
    }
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_entry_count(const hola_rag_index_t *idx, size_t *out_count) {
    if (!idx || !out_count) return HOLA_RAG_ERR_INVALID;
    *out_count = idx->count;
    return HOLA_RAG_OK;
}

hola_rag_status_t hola_rag_stats(const hola_rag_index_t *idx,
                                 size_t *out_entry_count,
                                 size_t *out_unique_terms,
                                 size_t *out_total_postings) {
    if (!idx || !out_entry_count || !out_unique_terms || !out_total_postings) return HOLA_RAG_ERR_INVALID;
    *out_entry_count = idx->count;
    *out_unique_terms = idx->terms.count;
    size_t total = 0;
    for (size_t i = 0; i < idx->terms.capacity; i++) {
        if (idx->terms.slots[i].term) total += idx->terms.slots[i].count;
    }
    *out_total_postings = total;
    return HOLA_RAG_OK;
}

const char *hola_rag_status_str(hola_rag_status_t status) {
    switch (status) {
    case HOLA_RAG_OK: return "ok";
    case HOLA_RAG_ERR_INVALID: return "invalid argument";
    case HOLA_RAG_ERR_NOT_FOUND: return "not found";
    case HOLA_RAG_ERR_DUPLICATE: return "duplicate id";
    case HOLA_RAG_ERR_OOM: return "out of memory";
    case HOLA_RAG_ERR_IO: return "i/o error";
    case HOLA_RAG_ERR_BAD_MAGIC: return "bad magic";
    case HOLA_RAG_ERR_BAD_VERSION: return "bad version";
    case HOLA_RAG_ERR_TRUNCATED: return "truncated";
    case HOLA_RAG_ERR_CORRUPT: return "corrupt";
    case HOLA_RAG_ERR_LIMIT: return "limit exceeded";
    default: return "unknown status";
    }
}
