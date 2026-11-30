/*
 * hpl_compress.c — Hola Prompt Language (HPL) compression engine.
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
#include "hola/hpl_compress.h"
#include "hola/hpl_scanner.h"
#include "hola/hpl_graph.h"
#include "hola/token_estimator.h"
#include "hola/json_utils.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "hola/fs.h"

static const char SECTION_SIGN[] = "\xC2\xA7";

typedef struct { char *d; size_t len, cap; } cbuf_t;

static void cb_init(cbuf_t *b) {
    b->cap = 1024;
    b->d = malloc(b->cap);
    b->d[0] = '\0';
    b->len = 0;
}
static void cb_ens(cbuf_t *b, size_t e) {
    if (b->len + e + 1 > b->cap) {
        while (b->len + e + 1 > b->cap) b->cap *= 2;
        b->d = realloc(b->d, b->cap);
    }
}
static void cb_ap(cbuf_t *b, const char *t) {
    size_t n = strlen(t);
    cb_ens(b, n);
    memcpy(b->d + b->len, t, n);
    b->len += n;
    b->d[b->len] = '\0';
}
static void cb_apf(cbuf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[1024];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) cb_ap(b, tmp);
}

void hpl_compress_opts_default(hpl_compress_opts_t *opts) {
    if (!opts) return;
    opts->strip_comments = true;
    opts->elide_signatures = true;
    opts->elide_imports = true;
    opts->normalize_whitespace = true;
    opts->apply_dictionary = true;
    opts->max_tokens = 0;
    opts->context_window = 0;
    opts->minimal_mode = false;
}

static void hash8_of(const char *content, char out[9]) {
    unsigned long long h = 1469598103934665603ULL;
    const unsigned char *p = (const unsigned char *)content;
    while (*p) {
        h ^= (unsigned long long)*p++;
        h *= 1099511628211ULL;
    }
    snprintf(out, 9, "%08llx", h & 0xFFFFFFFFULL);
}

static char *maybe_strip_comments(const char *content, const char *path,
                                  const hpl_compress_opts_t *opts) {
    if (!opts->strip_comments) return strdup(content);
    hpl_lang_t lang = hpl_lang_detect(path);
    char *stripped = hpl_strip_comments(content, lang);
    return stripped ? stripped : strdup(content);
}

static char *maybe_apply_dict(const char *content, const hpl_dict_t *dict,
                              const hpl_compress_opts_t *opts) {
    if (!opts->apply_dictionary || !dict) return strdup(content);
    char *applied = hpl_dict_apply(dict, content);
    return applied ? applied : strdup(content);
}

static char *maybe_elide(hola_knowledge_graph_t *graph, const char *content,
                         const char *path, const hpl_compress_opts_t *opts) {
    if (!graph) return strdup(content);
    char *cur = strdup(content);
    if (opts->elide_signatures) {
        char *out = NULL;
        if (hpl_graph_elide_signatures(graph, cur, path, &out) == 1 && out) {
            free(cur);
            cur = out;
        } else {
            free(out);
        }
    }
    if (opts->elide_imports) {
        char *out = NULL;
        if (hpl_graph_elide_imports(graph, cur, path, &out) == 1 && out) {
            free(cur);
            cur = out;
        } else {
            free(out);
        }
    }
    return cur;
}

static char *truncate_head_tail(const char *content, unsigned max_tokens) {
    unsigned cur_tokens = hola_estimate_tokens(content);
    if (cur_tokens <= max_tokens) return strdup(content);
    size_t len = strlen(content);
    double ratio = (double)max_tokens / (double)cur_tokens;
    size_t keep = (size_t)((double)len * ratio);
    if (keep < 16) keep = 16;
    if (keep >= len) return strdup(content);
    size_t head = hola_utf8_sanitize(content, len, keep / 2, HOLA_UTF_FLOOR);
    size_t tail_start = hola_utf8_sanitize(content, len, len - (keep - keep / 2), HOLA_UTF_CEIL);
    cbuf_t b;
    cb_init(&b);
    cb_apf(&b, "%.*s\n[...truncated...]\n%s", (int)head, content, content + tail_start);
    return b.d;
}

char *hpl_compress_files(const hpl_file_ref_t *files,
                        size_t file_count,
                        const hola_knowledge_graph_t *graph,
                        const hpl_dict_t *dict,
                        const hpl_compress_opts_t *opts,
                        hpl_compress_result_t *result) {
    if (!opts) return NULL;
    if (result) {
        result->truncations_applied = 0;
        result->minimal_mode_triggered = false;
        result->tokens_before = 0;
        result->tokens_after = 0;
    }

    cbuf_t b;
    cb_init(&b);
    cb_apf(&b, "%sfiles: count=%zu\n", SECTION_SIGN, file_count);

    unsigned total_tokens = 0;
    for (size_t i = 0; i < file_count; i++) {
        const hpl_file_ref_t *f = &files[i];
        if (!f->path) continue;
        if (opts->minimal_mode && i > 0) break;

        char *content = f->content ? strdup(f->content) : hola_read_file(f->path, 0, NULL);
        if (!content) {
            cb_apf(&b, "## %s [error: unable to read]\n", f->path);
            continue;
        }

        if (result) result->tokens_before += hola_estimate_tokens(content);

        char *work = maybe_elide((hola_knowledge_graph_t *)graph, content,
                                 f->path, opts);
        free(content);
        content = work;

        work = maybe_strip_comments(content, f->path, opts);
        free(content);
        content = work;

        if (opts->normalize_whitespace) {
            work = hpl_normalize_whitespace(content);
            if (work) {
                free(content);
                content = work;
            }
        }

        work = maybe_apply_dict(content, dict, opts);
        free(content);
        content = work;

        char h[9];
        hash8_of(content, h);
        hpl_lang_t lang = hpl_lang_detect(f->path);
        const char *lang_name;
        switch (lang) {
            case HPL_LANG_C: lang_name = "c"; break;
            case HPL_LANG_PYTHON: lang_name = "py"; break;
            case HPL_LANG_SHELL: lang_name = "sh"; break;
            case HPL_LANG_ZSH: lang_name = "zsh"; break;
            case HPL_LANG_MARKDOWN: lang_name = "md"; break;
            case HPL_LANG_JSON: lang_name = "json"; break;
            case HPL_LANG_MAKEFILE: lang_name = "make"; break;
            case HPL_LANG_RUST: lang_name = "rs"; break;
            case HPL_LANG_GO: lang_name = "go"; break;
            case HPL_LANG_JAVASCRIPT: lang_name = "js"; break;
            case HPL_LANG_TYPESCRIPT: lang_name = "ts"; break;
            default: lang_name = ""; break;
        }
        int st = f->start_line > 0 ? f->start_line : 1;
        int ed = f->end_line > 0 ? f->end_line : 0;
        if (ed > 0)
            cb_apf(&b, "## %s [hash=%s] [lines=%d-%d] [lang=%s]\n",
                   f->path, h, st, ed, lang_name);
        else
            cb_apf(&b, "## %s [hash=%s] [lang=%s]\n", f->path, h, lang_name);

        if (opts->max_tokens > 0) {
            char *trunc = truncate_head_tail(content, opts->max_tokens);
            if (trunc) {
                unsigned after = hola_estimate_tokens(trunc);
                unsigned before = hola_estimate_tokens(content);
                if (after < before) {
                    free(content);
                    content = trunc;
                    if (result) result->truncations_applied++;
                } else {
                    free(trunc);
                }
            }
        }

        total_tokens += hola_estimate_tokens(content);
        cb_ap(&b, content);
        size_t cl = strlen(content);
        if (cl > 0 && content[cl - 1] != '\n') cb_ap(&b, "\n");
        free(content);
    }

    if (result) {
        result->tokens_after = total_tokens;
        if (opts->minimal_mode) result->minimal_mode_triggered = true;
    }
    return b.d;
}

static bool line_matches_file(const char *line, const char *basename) {
    if (!line || !basename) return false;
    return strstr(line, basename) != NULL;
}

char *hpl_compress_context(const char *context_text,
                           const hpl_file_ref_t *files,
                           size_t file_count,
                           const hpl_compress_opts_t *opts,
                           hpl_compress_result_t *result) {
    if (!opts) return NULL;
    if (result) {
        result->truncations_applied = 0;
        result->minimal_mode_triggered = false;
        result->tokens_before = 0;
        result->tokens_after = 0;
    }
    if (!context_text || !context_text[0]) return strdup("");

    cbuf_t b;
    cb_init(&b);
    cb_apf(&b, "%scontext\n", SECTION_SIGN);

    if (result) result->tokens_before = hola_estimate_tokens(context_text);

    const char *line = context_text;
    bool first = true;
    while (line && *line) {
        if (!first) cb_ap(&b, "\n");
        first = false;
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[1024];
        size_t cl = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, line, cl);
        buf[cl] = '\0';

        bool cross_ref = false;
        for (size_t i = 0; i < file_count && !cross_ref; i++) {
            if (!files[i].path) continue;
            const char *base = strrchr(files[i].path, '/');
            const char *name = base ? base + 1 : files[i].path;
            if (line_matches_file(buf, name) &&
                strstr(buf, "##") == NULL) {
                cb_apf(&b, "## %s -> see files section", name);
                cross_ref = true;
            }
        }
        if (!cross_ref) cb_ap(&b, buf);

        line = eol ? eol + 1 : NULL;
    }
    cb_ap(&b, "\n");

    char *out = b.d;
    if (opts->normalize_whitespace) {
        char *norm = hpl_normalize_whitespace(out);
        if (norm) { free(out); out = norm; }
    }
    if (opts->apply_dictionary && result) {
        result->tokens_after = hola_estimate_tokens(out);
    }
    if (result && strlen(out) > HPL_CONTEXT_FILE_MAX_CHARS) {
        result->truncations_applied++;
    }
    return out;
}

char *hpl_compress_section(const char *text,
                           const hpl_dict_t *dict,
                           const hpl_compress_opts_t *opts) {
    if (!text) return NULL;
    char *cur = strdup(text);
    if (opts && opts->normalize_whitespace) {
        char *norm = hpl_normalize_whitespace(cur);
        if (norm) { free(cur); cur = norm; }
    }
    if (opts && opts->apply_dictionary && dict) {
        char *applied = hpl_dict_apply(dict, cur);
        if (applied) { free(cur); cur = applied; }
    }
    return cur;
}

int hpl_dedup_files(hpl_file_ref_t *files,
                    size_t *file_count,
                    const char *context_text) {
    if (!files || !file_count || *file_count == 0) return 0;
    (void)context_text;
    int merges = 0;
    size_t n = *file_count;
    for (size_t i = 0; i < n; i++) {
        if (!files[i].path) continue;
        for (size_t j = i + 1; j < n; j++) {
            if (!files[j].path) continue;
            if (strcmp(files[i].path, files[j].path) != 0) continue;
            int i_st = files[i].start_line > 0 ? files[i].start_line : 1;
            int i_ed = files[i].end_line > 0 ? files[i].end_line : i_st;
            int j_st = files[j].start_line > 0 ? files[j].start_line : 1;
            int j_ed = files[j].end_line > 0 ? files[j].end_line : j_st;
            if (j_st <= i_ed && j_ed >= i_st) {
                if (j_st < i_st) files[i].start_line = j_st;
                if (j_ed > i_ed) files[i].end_line = j_ed;
                hpl_file_ref_free(&files[j]);
                for (size_t k = j; k < n - 1; k++)
                    files[k] = files[k + 1];
                n--;
                merges++;
                j--;
            }
        }
    }
    *file_count = n;
    return merges;
}
