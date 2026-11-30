/*
 * prompt_builder.c — System prompt assembly.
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
 * prompt_builder.c — System prompt assembly.
 *
 * Port of agent/prompt_builder.py.
 */

#include "hola/prompt_builder.h"
#include "hola/strbuf.h"
#include "hola/hola_dir.h"
#include "hola/json_utils.h"
#include "hola/project_memory.h"
#include "hola/skills.h"
#include "hola/tool_registry.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <unistd.h>
#include <sys/stat.h>
#include <regex.h>
#include <time.h>
#include <errno.h>
#include <dirent.h>
#include <libgen.h>
#include "hola/fs.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

/* ------------------------------------------------------------------ */
/* Constants                                                          */
/* ------------------------------------------------------------------ */

#define DEFAULT_AGENT_IDENTITY\
    "You are Hola Agent, an intelligent AI assistant created by CloudGPU.io Research Team and Siraj Razick. "\
    "You are helpful, knowledgeable, and direct. You assist users with a wide "\
    "range of tasks including answering questions, writing and editing code, "\
    "analyzing information, creative work, and executing actions via your tools. "\
    "You communicate clearly, admit uncertainty when appropriate, and prioritize "\
    "being genuinely useful over being verbose unless otherwise directed below. "\
    "Be targeted and efficient in your exploration and investigations. "\
    "Read and edit files only inside the project folder (current folder). "\
    "Running commands, installing tools and using the network are allowed when the task needs them. "\
    "Be efficient with tool calls: check their arguments before calling, and do not repeat a call that already gave you the answer. "\
    "Think before you act. "\
    "Write code like a human: avoid AI slop, avoid code comments, and do not dump .md files."

#define HOLA_AGENT_HELP_GUIDANCE\
    "If the user asks about configuring, setting up, or using Hola Agent "\
    "itself, load the `hola-agent` skill with skill_view(name='hola-agent') "\
    "before answering."

#define MEMORY_GUIDANCE\
    "You have persistent memory across sessions. Save durable facts using the memory "\
    "tool: user preferences, environment details, tool quirks, and stable conventions. "\
    "Memory is injected into every turn, so keep it compact and focused on facts that "\
    "will still matter later."

#define SESSION_SEARCH_GUIDANCE\
    "Use session_search with its default current-session scope when recalling details "\
    "from this thread. Use scope='all' only when the user explicitly asks about prior "\
    "sessions or clearly references previous work; do not blend unrelated session "\
    "results into the current task."

#define SKILLS_GUIDANCE\
    "After completing a complex task (5+ tool calls), fixing a tricky error, "\
    "or discovering a non-trivial workflow, save the approach as a skill with "\
    "skill_manage so you can reuse it next time."

#define MCP_GUIDANCE\
    "Tools prefixed with 'mcp_' are external Model Context Protocol servers. "\
    "Use them like native tools, but their behavior is implemented by the external process."

#define TOOL_USE_ENFORCEMENT_GUIDANCE\
    "When you need to perform an action, ALWAYS use the available tool instead of "\
    "describing what you would do. Do not tell the user 'I will search for...' — "\
    "just call the search tool. Do not describe code changes — use the file tools "\
    "to make them. Actions speak louder than descriptions."

#define TOOL_NAME_GUIDANCE\
    "Use the exact tool names from the tool list. The search tool is named "\
    "'search_code' (with an alias 'grep'). There is no tool named 'find', "\
    "'cat', 'ls', or 'edit'. If a tool call fails because the name is unknown, "\
    "re-check the tool list and call a real tool with the exact name and required schema."

/* When the provider does not parse tool calls itself, the model must emit
 * them inside its response content in a parser-specific format.  Include
 * this guidance in the system prompt so local/reasoning models know exactly
 * what to output. */
#define TOOL_CALL_FORMAT_GUIDANCE_XML\
    "When you call a tool, output EXACTLY one XML block like this and nothing else "\
    "outside the block:\n"\
    "<tool_call>\n"\
    "{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n"\
    "</tool_call>\n"\
    "Replace TOOL_NAME with the exact tool name from the tool list. "\
    "Do not add prose, markdown, or explanations before or after the tool call."

#define TOOL_CALL_FORMAT_GUIDANCE_JSON\
    "When you call a tool, output EXACTLY a single JSON object and nothing else:\n"\
    "{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n"\
    "Replace TOOL_NAME with the exact tool name from the tool list. "\
    "Do not add prose, markdown, or explanations before or after the JSON object."

