/* cli_helpers.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
#include "hola/cli_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <ctype.h>
#include <stdbool.h>
#include "hola/fs.h"

char *hola_cli_read_file(const char *path) {
    char *buf = hola_read_file(path, 0, NULL);
    if (!buf)
        fprintf(stderr, "Error: cannot read task file '%s'\n", path);
    return buf;
}

int hola_cli_tee_output(const char *path) {
    FILE *out = fopen(path, "w");
    if (!out) {
        fprintf(stderr, "Error: cannot open output file '%s': %s\n", path, strerror(errno));
        return -1;
    }

    int fd[2];
    if (pipe(fd) != 0) {
        fprintf(stderr, "Error: pipe failed: %s\n", strerror(errno));
        fclose(out);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "Error: fork failed: %s\n", strerror(errno));
        fclose(out);
        close(fd[0]);
        close(fd[1]);
        return -1;
    }

    if (pid == 0) {
        /* Child: read from pipe and copy to stdout and file. */
        close(fd[1]);
        char buf[4096];
        ssize_t n;
        while ((n = read(fd[0], buf, sizeof(buf))) > 0) {
            ssize_t w = write(STDOUT_FILENO, buf, (size_t)n);
            if (w < 0) _exit(1);
            if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) _exit(1);
            fflush(out);
        }
        fclose(out);
        close(fd[0]);
        _exit(0);
    }

    /* Parent: redirect stdout and stderr to the pipe. */
    close(fd[0]);
    if (dup2(fd[1], STDOUT_FILENO) < 0 || dup2(fd[1], STDERR_FILENO) < 0) {
        fprintf(stderr, "Error: dup2 failed: %s\n", strerror(errno));
        close(fd[1]);
        return -1;
    }
    close(fd[1]);

    /* Line-buffer stdout so tee child receives data promptly. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Suggest-result cleaning                                            */
/* ------------------------------------------------------------------ */

static bool is_bare_shell_name(const char *s) {
    static const char *names[] = {
        "bash", "sh", "zsh", "fish", "csh", "tcsh", "ksh", "dash",
        "shell", "cmd", "powershell", "pwsh", "terminal", "console",
        "cli", "python", "perl", "ruby", "node", "php", "lua", NULL
    };
    for (size_t i = 0; names[i]; i++) {
        if (strcmp(s, names[i]) == 0) return true;
    }
    return false;
}

static bool is_language_tag(const char *s) {
    static const char *names[] = {
        "bash", "sh", "zsh", "fish", "csh", "tcsh", "ksh", "dash",
        "shell", "cmd", "powershell", "pwsh", "terminal", "console",
        "python", "py", "perl", "pl", "ruby", "rb", "node", "js",
        "javascript", "json", "xml", "yaml", "yml", "toml", "ini",
        "text", "plaintext", "markdown", "md", NULL
    };
    for (size_t i = 0; names[i]; i++) {
        if (strcmp(s, names[i]) == 0) return true;
    }
    return false;
}

static bool is_single_word(const char *s) {
    while (*s && !isspace((unsigned char)*s)) s++;
    return *s == '\0';
}

static void strip_substring(char *buf, const char *start, const char *end) {
    char *p;
    size_t start_len = strlen(start);
    size_t end_len = end ? strlen(end) : 0;
    while ((p = strstr(buf, start)) != NULL) {
        if (end) {
            char *e = strstr(p + start_len, end);
            if (!e) {
                *p = '\0';
                break;
            }
            memmove(p, e + end_len, strlen(e + end_len) + 1);
        } else {
            *p = '\0';
            break;
        }
    }
}

static void strip_thinking_blocks(char *buf) {
    strip_substring(buf, "<think>", "</think>");
    strip_substring(buf, "<|think|>", "<|/think|>");
    strip_substring(buf, "<thinking>", "</thinking>");
    strip_substring(buf, "<|thinking|>", "<|/thinking|>");
    strip_substring(buf, "<|end▁of▁thinking｜>", NULL);
}

static void strip_xml_tags(char *buf) {
    char *p = buf;
    while ((p = strchr(p, '<')) != NULL) {
        char *end = strchr(p, '>');
        if (!end) {
            *p = '\0';
            break;
        }
        memmove(p, end + 1, strlen(end + 1) + 1);
    }
}

