/*
 * rag_optimizer.c — Token-budgeted RAG context selection.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later.
 */

#include "hola/rag_optimizer.h"
#include "hola/token_estimator.h"
#include "hola/strbuf.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAG_OPT_MAX_TERMS 128u
#define RAG_OPT_TERM_LEN 64u
#define RAG_OPT_SECTION "\xC2\xA7retrieval\n"

static int is_term_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static size_t collect_terms(const char *text,
                            char terms[][RAG_OPT_TERM_LEN],
                            size_t max_terms) {
    size_t count = 0;
    const char *p = text;
    if (!text) return 0;
    while (*p && count < max_terms) {
        while (*p && !is_term_char(*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && is_term_char(*p)) p++;
        size_t len = (size_t)(p - start);
        if (len < 2 || len >= RAG_OPT_TERM_LEN) continue;
        char term[RAG_OPT_TERM_LEN];
        for (size_t i = 0; i < len; i++)
            term[i] = (char)tolower((unsigned char)start[i]);
        term[len] = '\0';
        int dup = 0;
        for (size_t i = 0; i < count; i++) {
            if (strcmp(terms[i], term) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) memcpy(terms[count++], term, len + 1);
    }
    return count;
}

static const char *find_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return NULL;
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t i = 0;
        while (i < nlen && h[i] &&
               tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen) return h;
    }
    return NULL;
}

static int contains_term_ci(const char *text, const char *term) {
    size_t len = strlen(term);
    const char *p = text;
    while ((p = find_ci(p, term)) != NULL) {
        char before = p == text ? ' ' : p[-1];
        char after = p[len];
        if (!is_term_char(before) && !is_term_char(after)) return 1;
        p++;
    }
    return 0;
}

static double token_overlap(const char *candidate, const char *selected) {
    char terms[RAG_OPT_MAX_TERMS][RAG_OPT_TERM_LEN];
    size_t n = collect_terms(candidate, terms, RAG_OPT_MAX_TERMS);
    if (n == 0 || !selected || !*selected) return 0.0;
    size_t overlap = 0;
    for (size_t i = 0; i < n; i++) {
        if (contains_term_ci(selected, terms[i])) overlap++;
    }
    return (double)overlap / (double)n;
}

static const char *first_query_match(const char *text, const char *query) {
    char terms[64][RAG_OPT_TERM_LEN];
    size_t count = collect_terms(query, terms, 64);
    const char *best = NULL;
    for (size_t i = 0; i < count; i++) {
        const char *p = find_ci(text, terms[i]);
        if (p && (!best || p < best)) best = p;
    }
    return best;
}

static char *make_excerpt(const char *text, const char *query, unsigned token_budget) {
    if (!text) return strdup("");
    size_t len = strlen(text);
    size_t max_chars = (size_t)token_budget * HOLA_CHARS_PER_TOKEN;
    if (max_chars == 0) return strdup("");
    if (len <= max_chars) return strdup(text);

    const char *match = first_query_match(text, query);
    size_t match_pos = match ? (size_t)(match - text) : 0;
    size_t before = max_chars / 3;
    size_t start = match_pos > before ? match_pos - before : 0;
    if (start + max_chars > len) start = len - max_chars;
    size_t end = start + max_chars;

    if (start > 0) {
        while (start < end && !isspace((unsigned char)text[start])) start++;
        while (start < end && isspace((unsigned char)text[start])) start++;
    }
    if (end < len) {
        while (end > start && !isspace((unsigned char)text[end - 1])) end--;
    }
    if (end <= start) {
        start = match_pos > before ? match_pos - before : 0;
        end = start + max_chars;
        if (end > len) end = len;
    }

    int prefix = start > 0;
    int suffix = end < len;
    size_t out_len = (end - start) + (prefix ? 4u : 0u) + (suffix ? 4u : 0u);
    char *out = malloc(out_len + 1);
    if (!out) return NULL;
    size_t off = 0;
    if (prefix) {
        memcpy(out + off, "... ", 4);
        off += 4;
    }
    memcpy(out + off, text + start, end - start);
    off += end - start;
    if (suffix) {
        memcpy(out + off, " ...", 4);
        off += 4;
    }
    out[off] = '\0';
    return out;
}

hola_rag_optimize_options_t hola_rag_optimize_options_default(void) {
    hola_rag_optimize_options_t o;
    o.candidate_limit = 16;
    o.max_results = 5;
    o.token_budget = 1000;
    o.per_result_token_budget = 320;
    o.min_score = 0.0;
    o.max_overlap = 0.80;
    o.include_ids = true;
    return o;
}