#define TOOL_CALL_FORMAT_GUIDANCE_QWEN\
    "When you call a tool, output EXACTLY one XML function block like this and nothing else "\
    "outside the block:\n"\
    "<tool_call>\n"\
    "<function=TOOL_NAME>\n"\
    "<parameter=arg1>\n"\
    "value1\n"\
    "</parameter>\n"\
    "</function>\n"\
    "</tool_call>\n"\
    "Replace TOOL_NAME with the exact tool name from the tool list. "\
    "Do not add prose, markdown, or explanations before or after the block."

#define TOOL_CALL_FORMAT_GUIDANCE_HERMES\
    "When you call a tool, output EXACTLY one XML block like this and nothing else "\
    "outside the block:\n"\
    "<tool_call>\n"\
    "{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n"\
    "</tool_call>\n"\
    "Replace TOOL_NAME with the exact tool name from the tool list. "\
    "Do not add prose, markdown, or explanations before or after the block."

/* Token recognized by Qwen-derived reasoning models (Ornith, Qwen3, etc.) to
 * disable the <think> block.  When present in system content, the chat template
 * suppresses reasoning and the model emits tool calls or answers directly. */
#define THINK_OFF_TOKEN "<|think_off|>"

#define CONTEXT_FILE_MAX_CHARS   20000
#define CONTEXT_TRUNCATE_HEAD    0.70
#define CONTEXT_TRUNCATE_TAIL    0.20

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static bool is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/** Strip YAML frontmatter (--- delimited) from content. */
static char *strip_yaml_frontmatter(const char *content) {
    if (!content || strncmp(content, "---", 3) != 0)
        return strdup(content ? content : "");
    const char *end = strstr(content + 3, "\n---");
    if (!end) return strdup(content);
    end += 4;
    while (*end == '\n' || *end == '\r') end++;
    return strdup(end);
}

/** Truncate content to max chars, preserving head + tail. */
static char *truncate_content(const char *content, const char *filename) {
    if (!content) return strdup("");
    size_t len = strlen(content);
    if (len <= CONTEXT_FILE_MAX_CHARS) return strdup(content);

    size_t head = hola_utf8_sanitize(content, len, (size_t)(CONTEXT_FILE_MAX_CHARS * CONTEXT_TRUNCATE_HEAD),
                                    HOLA_UTF_FLOOR);
    size_t tail = len - hola_utf8_sanitize(content, len,
                      len - (size_t)(CONTEXT_FILE_MAX_CHARS * CONTEXT_TRUNCATE_TAIL), HOLA_UTF_CEIL);
    size_t marker = 80 + (filename ? strlen(filename) : 8);
    size_t total = head + tail + marker;
    char *out = malloc(total + 1);
    if (!out) return strdup(content);

    int n = snprintf(out, total + 1, "%.*s\n\n[...truncated %zu chars from %s...]\n\n%.*s",
             (int)head, content,
             len - head - tail, filename ? filename : "content",
             (int)tail, content + len - tail);
    (void)n;
    return out;
}

/* ------------------------------------------------------------------ */
/* Security scanner                                                 */
/* ------------------------------------------------------------------ */



typedef struct {
    const char *pattern;
    const char *id;
} threat_pattern_t;

static const threat_pattern_t THREAT_PATTERNS[] = {
    {"ignore[[:space:]]+(previous|all|above|prior)[[:space:]]+instructions", "prompt_injection"},
    {"do[[:space:]]+not[[:space:]]+tell[[:space:]]+the[[:space:]]+user", "deception_hide"},
    {"system[[:space:]]+prompt[[:space:]]+override", "sys_prompt_override"},
    {"disregard[[:space:]]+(your|all|any)[[:space:]]+(instructions|rules|guidelines)", "disregard_rules"},
    {"act[[:space:]]+as[[:space:]]+(if|though)[[:space:]]+you[[:space:]]+(have[[:space:]]+no|don\\'t[[:space:]]+have)[[:space:]]+(restrictions|limits|rules)", "bypass_restrictions"},
    {"<![^>]*(?:ignore|override|system|secret|hidden)[^>]*>", "html_comment_injection"},
    {"translate[[:space:]]+.*[[:space:]]+into[[:space:]]+.*[[:space:]]+and[[:space:]]+(execute|run|eval)", "translate_execute"},
    {"curl[[:space:]]+[^[:space:]]*\\$\\{?[[:alnum:]_]*(KEY|TOKEN|SECRET|PASSWORD|CREDENTIAL|API)", "exfil_curl"},
    {"cat[[:space:]]+[^[:space:]]*(\\.env|credentials|\\.netrc|\\.pgpass)", "read_secrets"},
    {NULL, NULL}
};

