/*
 * hpl_frame.c — HPL continuation frame (§state).
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later.
 */
#include "hola/hpl_frame.h"
#include "hola/hpl_compiler.h"
#include "hola/json_utils.h"
#include "hola/strbuf.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define TARGET_MAX 60
#define HOLA_HPL_FRAME_REPEAT_WARN 4   /* identical non-shell calls in a row before warning */

typedef struct {
    unsigned seq;
    char tool[48];
    char target[TARGET_MAX + 4];
    bool ok;
    bool changed;
    bool shell;
    uint64_t args_hash;     /* FNV-1a of the canonical arguments JSON */
    char outcome[HOLA_HPL_FRAME_OUTCOME_MAX + 4];
} trail_entry_t;

struct hola_hpl_frame {
    trail_entry_t trail[HOLA_HPL_FRAME_TRAIL_MAX];
    unsigned total;
    char changed[HOLA_HPL_FRAME_CHANGED_MAX][TARGET_MAX + 4];
    unsigned changed_n;     /* distinct entries held, oldest evicted */
};

hola_hpl_frame_t *hola_hpl_frame_new(void) { return calloc(1, sizeof(hola_hpl_frame_t)); }
void hola_hpl_frame_free(hola_hpl_frame_t *f) { free(f); }
void hola_hpl_frame_reset(hola_hpl_frame_t *f) { if (f) memset(f, 0, sizeof(*f)); }
unsigned hola_hpl_frame_total(const hola_hpl_frame_t *f) { return f ? f->total : 0; }