/* If the buffer contains a markdown fenced code block, replace the whole
 * buffer with the content inside the first fenced block.  The opening fence
 * may include a language tag (e.g. ```bash) which is skipped. */
static bool extract_fenced_code(char **pbuf) {
    char *buf = *pbuf;
    char *open = strstr(buf, "```");
    if (!open) return false;

    char *content_start = open + 3;
    char *nl = strchr(content_start, '\n');
    if (nl) content_start = nl + 1;

    char *close = strstr(content_start, "```");
    size_t content_len;
    const char *tail;
    if (close) {
        content_len = (size_t)(close - content_start);
        tail = close + 3;
    } else {
        content_len = strlen(content_start);
        tail = content_start + content_len;
    }

    size_t tail_len = strlen(tail);
    char *combined = malloc(content_len + tail_len + 2);
    if (!combined) return false;

    memcpy(combined, content_start, content_len);
    if (tail_len > 0) {
        combined[content_len] = ' ';
        memcpy(combined + content_len + 1, tail, tail_len + 1);
    } else {
        combined[content_len] = '\0';
    }

    free(buf);
    *pbuf = combined;
    return true;
}

static void strip_remaining_fences(char *buf) {
    char *p;
    while ((p = strstr(buf, "```")) != NULL) {
        char *end = strstr(p + 3, "\n");
        if (!end) {
            *p = '\0';
            break;
        }
        memmove(p, end + 1, strlen(end + 1) + 1);
    }
}

/* Strip wrappers like bash("cmd"), bash('cmd'), or bash(cmd).  Keeps only the
 * inner command text. */
/* Extract the value of a quoted key=value or "key": "value" pair where the
 * key indicates a command (command/cmd/query).  Returns a newly allocated
 * string if found, otherwise NULL. */
static char *extract_command_value(const char *raw) {
    static const struct {
        const char *key;
        char quote;
    } patterns[] = {
        {"\"command\":", '"'},
        {"\"command\" :", '"'},
        {"\"query\":", '"'},
        {"\"query\" :", '"'},
        {"command=", '"'},
        {"command=", '\''},
        {"cmd=", '"'},
        {"cmd=", '\''},
        {"query=", '"'},
        {"query=", '\''},
    };

    for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        const char *start = strstr(raw, patterns[i].key);
        if (!start) continue;
        start += strlen(patterns[i].key);
        while (*start && isspace((unsigned char)*start)) start++;
        char q = patterns[i].quote;
        if (*start != q) continue;
        const char *end = strchr(start + 1, q);
        if (!end) continue;
        size_t len = (size_t)(end - start - 1);
        char *out = malloc(len + 1);
        if (!out) continue;
        memcpy(out, start + 1, len);
        out[len] = '\0';
        return out;
    }
    return NULL;
}

static void strip_command_wrappers(char *buf) {
    char *extracted = extract_command_value(buf);
    if (extracted) {
        size_t len = strlen(extracted);
        if (len > 0 && len <= strlen(buf)) {
            memcpy(buf, extracted, len + 1);
        }
        free(extracted);
    }
}

static void strip_function_wrappers(char *buf) {
    char *p = buf;
    while (*p) {
        char *open = strchr(p, '(');
        if (!open) break;

        char *name = open - 1;
        while (name > buf && (isalnum((unsigned char)*name) || *name == '_' || *name == '-'))
            name--;

        if (name < open - 1) {
            char *inner = open + 1;
            char quote = *inner;
            char *content_end = NULL;
            char *close_paren = NULL;

            if (quote == '"' || quote == '\'') {
                char *close_quote = strchr(inner + 1, quote);
                if (close_quote) {
                    content_end = close_quote;
                    close_paren = strchr(close_quote + 1, ')');
                }
            } else {
                int depth = 1;
                char *q = inner;
                while (*q && depth > 0) {
                    if (*q == '(') depth++;
                    else if (*q == ')') depth--;
                    q++;
                }
                if (depth == 0) {
                    content_end = q - 1;
                    close_paren = q - 1;
                }
            }

            if (close_paren && content_end) {
                *content_end = '\0';
                char *content = (quote == '"' || quote == '\'') ? inner + 1 : inner;
                size_t content_len = strlen(content);
                memmove(name, content, content_len + 1);
                p = name + content_len;
                continue;
            }
        }
        p = open + 1;
    }
}