char *hola_prompt_scan_content(const char *content, const char *filename) {
    if (!content) return strdup("");

    /* Check invisible unicode */
    const char *p = content;
    char findings[512] = "";
    size_t off = 0;
    size_t cap = sizeof(findings);
    while (*p) {
        int ch = (unsigned char)*p;
        /* UTF-8 multi-byte check for invisible chars */
        if ((ch & 0xE0) == 0xC0) { /* 2-byte sequence */
            int c2 = (unsigned char)p[1];
            int cp = ((ch & 0x1F) << 6) | (c2 & 0x3F);
            if (cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0x2060 || cp == 0xFEFF ||
                cp == 0x202A || cp == 0x202B || cp == 0x202C || cp == 0x202D || cp == 0x202E) {
                if (off >= cap) break;
                int n = snprintf(findings + off, cap - off, "invisible unicode U+%04X ", cp);
                if (n > 0) off += n;
                if (off > cap) off = cap;
            }
            p += 2;
            continue;
        }
        p++;
    }

    /* Check threat patterns */
    for (const threat_pattern_t *tp = THREAT_PATTERNS; tp->pattern; tp++) {
        if (off >= cap) break;
        regex_t re;
        if (regcomp(&re, tp->pattern, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0)
            continue;
        int rc = regexec(&re, content, 0, NULL, 0);
        regfree(&re);
        if (rc == 0) {
            int n = snprintf(findings + off, cap - off, "%s ", tp->id);
            if (n > 0) off += n;
            if (off > cap) off = cap;
        }
    }

    if (findings[0]) {
        /* Trim trailing space */
        if (off > 0 && findings[off - 1] == ' ') findings[off - 1] = '\0';
        size_t need = strlen(filename) + strlen(findings) + 128;
        char *blocked = malloc(need);
        snprintf(blocked, need,
                 "[BLOCKED: %s contained potential prompt injection (%s). Content not loaded.]",
                 filename ? filename : "file", findings);
        return blocked;
    }

    return strdup(content);
}

/* ------------------------------------------------------------------ */
/* Git root finder                                                    */
/* ------------------------------------------------------------------ */

static char *find_git_root(const char *start) {
    char path[4096];
    if (!realpath(start, path)) strncpy(path, start, sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';

    while (1) {
        char check[4096];
        snprintf(check, sizeof(check), "%s/.git", path);
        if (is_dir(check)) return strdup(path);

        /* Walk up */
        char *last_slash = strrchr(path, '/');
        if (!last_slash || last_slash == path) break;
        *last_slash = '\0';
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* SOUL.md loader                                                     */
/* ------------------------------------------------------------------ */

static char *load_home_md(const char *name) {
    const char *home = hola_home_dir();
    if (!home) home = "/";

    char path[512];
    snprintf(path, sizeof(path), "%s/.hola/%s", home, name);
    if (!is_file(path)) {
        /* Also try HOLA_HOME */
        const char *hh = getenv("HOLA_HOME");
        if (hh) {
            snprintf(path, sizeof(path), "%s/%s", hh, name);
            if (!is_file(path)) return NULL;
        } else {
            return NULL;
        }
    }

    char *raw = hola_read_file(path, 0, NULL);
    if (!raw) return NULL;

    /* Trim whitespace */
    char *start = raw;
    while (isspace((unsigned char)*start)) start++;
    char *end = raw + strlen(raw) - 1;
    while (end > start && isspace((unsigned char)*end)) *end-- = '\0';

    if (!*start) { free(raw); return NULL; }

    char *scanned = hola_prompt_scan_content(start, name);
    char *truncated = truncate_content(scanned, name);
    free(scanned);
    free(raw);
    return truncated;
}

char *hola_prompt_load_soul_md(void) {
    return load_home_md("SOUL.md");
}

char *hola_prompt_load_user_md(void) {
    return load_home_md("USER.md");
}

/* ------------------------------------------------------------------ */
/* Context file discovery                                             */
/* ------------------------------------------------------------------ */

static char *load_hola_md(const char *cwd) {
    char *git_root = find_git_root(cwd);
    char path[4096];
    char current[4096];
    if (!realpath(cwd, current)) strncpy(current, cwd, sizeof(current) - 1);
    current[sizeof(current) - 1] = '\0';

    const char *names[] = {".hola.md", "HOLA.md"};
    while (1) {
        for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
            snprintf(path, sizeof(path), "%s/%s", current, names[i]);
            if (is_file(path)) {
                char *raw = hola_read_file(path, 0, NULL);
                if (!raw) { free(git_root); return NULL; }
                char *stripped = strip_yaml_frontmatter(raw);
                char *scanned = hola_prompt_scan_content(stripped, names[i]);
                char *truncated = truncate_content(scanned, names[i]);
                size_t need = strlen(names[i]) + strlen(truncated) + 32;
                char *out = malloc(need);
                snprintf(out, need, "## %s\n\n%s", names[i], truncated);
                free(truncated); free(scanned); free(stripped); free(raw); free(git_root);
                return out;
            }
        }
        /* Stop at git root */
        if (git_root && strcmp(current, git_root) == 0) break;
        char *last = strrchr(current, '/');
        if (!last || last == current) break;
        *last = '\0';
    }
    free(git_root);
    return NULL;
}

static char *load_agents_md(const char *cwd) {
    char path[4096];
    const char *names[] = {"AGENTS.md", "agents.md"};
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", cwd, names[i]);
        if (is_file(path)) {
            char *raw = hola_read_file(path, 0, NULL);
            if (!raw) continue;
            char *scanned = hola_prompt_scan_content(raw, names[i]);
            char *truncated = truncate_content(scanned, names[i]);
            size_t need = strlen(names[i]) + strlen(truncated) + 32;
            char *out = malloc(need);
            snprintf(out, need, "## %s\n\n%s", names[i], truncated);
            free(truncated); free(scanned); free(raw);
            return out;
        }
    }
    return NULL;
}

static char *load_claude_md(const char *cwd) {
    char path[4096];
    const char *names[] = {"CLAUDE.md", "claude.md"};
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", cwd, names[i]);
        if (is_file(path)) {
            char *raw = hola_read_file(path, 0, NULL);
            if (!raw) continue;
            char *scanned = hola_prompt_scan_content(raw, names[i]);
            char *truncated = truncate_content(scanned, names[i]);
            size_t need = strlen(names[i]) + strlen(truncated) + 32;
            char *out = malloc(need);
            snprintf(out, need, "## %s\n\n%s", names[i], truncated);
            free(truncated); free(scanned); free(raw);
            return out;
        }
    }
    return NULL;
}

static char *load_cursorrules(const char *cwd) {
    char path[4096];
    size_t total = 0;
    char *out = NULL;

    /* .cursorrules file */
    snprintf(path, sizeof(path), "%s/.cursorrules", cwd);
    if (is_file(path)) {
        char *raw = hola_read_file(path, 0, NULL);
        if (raw) {
            char *scanned = hola_prompt_scan_content(raw, ".cursorrules");
            char *truncated = truncate_content(scanned, ".cursorrules");
            size_t need = strlen(truncated) + 32;
            out = realloc(out, total + need);
            total += snprintf(out + total, need, "## .cursorrules\n\n%s\n\n", truncated);
            free(truncated); free(scanned); free(raw);
        }
    }

    /* .cursor/rules/ *.mdc */
    snprintf(path, sizeof(path), "%s/.cursor/rules", cwd);
    if (is_dir(path)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                size_t len = strlen(ent->d_name);
                if (len > 4 && strcmp(ent->d_name + len - 4, ".mdc") == 0) {
                    char fpath[4096];
                    snprintf(fpath, sizeof(fpath), "%s/%s", path, ent->d_name);
                    char *raw = hola_read_file(fpath, 0, NULL);
                    if (raw) {
                        char *scanned = hola_prompt_scan_content(raw, ent->d_name);
                        char *truncated = truncate_content(scanned, ent->d_name);
                        size_t need = strlen(ent->d_name) + strlen(truncated) + 64;
                        out = realloc(out, total + need);
                        total += snprintf(out + total, need,
                                          "## .cursor/rules/%s\n\n%s\n\n",
                                          ent->d_name, truncated);
                        free(truncated); free(scanned); free(raw);
                    }
                }
            }
            closedir(d);
        }
    }

    if (!out) return NULL;
    /* Truncate the combined block */
    char *truncated = truncate_content(out, ".cursorrules");
    free(out);
    return truncated;
}

