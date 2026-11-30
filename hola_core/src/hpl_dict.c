/*
 * hpl_dict.c — Hola Prompt Language (HPL) abbreviation dictionary.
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

#include "hola/hpl_dict.h"

#include <stdlib.h>
#include <string.h>

#define DICT_ABBREV_ALPHABET "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
#define DICT_ABBREV_BASE 36

typedef struct {
    char *text;
    size_t len;
    unsigned freq;
    size_t savings;
} dict_candidate_t;

static int dict_is_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int dict_candidate_cmp(const void *a, const void *b) {
    const dict_candidate_t *ca = a;
    const dict_candidate_t *cb = b;
    if (ca->savings != cb->savings)
        return (cb->savings > ca->savings) ? 1 : -1;
    return strcmp(ca->text, cb->text);
}

static void dict_assign_abbrev(hpl_dict_t *dict, size_t idx) {
    static const char alphabet[] = DICT_ABBREV_ALPHABET;
    char buf[4];

    if (idx < DICT_ABBREV_BASE * DICT_ABBREV_BASE) {
        buf[0] = alphabet[idx / DICT_ABBREV_BASE];
        buf[1] = alphabet[idx % DICT_ABBREV_BASE];
        buf[2] = '\0';
    } else {
        size_t rest = idx - DICT_ABBREV_BASE * DICT_ABBREV_BASE;
        buf[0] = alphabet[rest / (DICT_ABBREV_BASE * DICT_ABBREV_BASE)];
        rest %= DICT_ABBREV_BASE * DICT_ABBREV_BASE;
        buf[1] = alphabet[rest / DICT_ABBREV_BASE];
        buf[2] = alphabet[rest % DICT_ABBREV_BASE];
        buf[3] = '\0';
    }
    memcpy(dict->entries[idx].abbrev, buf, sizeof(dict->entries[idx].abbrev));
}

void hpl_dict_init(hpl_dict_t *dict) {
    if (!dict) return;
    memset(dict, 0, sizeof(*dict));
}

void hpl_dict_free(hpl_dict_t *dict) {
    if (!dict) return;
    for (size_t i = 0; i < dict->count; i++) {
        free(dict->entries[i].full);
        dict->entries[i].full = NULL;
    }
    dict->count = 0;
}

int hpl_dict_build(hpl_dict_t *dict, const char *const *texts, size_t text_count) {
    dict_candidate_t *cands = NULL;
    size_t cand_count = 0;
    size_t cand_cap = 0;

    if (!dict) return -1;
    hpl_dict_free(dict);
    if (!texts || text_count == 0) return 0;

    for (size_t t = 0; t < text_count; t++) {
        const char *text = texts[t];
        if (!text) continue;
        size_t len = strlen(text);
        size_t i = 0;
        while (i < len) {
            while (i < len && !dict_is_word_char(text[i])) i++;
            size_t start = i;
            while (i < len && dict_is_word_char(text[i])) i++;
            size_t wlen = i - start;
            if (wlen < HPL_DICT_MIN_LEN) continue;

            size_t c;
            int found = 0;
            for (c = 0; c < cand_count; c++) {
                if (cands[c].len == wlen &&
                    memcmp(cands[c].text, text + start, wlen) == 0) {
                    cands[c].freq++;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                if (cand_count == cand_cap) {
                    size_t newcap = cand_cap ? cand_cap * 2 : 64;
                    dict_candidate_t *nc =
                        realloc(cands, newcap * sizeof(dict_candidate_t));
                    if (!nc) goto oom;
                    cands = nc;
                    cand_cap = newcap;
                }
                cands[cand_count].text = strndup(text + start, wlen);
                if (!cands[cand_count].text) goto oom;
                cands[cand_count].len = wlen;
                cands[cand_count].freq = 1;
                cand_count++;
            }
        }
    }

    {
        size_t kept = 0;
        for (size_t c = 0; c < cand_count; c++) {
            cands[c].savings = (cands[c].len - 3) * cands[c].freq;
        }
        if (cand_count > 0)
            qsort(cands, cand_count, sizeof(dict_candidate_t), dict_candidate_cmp);
        for (size_t c = 0; c < cand_count && kept < HPL_DICT_MAX_ENTRIES; c++) {
            if (cands[c].freq < HPL_DICT_MIN_FREQ) continue;
            if (cands[c].savings == 0) continue;
            dict->entries[kept].full = strdup(cands[c].text);
            if (!dict->entries[kept].full) goto oom;
            dict->entries[kept].frequency = cands[c].freq;
            dict->entries[kept].savings = cands[c].savings;
            kept++;
            dict->count = kept;
        }
        for (size_t j = 0; j < kept; j++) dict_assign_abbrev(dict, j);
    }

    for (size_t c = 0; c < cand_count; c++) free(cands[c].text);
    free(cands);
    return 0;

oom:
    for (size_t c = 0; c < cand_count; c++) free(cands[c].text);
    free(cands);
    hpl_dict_free(dict);
    return -1;
}

char *hpl_dict_emit(const hpl_dict_t *dict) {
    size_t cap = 64;
    size_t len = 0;
    char *out;

    if (!dict) return NULL;
    if (dict->count == 0) return strdup("");

    out = malloc(cap);
    if (!out) return NULL;

    for (size_t i = 0; i < dict->count; i++) {
        const char *a = dict->entries[i].abbrev;
        const char *f = dict->entries[i].full;
        while (*a) {
            if (len + 1 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[len++] = *a++;
        }
        while (len + 4 >= cap) {
            char *n = realloc(out, cap * 2);
            if (!n) { free(out); return NULL; }
            out = n;
            cap *= 2;
        }
        out[len++] = ' ';
        out[len++] = '=';
        out[len++] = ' ';
        while (*f) {
            if (len + 1 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[len++] = *f++;
        }
        if (len + 1 >= cap) {
            char *n = realloc(out, cap * 2);
            if (!n) { free(out); return NULL; }
            out = n;
            cap *= 2;
        }
        out[len++] = '\n';
    }
    out[len] = '\0';
    return out;
}

char *hpl_dict_apply(const hpl_dict_t *dict, const char *text) {
    size_t len;
    char *out;
    size_t out_len = 0;
    size_t cap;
    size_t pos = 0;

    if (!dict || !text) return NULL;
    len = strlen(text);
    cap = len + 1;
    out = malloc(cap);
    if (!out) return NULL;

    while (pos < len) {
        size_t best_match = 0;
        size_t best_idx = 0;
        for (size_t i = 0; i < dict->count; i++) {
            size_t full_len = strlen(dict->entries[i].full);
            if (full_len > best_match &&
                strncmp(text + pos, dict->entries[i].full, full_len) == 0) {
                best_match = full_len;
                best_idx = i;
            }
        }
        if (best_match > 0) {
            const char *ab = dict->entries[best_idx].abbrev;
            if (out_len + 2 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[out_len++] = '$';
            while (*ab) {
                if (out_len + 2 >= cap) {
                    char *n = realloc(out, cap * 2);
                    if (!n) { free(out); return NULL; }
                    out = n;
                    cap *= 2;
                }
                out[out_len++] = *ab++;
            }
            pos += best_match;
        } else {
            if (out_len + 2 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[out_len++] = text[pos];
            pos++;
        }
    }
    out[out_len] = '\0';
    return out;
}

const hpl_dict_entry_t *hpl_dict_lookup(const hpl_dict_t *dict, const char *abbrev) {
    if (!dict || !abbrev) return NULL;
    for (size_t i = 0; i < dict->count; i++) {
        if (strcmp(dict->entries[i].abbrev, abbrev) == 0)
            return &dict->entries[i];
    }
    return NULL;
}

char *hpl_dict_resolve(const hpl_dict_t *dict, const char *text) {
    size_t len;
    char *out;
    size_t out_len = 0;
    size_t cap;
    size_t pos = 0;

    if (!dict || !text) return NULL;
    len = strlen(text);
    cap = len + 1;
    out = malloc(cap);
    if (!out) return NULL;

    while (pos < len) {
        if (text[pos] == '$' && pos + 1 < len) {
            int matched = 0;
            for (size_t i = 0; i < dict->count; i++) {
                const char *ab = dict->entries[i].abbrev;
                size_t ab_len = strlen(ab);
                if (strncmp(text + pos + 1, ab, ab_len) == 0) {
                    const char *f = dict->entries[i].full;
                    while (*f) {
                        if (out_len + 2 >= cap) {
                            char *n = realloc(out, cap * 2);
                            if (!n) { free(out); return NULL; }
                            out = n;
                            cap *= 2;
                        }
                        out[out_len++] = *f++;
                    }
                    pos += 1 + ab_len;
                    matched = 1;
                    break;
                }
            }
            if (!matched) {
                if (out_len + 2 >= cap) {
                    char *n = realloc(out, cap * 2);
                    if (!n) { free(out); return NULL; }
                    out = n;
                    cap *= 2;
                }
                out[out_len++] = text[pos];
                pos++;
            }
        } else {
            if (out_len + 2 >= cap) {
                char *n = realloc(out, cap * 2);
                if (!n) { free(out); return NULL; }
                out = n;
                cap *= 2;
            }
            out[out_len++] = text[pos];
            pos++;
        }
    }
    out[out_len] = '\0';
    return out;
}