static void collapse_whitespace(char *buf) {
    char *dst = buf;
    char *src = buf;
    bool space_pending = false;
    while (*src) {
        if (isspace((unsigned char)*src)) {
            space_pending = true;
        } else {
            if (space_pending && dst > buf) *dst++ = ' ';
            *dst++ = *src;
            space_pending = false;
        }
        src++;
    }
    *dst = '\0';

    while (dst > buf && isspace((unsigned char)dst[-1])) *--dst = '\0';
    char *start = buf;
    while (*start && isspace((unsigned char)*start)) start++;
    if (start != buf) memmove(buf, start, strlen(start) + 1);
}

static void first_line(char *buf) {
    /* Skip leading blank lines so the first line we keep is non-empty.
     * Also skip a leading line that is just a language/shell tag (e.g.
     * "bash" or "zsh") without an actual command. */
    char *p = buf;
    for (;;) {
        while (*p && isspace((unsigned char)*p) && *p != '\n') p++;
        if (*p == '\n') { p++; continue; }
        if (!*p) break;

        char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char first[64];
        if (len > 0 && len < sizeof(first)) {
            memcpy(first, p, len);
            first[len] = '\0';
            if (is_single_word(first) && is_language_tag(first)) {
                if (nl) {
                    memmove(buf, nl + 1, strlen(nl + 1) + 1);
                    p = buf;
                    continue;
                } else {
                    buf[0] = '\0';
                    return;
                }
            }
        }
        break;
    }

    if (p != buf) memmove(buf, p, strlen(p) + 1);

    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
}

char *hola_cli_clean_suggest_result(const char *raw) {
    if (!raw) return NULL;
    char *buf = strdup(raw);
    if (!buf) return NULL;

    strip_thinking_blocks(buf);
    extract_fenced_code(&buf);
    strip_remaining_fences(buf);
    strip_xml_tags(buf);
    strip_command_wrappers(buf);
    strip_function_wrappers(buf);
    first_line(buf);
    collapse_whitespace(buf);

    if (!buf[0] || is_bare_shell_name(buf)) {
        free(buf);
        return NULL;
    }

    return buf;
}

/* ------------------------------------------------------------------ */
/* Command existence check                                            */
/* ------------------------------------------------------------------ */

int hola_cli_command_exists(const char *cmd) {
    if (!cmd || !*cmd) return 0;

    char first[256];
    size_t i = 0;
    while (i < sizeof(first) - 1 && cmd[i] && !isspace((unsigned char)cmd[i])) {
        first[i] = cmd[i];
        i++;
    }
    first[i] = '\0';
    if (!first[0]) return 0;

    /* Reject pathological tokens that are not real command names. */
    for (size_t j = 0; first[j]; j++) {
        char c = first[j];
        if (!(isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '/' || c == '~'))
            return 0;
    }

    char check[512];
    int n = snprintf(check, sizeof(check), "command -v %s >/dev/null 2>&1", first);
    if (n < 0 || (size_t)n >= sizeof(check)) return 0;
    return system(check) == 0;
}

/* ------------------------------------------------------------------ */
/* Terminal color helpers                                             */
/* ------------------------------------------------------------------ */

static bool color_disabled_by_env(void) {
    const char *no_color = getenv("NO_COLOR");
    const char *hola_no_color = getenv("HOLA_NO_COLOR");
    return (no_color && *no_color) || (hola_no_color && *hola_no_color);
}

int hola_cli_color_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = (!color_disabled_by_env() && isatty(STDERR_FILENO)) ? 1 : 0;
    }
    return cached;
}

int hola_cli_stdout_color_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = (!color_disabled_by_env() && isatty(STDOUT_FILENO)) ? 1 : 0;
    }
    return cached;
}

const char *hola_cli_colorize(const char *sgr_code, const char *text) {
    static char bufs[4][512];
    static int slot = 0;

    if (!hola_cli_color_enabled()) return text;

    char *buf = bufs[slot];
    slot = (slot + 1) % 4;
    snprintf(buf, sizeof(bufs[0]), "\033[%sm%s\033[0m", sgr_code, text);
    return buf;
}