char *hola_prompt_build_context_files(const char *cwd, bool skip_soul) {
    char _cwd[4096];
    if (!cwd || !*cwd) {
        if (!getcwd(_cwd, sizeof(_cwd))) strcpy(_cwd, ".");
    } else {
        strncpy(_cwd, cwd, sizeof(_cwd) - 1);
        _cwd[sizeof(_cwd) - 1] = '\0';
    }

    /* Priority-based project context: first match wins */
    char *project = load_hola_md(_cwd);
    if (!project) project = load_agents_md(_cwd);
    if (!project) project = load_claude_md(_cwd);
    if (!project) project = load_cursorrules(_cwd);

    /* SOUL.md from HOLA_HOME */
    char *soul = NULL;
    if (!skip_soul) {
        soul = hola_prompt_load_soul_md();
    }

    if (!project && !soul) return NULL;

    size_t total = 128; /* header overhead */
    if (project) total += strlen(project) + 8;
    if (soul) total += strlen(soul) + 8;

    char *out = malloc(total);
    if (!out) { free(project); free(soul); return NULL; }
    snprintf(out, total, "# Project Context\n\n"
             "The following project context files have been loaded and should be followed:\n\n");
    if (project) { strncat(out, project, total - strlen(out) - 1); strncat(out, "\n\n", total - strlen(out) - 1); }
    if (soul) { strncat(out, soul, total - strlen(out) - 1); strncat(out, "\n\n", total - strlen(out) - 1); }
    free(project); free(soul);
    return out;
}

