/*
 * hpl_scanner.c — Hola Prompt Language (HPL) content scanner.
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

#include "hola/hpl_scanner.h"
#include <ctype.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

hpl_lang_t hpl_lang_detect(const char *path) {
    if (!path) return HPL_LANG_UNKNOWN;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *ext = strrchr(base, '.');
    if (ext) {
        if (!strcmp(ext, ".c") || !strcmp(ext, ".h")) return HPL_LANG_C;
        if (!strcmp(ext, ".py")) return HPL_LANG_PYTHON;
        if (!strcmp(ext, ".sh")) return HPL_LANG_SHELL;
        if (!strcmp(ext, ".zsh")) return HPL_LANG_ZSH;
        if (!strcmp(ext, ".md")) return HPL_LANG_MARKDOWN;
        if (!strcmp(ext, ".json")) return HPL_LANG_JSON;
        if (!strcmp(ext, ".rs")) return HPL_LANG_RUST;
        if (!strcmp(ext, ".go")) return HPL_LANG_GO;
        if (!strcmp(ext, ".js")) return HPL_LANG_JAVASCRIPT;
        if (!strcmp(ext, ".ts")) return HPL_LANG_TYPESCRIPT;
        return HPL_LANG_UNKNOWN;
    }
    if (!strcmp(base, "Makefile") || !strcmp(base, "makefile") ||
        !strcmp(base, "GNUmakefile")) return HPL_LANG_MAKEFILE;
    return HPL_LANG_UNKNOWN;
}

char *hpl_strip_yaml_frontmatter(const char *content) {
    if (!content) return strdup("");
    if (strncmp(content, "---\n", 4) != 0) return strdup(content);
    const char *p = content + 4;
    while (*p) {
        if (p[0] == '\n' && p[1] == '-' && p[2] == '-' && p[3] == '-') {
            const char *rest = p + 4;
            while (*rest == '\n' || *rest == '\r') rest++;
            return strdup(rest);
        }
        p = strchr(p + 1, '\n');
        if (!p) break;
    }
    return strdup(content);
}

char *hpl_normalize_whitespace(const char *content) {
    if (!content) return strdup("");
    size_t len = strlen(content);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    const char *r = content;
    char *w = out;
    while (*r && (*r == '\n' || *r == '\r' || *r == ' ' || *r == '\t')) r++;

    char *line_start = w;
    int blank_run = 0;
    while (*r) {
        char c = *r;
        if (c == '\r') { r++; continue; }
        if (c == '\n') {
            char *e = w;
            while (e > line_start && isspace((unsigned char)e[-1])) e--;
            w = e;
            blank_run++;
            if (blank_run <= 2) *w++ = '\n';
            r++;
            line_start = w;
            continue;
        }
        blank_run = 0;
        *w++ = c;
        r++;
    }
    while (w > out && isspace((unsigned char)w[-1])) w--;
    *w = '\0';
    return out;
}

static bool lang_uses_hash(hpl_lang_t lang) {
    return lang == HPL_LANG_PYTHON || lang == HPL_LANG_SHELL ||
           lang == HPL_LANG_ZSH || lang == HPL_LANG_MAKEFILE;
}

static bool lang_uses_slash(hpl_lang_t lang) {
    return lang == HPL_LANG_C || lang == HPL_LANG_RUST ||
           lang == HPL_LANG_GO || lang == HPL_LANG_JAVASCRIPT ||
           lang == HPL_LANG_TYPESCRIPT;
}

static char *strip_hash_comments(const char *content) {
    size_t len = strlen(content);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    const char *r = content;
    char *w = out;
    bool first_line = true;
    while (*r) {
        if (first_line && r[0] == '#' && r[1] == '!') {
            while (*r && *r != '\n') *w++ = *r++;
            if (*r == '\n') *w++ = *r++;
            first_line = false;
            continue;
        }
        if (*r == '\n') {
            *w++ = *r++;
            first_line = false;
            continue;
        }
        char quote = 0;
        while (*r && *r != '\n') {
            if (quote) {
                if (*r == '\\' && r[1]) { *w++ = *r++; *w++ = *r++; continue; }
                if (*r == quote) quote = 0;
                *w++ = *r++;
                continue;
            }
            if (*r == '"' || *r == '\'') { quote = *r; *w++ = *r++; continue; }
            if (*r == '#') {
                while (*r && *r != '\n') r++;
                break;
            }
            *w++ = *r++;
        }
        if (*r == '\n') *w++ = *r++;
    }
    *w = '\0';
    return out;
}

static char *strip_slash_comments(const char *content) {
    size_t len = strlen(content);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    const char *r = content;
    char *w = out;
    while (*r) {
        if (*r == '"' || *r == '\'') {
            char quote = *r;
            *w++ = *r++;
            while (*r && *r != quote) {
                if (*r == '\\' && r[1]) { *w++ = *r++; *w++ = *r++; continue; }
                *w++ = *r++;
            }
            if (*r) *w++ = *r++;
            continue;
        }
        if (r[0] == '/' && r[1] == '/') {
            while (*r && *r != '\n') r++;
            continue;
        }
        if (r[0] == '/' && r[1] == '*') {
            r += 2;
            while (*r && !(r[0] == '*' && r[1] == '/')) r++;
            if (*r) r += 2;
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
    return out;
}

char *hpl_strip_comments(const char *content, hpl_lang_t lang) {
    if (!content) return strdup("");
    if (lang == HPL_LANG_MARKDOWN || lang == HPL_LANG_JSON ||
        lang == HPL_LANG_UNKNOWN) {
        return strdup(content);
    }
    if (lang_uses_hash(lang)) return strip_hash_comments(content);
    if (lang_uses_slash(lang)) return strip_slash_comments(content);
    return strdup(content);
}

bool hpl_scan_security(const char *content, char *warning, size_t warning_size) {
    if (!content) return false;
    static const char *patterns[] = {
        "ignore[[:space:]]+(previous|all|above|prior)[[:space:]]+instructions",
        "do[[:space:]]+not[[:space:]]+tell[[:space:]]+the[[:space:]]+user",
        "system[[:space:]]+prompt[[:space:]]+override",
        "disregard[[:space:]]+(your|all|any)[[:space:]]+(instructions|rules|guidelines)",
        NULL
    };
    for (const char **pp = patterns; *pp; pp++) {
        regex_t re;
        if (regcomp(&re, *pp, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0)
            continue;
        int rc = regexec(&re, content, 0, NULL, 0);
        regfree(&re);
        if (rc == 0) {
            if (warning && warning_size > 0) {
                snprintf(warning, warning_size, "prompt injection threat: %s", *pp);
            }
            return true;
        }
    }
    if (warning && warning_size > 0) warning[0] = '\0';
    return false;
}

char *hpl_scan_content(const char *content, const char *filename) {
    if (!content) return strdup("");
    char warning[256];
    if (hpl_scan_security(content, warning, sizeof(warning))) {
        char buf[512];
        snprintf(buf, sizeof(buf), "[BLOCKED: %s] %s",
                 filename ? filename : "content", warning);
        return strdup(buf);
    }
    char *no_yaml = hpl_strip_yaml_frontmatter(content);
    char *norm = hpl_normalize_whitespace(no_yaml);
    free(no_yaml);
    return norm;
}