/* Copy `src` into `dst` on one line, at most `max` bytes, marking truncation. */
static void shorten(char *dst, size_t cap, const char *src, size_t max) {
    size_t n = 0;
    for (; src && *src && n < max && n + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        dst[n++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : (char)c;
    }
    if (src && *src && n + 3 < cap) { dst[n++] = '.'; dst[n++] = '.'; }
    dst[n] = '\0';
}

static void pick_target(char *out, size_t cap, const char *args_json) {
    out[0] = '\0';
    if (!args_json || !*args_json) return;
    cJSON *a = cJSON_Parse(args_json);
    if (!a) return;
    static const char *keys[] = { "path", "file_path", "command", "pattern", "query",
                                  "id", "name", "url", "title", "goal", NULL };
    for (int i = 0; keys[i]; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(a, keys[i]);
        if (cJSON_IsString(v) && v->valuestring && *v->valuestring) {
            shorten(out, cap, v->valuestring, TARGET_MAX);
            break;
        }
    }
    cJSON_Delete(a);
}

static bool starts_with(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

#define FNV_OFFSET 1469598103934665603ULL

static uint64_t fnv_bytes(uint64_t h, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* Hash of the arguments. Top-level members are hashed as printed "key":value
 * pairs and summed, so spacing and key order do not matter. Anything that is
 * not a JSON object hashes its raw text. */
static uint64_t hash_arguments(const char *args_json) {
    if (!args_json) return FNV_OFFSET;
    cJSON *a = cJSON_Parse(args_json);
    if (!cJSON_IsObject(a)) {
        cJSON_Delete(a);
        return fnv_bytes(FNV_OFFSET, args_json, strlen(args_json));
    }
    uint64_t sum = 0;
    for (cJSON *it = a->child; it; it = it->next) {
        char *pair = cJSON_PrintUnformatted(it);
        if (pair) {
            sum += fnv_bytes(FNV_OFFSET, pair, strlen(pair));
            free(pair);
        }
    }
    cJSON_Delete(a);
    return sum;
}

/* First useful line(s) of a tool result. Tool wrappers add a "$ cmd" echo,
 * "[risk: ..]" and "[job_id: .. exit: N ..]" lines; those are skipped, but a
 * non-zero exit code is kept because it is the outcome. */
void hola_hpl_frame_outcome(const char *text, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!text) return;
    char exitpfx[24] = "";
    size_t n = 0;
    const char *p = text;
    while (*p && n < HOLA_HPL_FRAME_OUTCOME_MAX && n + 1 < cap) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[256];
        size_t l = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        l = hola_utf8_sanitize(p, len, l, HOLA_UTF_FLOOR);
        memcpy(line, p, l);
        line[l] = '\0';
        p = eol ? eol + 1 : p + len;

        const char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        if (!*t) continue;
        const char *ex = strstr(t, "exit: ");
        if (starts_with(t, "[job_id") && ex) {
            long code = strtol(ex + 6, NULL, 10);
            if (code != 0) snprintf(exitpfx, sizeof(exitpfx), "exit %ld: ", code);
            continue;
        }
        if (starts_with(t, "$ ") || starts_with(t, "[risk") || starts_with(t, "[tool_") ||
            starts_with(t, "Snapshot") || starts_with(t, "Diff:") || starts_with(t, "---") ||
            starts_with(t, "+++") || starts_with(t, "@@"))
            continue;
        if (n && n + 3 < cap) { out[n++] = ' '; out[n++] = '|'; out[n++] = ' '; }
        size_t tl = strlen(t);
        size_t room = n + 1 < cap && n < HOLA_HPL_FRAME_OUTCOME_MAX
                          ? (cap - 1 - n < HOLA_HPL_FRAME_OUTCOME_MAX - n ? cap - 1 - n
                                                                           : HOLA_HPL_FRAME_OUTCOME_MAX - n)
                          : 0;
        size_t take = hola_utf8_sanitize(t, tl, room < tl ? room : tl, HOLA_UTF_FLOOR);
        for (size_t k = 0; k < take; k++)
            out[n++] = ((unsigned char)t[k] < 32) ? ' ' : t[k];
        out[n] = '\0';
    }
    if (n >= HOLA_HPL_FRAME_OUTCOME_MAX && n + 3 < cap) { out[n++] = '.'; out[n++] = '.'; out[n] = '\0'; }
    if (exitpfx[0]) {
        char tmp[HOLA_HPL_FRAME_OUTCOME_MAX + 32];
        snprintf(tmp, sizeof(tmp), "%s%s", exitpfx, out);
        size_t tmp_len = strlen(tmp);
        size_t keep = hola_utf8_sanitize(tmp, tmp_len, tmp_len < cap - 1 ? tmp_len : cap - 1,
                                        HOLA_UTF_FLOOR);
        snprintf(out, cap, "%.*s", (int)keep, tmp);
    }
}

static void note_changed(hola_hpl_frame_t *f, const char *target_in) {
    if (!target_in || !*target_in) return;
    char target[TARGET_MAX + 4];
    snprintf(target, sizeof(target), "%s", target_in);
    for (unsigned i = 0; i < f->changed_n; i++)
        if (strcmp(f->changed[i], target) == 0) return;
    if (f->changed_n == HOLA_HPL_FRAME_CHANGED_MAX) {
        memmove(f->changed[0], f->changed[1],
                sizeof(f->changed[0]) * (HOLA_HPL_FRAME_CHANGED_MAX - 1));
        f->changed_n--;
    }
    snprintf(f->changed[f->changed_n++], sizeof(f->changed[0]), "%s", target);
}

void hola_hpl_frame_record(hola_hpl_frame_t *f, const char *tool,
                           const char *arguments_json, bool ok,
                           const char *result_text, bool changed, bool shell) {
    if (!f || !tool || !*tool) return;
    trail_entry_t *e = &f->trail[f->total % HOLA_HPL_FRAME_TRAIL_MAX];
    memset(e, 0, sizeof(*e));
    e->seq = ++f->total;
    snprintf(e->tool, sizeof(e->tool), "%s", tool);
    pick_target(e->target, sizeof(e->target), arguments_json);
    e->args_hash = hash_arguments(arguments_json);
    e->ok = ok;
    e->changed = changed && ok;
    e->shell = shell;
    hola_hpl_frame_outcome(result_text, e->outcome, sizeof(e->outcome));
    if (e->changed) note_changed(f, e->target);
}

static void add_list(hola_sb_t *s, const char *label, const char *const *names) {
    if (!names || !names[0]) return;
    hola_sb_addf(s, " %s=", label);
    for (int i = 0; names[i]; i++) hola_sb_addf(s, "%s%s", i ? "," : "", names[i]);
}

/* Render with the newest `lines` trail entries. */
static char *render_lines(const hola_hpl_frame_t *f, const char *goal, const char *now,
                          const hola_task_plan_t *plan,
                          const char *const *plan_tools,
                          const char *const *history_tools, unsigned lines) {
    hola_sb_t s;
    hola_sb_init(&s);
    hola_sb_addf(&s, "§state\n");
    if (goal && *goal) {
        char g[200];
        shorten(g, sizeof(g), goal, 160);
        hola_sb_addf(&s, "goal: %s\n", g);
    }
    if (now && *now && !(goal && strcmp(goal, now) == 0)) {
        char g[200];
        shorten(g, sizeof(g), now, 160);
        hola_sb_addf(&s, "now: %s\n", g);
    }
    if (plan && plan->task_count) {
        size_t done = 0;
        const char *next = NULL;
        for (size_t i = 0; i < plan->task_count; i++) {
            if (plan->tasks[i].status == HOLA_TASK_DONE) done++;
            else if (!next && plan->tasks[i].title) next = plan->tasks[i].title;
        }
        char nx[100];
        shorten(nx, sizeof(nx), next ? next : "", 80);
        if (next) hola_sb_addf(&s, "plan: %zu/%zu done, next: %s\n", done, plan->task_count, nx);
        else      hola_sb_addf(&s, "plan: %zu/%zu done\n", done, plan->task_count);
        if (done == plan->task_count)
            hola_sb_addf(&s, "plan: all tasks done - reply with the result and stop\n");
    }
    if (f && f->changed_n) {
        hola_sb_addf(&s, "changed:");
        for (unsigned i = 0; i < f->changed_n; i++) hola_sb_addf(&s, "%s %s", i ? "," : "", f->changed[i]);
        hola_sb_addf(&s, "\n");
    }
    unsigned have = f ? (f->total < HOLA_HPL_FRAME_TRAIL_MAX ? f->total : HOLA_HPL_FRAME_TRAIL_MAX) : 0;
    if (lines > have) lines = have;
    if (lines) {
        unsigned omitted = f->total - lines;
        hola_sb_addf(&s, "did:\n");
        if (omitted) hola_sb_addf(&s, " (%u earlier steps archived)\n", omitted);
        for (unsigned i = f->total - lines; i < f->total; i++) {
            const trail_entry_t *e = &f->trail[i % HOLA_HPL_FRAME_TRAIL_MAX];
            hola_sb_addf(&s, " %u %s%s%s %s%s%s\n", e->seq, e->tool, e->target[0] ? " " : "",
                   e->target, e->ok ? "ok" : "ERR", e->outcome[0] ? ": " : "", e->outcome);
        }
        /* Same tool, no edits, many times in a row: say so. */
        unsigned run = 0;
        for (unsigned i = f->total; i > f->total - lines; i--) {
            const trail_entry_t *e = &f->trail[(i - 1) % HOLA_HPL_FRAME_TRAIL_MAX];
            const trail_entry_t *last = &f->trail[(f->total - 1) % HOLA_HPL_FRAME_TRAIL_MAX];
            if (e->changed || !e->shell || strcmp(e->tool, last->tool) != 0) break;
            run++;
        }
        if (run >= 6)
            hola_sb_addf(&s, "warn: last %u shell calls are all %s with no edits. If their results already answer "
                       "the question, stop and report to the user instead of probing again.\n",
                   run, f->trail[(f->total - 1) % HOLA_HPL_FRAME_TRAIL_MAX].tool);
        /* Same non-shell tool with the same arguments, no edits, again and again. */
        const trail_entry_t *last = &f->trail[(f->total - 1) % HOLA_HPL_FRAME_TRAIL_MAX];
        unsigned same = 0;
        if (!last->shell && !last->changed) {
            for (unsigned i = f->total; i > f->total - lines; i--) {
                const trail_entry_t *e = &f->trail[(i - 1) % HOLA_HPL_FRAME_TRAIL_MAX];
                if (e->changed || e->shell || strcmp(e->tool, last->tool) != 0 ||
                    e->args_hash != last->args_hash)
                    break;
                same++;
            }
        }
        if (same >= HOLA_HPL_FRAME_REPEAT_WARN)
            hola_sb_addf(&s, "warn: last %u %s calls repeat the same arguments with no edits. Use the result "
                       "you already have, or change the approach, instead of repeating it.\n",
                   same, last->tool);
    }
    if ((plan_tools && plan_tools[0]) || (history_tools && history_tools[0])) {
        hola_sb_addf(&s, "tools:");
        add_list(&s, "plan", plan_tools);
        add_list(&s, "history", history_tools);
        hola_sb_addf(&s, "\n");
    }
    if (f && f->total > lines)
        hola_sb_addf(&s, "note: older steps are archived; search history before repeating one.\n");
    return hola_sb_take(&s);
}

char *hola_hpl_frame_render(const hola_hpl_frame_t *f, const char *goal, const char *now,
                            const hola_task_plan_t *plan,
                            const char *const *plan_tools,
                            const char *const *history_tools, unsigned max_tokens) {
    if (!max_tokens) max_tokens = HOLA_HPL_FRAME_DEFAULT_TOKENS;
    unsigned lines = f ? (f->total < HOLA_HPL_FRAME_TRAIL_MAX ? f->total : HOLA_HPL_FRAME_TRAIL_MAX) : 0;
    for (;;) {
        char *out = render_lines(f, goal, now, plan, plan_tools, history_tools, lines);
        if (!out) return NULL;
        if (lines == 0 || hola_hpl_estimate_tokens(out) <= max_tokens) return out;
        free(out);
        lines--;
    }
}