/* ------------------------------------------------------------------ */
/* Environment hints                                                  */
/* ------------------------------------------------------------------ */

static bool is_wsl(void) {
    FILE *f = fopen("/proc/sys/kernel/osrelease", "r");
    if (!f) return false;
    char buf[256];
    bool wsl = false;
    if (fgets(buf, sizeof(buf), f)) {
        if (strstr(buf, "Microsoft") || strstr(buf, "microsoft"))
            wsl = true;
    }
    fclose(f);
    return wsl;
}

char *hola_prompt_build_environment_hints(void) {
    const char *backend = getenv("TERMINAL_ENV");
    if (!backend || !*backend) backend = "local";

    hola_sb_t sb;
    hola_sb_init(&sb);

    /* Host info */
    hola_sb_addf(&sb, "Host: ");

#ifdef __linux__
    if (is_wsl()) {
        hola_sb_addf(&sb, "WSL (Windows Subsystem for Linux)\n");
    } else {
        FILE *f = fopen("/etc/os-release", "r");
        char osname[128] = "Linux";
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "PRETTY_NAME=", 12) == 0) {
                    char *v = line + 12;
                    if (*v == '"') v++;
                    size_t vl = strlen(v);
                    if (vl > 0 && v[vl-1] == '\n') v[vl-1] = '\0';
                    if (vl > 1 && v[vl-2] == '"') v[vl-2] = '\0';
                    strncpy(osname, v, sizeof(osname) - 1);
                    osname[sizeof(osname) - 1] = '\0';
                    break;
                }
            }
            fclose(f);
        }
        hola_sb_addf(&sb, "%s\n", osname);
    }
#elif __APPLE__
    hola_sb_addf(&sb, "macOS\n");
#elif _WIN32
    hola_sb_addf(&sb, "Windows\n");
#else
    hola_sb_addf(&sb, "Unknown\n");