hola_rag_status_t hola_rag_query_compact(
    const hola_rag_index_t *index,
    const char *query,
    const hola_rag_optimize_options_t *options,
    char **out_context,
    hola_rag_optimize_stats_t *out_stats) {
    if (!index || !query || !out_context) return HOLA_RAG_ERR_INVALID;
    *out_context = NULL;
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));

    hola_rag_optimize_options_t opt = options ? *options : hola_rag_optimize_options_default();
    if (opt.candidate_limit == 0) opt.candidate_limit = 16;
    if (opt.max_results == 0) opt.max_results = 5;
    if (opt.token_budget == 0) opt.token_budget = 1000;
    if (opt.per_result_token_budget == 0) opt.per_result_token_budget = 320;
    if (opt.max_overlap < 0.0 || opt.max_overlap > 1.0) return HOLA_RAG_ERR_INVALID;

    hola_rag_result_t *results = NULL;
    size_t result_count = 0;
    hola_rag_status_t st = hola_rag_query(index, query, opt.candidate_limit,
                                          &results, &result_count);
    if (st != HOLA_RAG_OK) return st;
    if (out_stats) out_stats->candidates = result_count;

    hola_sb_t out;
    hola_sb_init(&out);

    unsigned section_tokens = hola_estimate_tokens(RAG_OPT_SECTION);
    if (section_tokens <= opt.token_budget && result_count > 0) {
        if (hola_sb_add(&out, RAG_OPT_SECTION) != 0) {
            hola_sb_free(&out);
            hola_rag_free_results(results, result_count);
            return HOLA_RAG_ERR_OOM;
        }
    }

    char **selected = calloc(opt.max_results, sizeof(char *));
    if (!selected) {
        hola_sb_free(&out);
        hola_rag_free_results(results, result_count);
        return HOLA_RAG_ERR_OOM;
    }

    size_t selected_count = 0;
    unsigned raw_tokens = 0;
    for (size_t i = 0; i < result_count; i++) {
        hola_rag_result_t *r = &results[i];
        if (!r->entry || !r->entry->text || r->score < opt.min_score) continue;
        raw_tokens += hola_estimate_tokens(r->entry->text);
        if (selected_count >= opt.max_results) continue;

        int too_similar = 0;
        for (size_t j = 0; j < selected_count; j++) {
            if (token_overlap(r->entry->text, selected[j]) > opt.max_overlap) {
                too_similar = 1;
                break;
            }
        }
        if (too_similar) continue;

        unsigned used = hola_estimate_tokens(out.data ? out.data : "");
        if (used >= opt.token_budget) break;
        unsigned remaining = opt.token_budget - used;

        char header[512];
        int hn;
        if (opt.include_ids)
            hn = snprintf(header, sizeof(header), "@%s s=%.3f\n", r->id, r->score);
        else
            hn = snprintf(header, sizeof(header), "@ s=%.3f\n", r->score);
        if (hn < 0 || (size_t)hn >= sizeof(header)) continue;
        unsigned header_tokens = hola_estimate_tokens(header) + 1;
        if (header_tokens >= remaining) break;

        unsigned excerpt_budget = opt.per_result_token_budget;
        unsigned room_for_excerpt = remaining - header_tokens;
        if (excerpt_budget > room_for_excerpt) excerpt_budget = room_for_excerpt;
        char *excerpt = make_excerpt(r->entry->text, query, excerpt_budget);
        if (!excerpt) {
            st = HOLA_RAG_ERR_OOM;
            break;
        }

        for (;;) {
            size_t block_chars = (size_t)hn + strlen(excerpt) + 1;
            char *block = malloc(block_chars + 1);
            if (!block) {
                free(excerpt);
                excerpt = NULL;
                st = HOLA_RAG_ERR_OOM;
                break;
            }
            snprintf(block, block_chars + 1, "%s%s\n", header, excerpt);
            unsigned block_tokens = hola_estimate_tokens(block);
            free(block);
            if (block_tokens <= remaining) break;
            size_t elen = strlen(excerpt);
            if (elen <= 16) {
                free(excerpt);
                excerpt = NULL;
                break;
            }
            excerpt[elen - 16] = '\0';
        }
        if (st != HOLA_RAG_OK) break;
        if (!excerpt || !*excerpt) {
            free(excerpt);
            continue;
        }

        if (hola_sb_add(&out, header) != 0 ||
            hola_sb_add(&out, excerpt) != 0 ||
            hola_sb_add(&out, "\n") != 0) {
            free(excerpt);
            st = HOLA_RAG_ERR_OOM;
            break;
        }
        selected[selected_count++] = excerpt;
    }

    if (st == HOLA_RAG_OK && selected_count == 0) {
        out.len = 0;
        if (out.data) out.data[0] = '\0';
    }

    unsigned output_tokens = hola_estimate_tokens(out.data ? out.data : "");
    if (out_stats) {
        out_stats->selected = selected_count;
        out_stats->raw_tokens = raw_tokens;
        out_stats->output_tokens = output_tokens;
        out_stats->saved_tokens = raw_tokens > output_tokens ? raw_tokens - output_tokens : 0;
    }

    for (size_t i = 0; i < selected_count; i++) free(selected[i]);
    free(selected);
    hola_rag_free_results(results, result_count);

    if (st != HOLA_RAG_OK) {
        hola_sb_free(&out);
        return st;
    }
    char *ctx = hola_sb_take(&out);
    if (!ctx) return HOLA_RAG_ERR_OOM;
    *out_context = ctx;
    return HOLA_RAG_OK;
}