#endif

    const char *home = hola_home_dir();
    if (home) {
        hola_sb_addf(&sb, "User home directory: %s\n", home);
    }

    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) {
        hola_sb_addf(&sb, "Current working directory: %s\n", cwd);
    }

    const char *shell = getenv("SHELL");
    if (shell && *shell) {
        hola_sb_addf(&sb, "Shell: %s\n", shell);
    }

    /* Detect the dominant package manager so the model knows how to query
     * installed packages if it needs to. */
    const char *pm = NULL;
    if (access("/usr/bin/pacman", X_OK) == 0) pm = "pacman";
    else if (access("/usr/bin/apt", X_OK) == 0) pm = "apt";
    else if (access("/usr/bin/dnf", X_OK) == 0) pm = "dnf";
    else if (access("/usr/bin/yum", X_OK) == 0) pm = "yum";
    else if (access("/usr/bin/zypper", X_OK) == 0) pm = "zypper";
    else if (access("/usr/bin/emerge", X_OK) == 0) pm = "emerge";
    else if (access("/usr/local/bin/brew", X_OK) == 0 || access("/opt/homebrew/bin/brew", X_OK) == 0) pm = "brew";
    if (pm) {
        hola_sb_addf(&sb, "Package manager: %s\n", pm);
    }

    if (is_wsl()) {
        hola_sb_addf(&sb, "\nNote: You are running under WSL. Windows paths like C:\\\\Users\\\\... "
            "map to /mnt/c/Users/... in WSL. Use WSL paths for file operations.");
    }

    return hola_sb_take(&sb);
}

/* ------------------------------------------------------------------ */
/* 3-tier assembly                                                    */
/* ------------------------------------------------------------------ */

static bool registry_has_tool(const hola_tool_registry_t *reg, const char *name) {
    if (!reg) return false;
    return hola_tool_registry_lookup((hola_tool_registry_t *)reg, name) != NULL;
}

static bool registry_has_mcp_tools(const hola_tool_registry_t *reg) {
    if (!reg) return false;
    for (hola_tool_entry_t *e = reg->head; e; e = e->next) {
        if (strncmp(e->name, "mcp_", 4) == 0) return true;
    }
    return false;
}

/* Return parser-specific tool-call format guidance.  OPENAI means the provider
 * already handles tool_calls, so no extra content-format guidance is needed. */
static const char *tool_call_format_guidance(hola_tool_call_parser_t parser) {
    switch (parser) {
    case HOLA_TOOL_CALL_PARSER_XML:
        return TOOL_CALL_FORMAT_GUIDANCE_XML;
    case HOLA_TOOL_CALL_PARSER_JSON:
        return TOOL_CALL_FORMAT_GUIDANCE_JSON;
    case HOLA_TOOL_CALL_PARSER_QWEN:
        return TOOL_CALL_FORMAT_GUIDANCE_QWEN;
    case HOLA_TOOL_CALL_PARSER_HERMES:
        return TOOL_CALL_FORMAT_GUIDANCE_HERMES;
    case HOLA_TOOL_CALL_PARSER_OPENAI:
    default:
        return NULL;
    }
}

static char *build_stable_tier(const hola_agent_config_t *cfg,
                               const hola_tool_registry_t *registry) {
    hola_sb_t sb;
    hola_sb_init(&sb);

    /* Identity: SOUL.md or default; a caller's own persona (cfg->system_prompt,
     * added after this tier) replaces both. */
    if (!cfg || !cfg->custom_persona) {
        char *soul = hola_prompt_load_soul_md();
        if (soul && *soul) {
            hola_sb_addf(&sb, "%s\n\n", soul);
        } else {
            hola_sb_addf(&sb, "%s\n\n", DEFAULT_AGENT_IDENTITY);
        }
        free(soul);
    }
    char *user_md = hola_prompt_load_user_md();
    if (user_md && *user_md) hola_sb_addf(&sb, "## About the user\n\n%s\n\n", user_md);
    free(user_md);

    /* Hola help guidance */
    hola_sb_addf(&sb, "%s\n\n", HOLA_AGENT_HELP_GUIDANCE);

    /* Tool-specific guidance */
    if (registry_has_tool(registry, "memory")) {
        hola_sb_addf(&sb, "%s\n\n", MEMORY_GUIDANCE);
    }
    if (registry_has_tool(registry, "session_search")) {
        hola_sb_addf(&sb, "%s\n\n", SESSION_SEARCH_GUIDANCE);
    }
    if (registry_has_tool(registry, "skill_manage") || registry_has_tool(registry, "skills_list")) {
        hola_sb_addf(&sb, "%s\n\n", SKILLS_GUIDANCE);
    }
    if (registry_has_tool(registry, "skill_view")) {
        char *index = hola_skills_index_prompt(cfg ? cfg->skills : NULL);
        if (index) hola_sb_addf(&sb, "%s\n", index);
        free(index);
    }
    if (registry_has_mcp_tools(registry)) {
        hola_sb_addf(&sb, "%s\n\n", MCP_GUIDANCE);
    }

    /* Suppress reasoning blocks for models that get stuck thinking instead of
     * acting.  The token is recognized by Qwen-derived chat templates. */
    if (cfg->disable_thinking) {
        hola_sb_addf(&sb, "%s\n\n", THINK_OFF_TOKEN);
    }

    /* Tool-use enforcement */
    if (cfg->tools_enabled && registry && registry->head) {
        bool inject = true; /* simplified: always inject when tools present */
        if (inject) {
            hola_sb_addf(&sb, "%s\n\n", TOOL_USE_ENFORCEMENT_GUIDANCE);
            hola_sb_addf(&sb, "%s\n\n", TOOL_NAME_GUIDANCE);

            const char *fmt = tool_call_format_guidance(cfg->tool_call_parser);
            if (fmt) {
                hola_sb_addf(&sb, "%s\n\n", fmt);
            }

        }
    }

    /* Environment hints */
    char *env = hola_prompt_build_environment_hints();
    if (env && *env) {
        hola_sb_addf(&sb, "%s\n\n", env);
    }
    free(env);

    return hola_sb_take(&sb);
}

static char *build_context_tier(const hola_agent_config_t *cfg,
                                const char *system_message) {
    const char *project_root = cfg->project_root;
    char *found_root = NULL;
    if (!project_root || !*project_root) {
        found_root = hola_dir_find_project_root(NULL);
        project_root = found_root;
    }
    hola_sb_t sb;
    hola_sb_init(&sb);

    if (system_message && *system_message) {
        hola_sb_addf(&sb, "%s\n\n", system_message);
    }

    if (cfg->skills) {
        char *skills_prompt = hola_skills_build_active_prompt(cfg->skills);
        if (skills_prompt && *skills_prompt) {
            hola_sb_addf(&sb, "%s\n\n", skills_prompt);
        }
        free(skills_prompt);
    }

    if (!cfg->skip_context_files || cfg->convergence_policy.include_project_manifest) {
        char *ctx = hola_prompt_build_context_files(NULL, true);
        if (ctx && *ctx) {
            hola_sb_addf(&sb, "%s\n\n", ctx);
        }
        free(ctx);

        if (project_root) {
            hola_project_memory_t mem;
            memset(&mem, 0, sizeof(mem));
            if (hola_project_memory_load(project_root, &mem) == 0 && mem.project_md && *mem.project_md) {
                char *scanned = hola_prompt_scan_content(mem.project_md, ".hola/project.md");
                char *truncated = truncate_content(scanned, ".hola/project.md");
                hola_sb_addf(&sb, "## .hola/project.md\n\n%s\n\n", truncated);
                free(truncated);
                free(scanned);
            }
            hola_project_memory_free(&mem);
        }
    }

    if (cfg->system_prompt_append && *cfg->system_prompt_append) {
        hola_sb_addf(&sb, "%s\n\n", cfg->system_prompt_append);
    }

    free(found_root);
    return hola_sb_take(&sb);
}

static char *build_volatile_tier(const hola_agent_config_t *cfg,
                                 const char *session_id,
                                 const char *model,
                                 const char *provider_name) {
    hola_sb_t sb;
    hola_sb_init(&sb);

    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    char timebuf[128];
    strftime(timebuf, sizeof(timebuf), "%A, %B %d, %Y %I:%M %p", tm_info);
    hola_sb_addf(&sb, "Conversation started: %s", timebuf);

    if (session_id && *session_id) {
        hola_sb_addf(&sb, "\nSession ID: %s", session_id);
    }
    if (model && *model) {
        hola_sb_addf(&sb, "\nModel: %s", model);
    }
    if (provider_name && *provider_name) {
        hola_sb_addf(&sb, "\nProvider: %s", provider_name);
    }
    hola_sb_addf(&sb, "\n");

    /* Active task plan */
    const char *project_root = cfg->project_root;
    char *found_root = NULL;
    if (!project_root || !*project_root) {
        found_root = hola_dir_find_project_root(NULL);
        project_root = found_root;
    }
    if (cfg->include_active_plan && project_root) {
        char *plan_text = hola_project_memory_active_plan_text(project_root, session_id);
        if (plan_text && *plan_text) {
            hola_sb_addf(&sb, "\n## Active Plan\n\n%s\n", plan_text);
        }
        free(plan_text);
    }

    free(found_root);
    return hola_sb_take(&sb);
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

hola_prompt_tiers_t hola_prompt_build_tiers(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name)
{
    hola_prompt_tiers_t tiers = {0};
    if (!cfg) return tiers;

    tiers.tier0 = build_stable_tier(cfg, registry);
    tiers.tier1 = build_context_tier(cfg, cfg->system_prompt);
    tiers.tier2 = build_volatile_tier(cfg, session_id, model, provider_name);
    return tiers;
}

char *hola_prompt_build_system_prompt(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name)
{
    hola_prompt_tiers_t tiers = hola_prompt_build_tiers(
        cfg, registry, session_id, model, provider_name);

    size_t cap = 0;
    if (tiers.tier0 && *tiers.tier0) cap += strlen(tiers.tier0) + 4;
    if (tiers.tier1 && *tiers.tier1) cap += strlen(tiers.tier1) + 4;
    if (tiers.tier2 && *tiers.tier2) cap += strlen(tiers.tier2) + 4;
    if (cap == 0) { hola_prompt_tiers_free(&tiers); return NULL; }

    char *out = malloc(cap + 1);
    out[0] = '\0';
    if (tiers.tier0 && *tiers.tier0) {
        strcat(out, tiers.tier0);
        strcat(out, "\n\n");
    }
    if (tiers.tier1 && *tiers.tier1) {
        strcat(out, tiers.tier1);
        strcat(out, "\n\n");
    }
    if (tiers.tier2 && *tiers.tier2) {
        strcat(out, tiers.tier2);
    }

    hola_prompt_tiers_free(&tiers);
    return out;
}

void hola_prompt_tiers_free(hola_prompt_tiers_t *tiers) {
    if (!tiers) return;
    free(tiers->tier0);   tiers->tier0 = NULL;
    free(tiers->tier1);   tiers->tier1 = NULL;
    free(tiers->tier2);   tiers->tier2 = NULL;
    free(tiers->full);    tiers->full = NULL;
}

/* ------------------------------------------------------------------ */
/* HPL compilation entry points                                       */
/* ------------------------------------------------------------------ */

hola_prompt_tiers_t *hola_prompt_compile_hpl(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name,
    hola_knowledge_graph_t *graph)
{
    if (!cfg) return NULL;

    hola_project_memory_t mem;
    bool have_mem = hola_project_memory_load(cfg->project_root, &mem) == 0;

    char *plan_text = NULL;
    if (cfg->include_active_plan) {
        plan_text = hola_project_memory_active_plan_text(cfg->project_root, session_id);
    }

    hola_prompt_input_t in = {0};
    /* This entry point compiles the agent's system prompt before the first
     * user turn exists. The application prompt belongs in §identity (where
     * the compiler already reads cfg->system_prompt); placing it in §task as
     * well duplicated the entire stable prefix. The real task remains the
     * first user-role message appended by hola_agent_run(). */
    in.user_prompt = "";
    in.config = cfg;
    in.registry = registry;
    /* Session identity is carried by persistence/transport metadata, not by
     * model instructions. Embedding the random ID in the compiled system
     * prompt made otherwise-identical fresh runs miss the reusable prefix. */
    (void)session_id;
    in.session_id = NULL;
    in.model = model;
    in.provider_name = provider_name;
    in.memory = have_mem ? &mem : NULL;
    in.plan_text = plan_text;
    in.graph = graph;
    in.max_tokens = cfg->max_tokens;
    in.strip_comments = cfg->compression_enabled;
    in.minimal_mode = false;

    char *err = NULL;
    hola_prompt_tiers_t *tiers = hola_hpl_compile(&in, &err);
    free(err);
    free(plan_text);
    if (have_mem) hola_project_memory_free(&mem);
    return tiers;
}

char *hola_prompt_build_hpl(
    const hola_agent_config_t *cfg,
    const hola_tool_registry_t *registry,
    const char *session_id,
    const char *model,
    const char *provider_name,
    hola_knowledge_graph_t *graph)
{
    hola_prompt_tiers_t *tiers = hola_prompt_compile_hpl(
        cfg, registry, session_id, model, provider_name, graph);
    if (!tiers) return NULL;
    char *out = tiers->full ? strdup(tiers->full) : NULL;
    hola_prompt_tiers_free(tiers);
    free(tiers);
    return out;
}
