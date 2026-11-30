/* vtterm.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/*
 * vtterm.c — Headless VT/ANSI screen emulator. See hola/vtterm.h.
 *
 * The parser covers the subset that captured build/test/git/pager output
 * actually uses: C0 control chars, CSI cursor motion + erases + SGR +
 * scroll region + line/char insert/delete, DEC private modes for autowrap
 * and the alternate screen, OSC (consumed), and charset selection
 * (consumed). It is not a conformant terminal — no wide chars, no sixel,
 * no mouse, no reflow on resize.
 */

#include "hola/vtterm.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* vtterm_collapse_cr                                                  */
/* ------------------------------------------------------------------ */

char *vtterm_collapse_cr(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *out = malloc(n + 1);
    if (!out) return NULL;

    size_t olen = 0;       /* bytes written / end of current line       */
    size_t line_start = 0; /* index in out where current line begins    */
    size_t cur = 0;        /* write cursor within [line_start, olen]     */

    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];

        if (c == '\r') {
            cur = line_start;
            continue;
        }
        if (c == '\n') {
            if (cur > olen) olen = cur;
            out[olen++] = '\n';
            line_start = cur = olen;
            continue;
        }
        if (c == 0x1b && i + 1 < n && s[i + 1] == '[') {
            /* Scan the CSI sequence. */
            size_t j = i + 2;
            while (j < n && ((unsigned char)s[j] < 0x40 || (unsigned char)s[j] > 0x7e))
                j++;
            char final = (j < n) ? s[j] : '\0';
            if (final == 'K') {
                /* erase to end of line (params 0 / empty) → truncate    */
                bool zero = true;
                for (size_t k = i + 2; k < j; k++)
                    if (s[k] != '0') { zero = false; break; }
                if (zero) {
                    if (cur < olen) olen = cur;
                    i = j;
                    continue;
                }
            }
            /* Pass every other CSI sequence through verbatim.           */
            size_t seqlen = (final ? j + 1 : j) - i;
            memcpy(out + cur, s + i, seqlen);
            cur += seqlen;
            if (cur > olen) olen = cur;
            i += seqlen - 1;
            continue;
        }

        out[cur++] = (char)c;
        if (cur > olen) olen = cur;
    }
    if (cur > olen) olen = cur;
    out[olen] = '\0';
    return out;
}

/* ------------------------------------------------------------------ */
/* vtterm screen                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char     bytes[4]; /* UTF-8, not NUL-terminated */
    unsigned char len; /* 0 → treat as a blank space */
    unsigned char fg;  /* 0 default, else 30-37 / 90-97 */
    unsigned char bg;  /* 0 default, else 40-47 / 100-107 */
    unsigned char bold;
} vtcell;

typedef struct {
    vtcell *cells;         /* cols * rows */
    int cx, cy;            /* cursor */
    int scroll_top, scroll_bot;
    int save_cx, save_cy;
} vtgrid;

typedef enum { ST_GROUND, ST_ESC, ST_CSI, ST_OSC, ST_CHARSET } vtstate;

struct vtterm {
    int cols, rows;
    vtgrid primary, alt;
    vtgrid *g;             /* active grid */
    bool in_alt;
    bool saw_alt;
    bool autowrap;

    vtstate state;
    char params[64];
    size_t nparams;

    /* pending UTF-8 continuation */
    unsigned char utf[4];
    int utf_have, utf_need;

    unsigned char cur_fg, cur_bg, cur_bold;
};

static void grid_init(vtgrid *gd, int cols, int rows) {
    gd->cells = calloc((size_t)cols * rows, sizeof(vtcell));
    gd->cx = gd->cy = 0;
    gd->scroll_top = 0;
    gd->scroll_bot = rows - 1;
    gd->save_cx = gd->save_cy = 0;
}

static void grid_clear(vtterm *vt, vtgrid *gd) {
    memset(gd->cells, 0, (size_t)vt->cols * vt->rows * sizeof(vtcell));
}

vtterm *vtterm_new(int cols, int rows) {
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    vtterm *vt = calloc(1, sizeof(*vt));
    if (!vt) return NULL;
    vt->cols = cols;
    vt->rows = rows;
    grid_init(&vt->primary, cols, rows);
    grid_init(&vt->alt, cols, rows);
    if (!vt->primary.cells || !vt->alt.cells) {
        vtterm_free(vt);
        return NULL;
    }
    vt->g = &vt->primary;
    vt->autowrap = true;
    vt->state = ST_GROUND;
    return vt;
}

void vtterm_free(vtterm *vt) {
    if (!vt) return;
    free(vt->primary.cells);
    free(vt->alt.cells);
    free(vt);
}

bool vtterm_saw_altscreen(const vtterm *vt) { return vt && vt->saw_alt; }

/* --- primitives --------------------------------------------------- */

static vtcell *cell_at(vtterm *vt, int x, int y) {
    return &vt->g->cells[(size_t)y * vt->cols + x];
}

static void blank_cell(vtcell *c) {
    memset(c, 0, sizeof(*c));
}

static void erase_range(vtterm *vt, int x0, int y0, int x1, int y1) {
    for (int y = y0; y <= y1; y++)
        for (int x = (y == y0 ? x0 : 0); x <= (y == y1 ? x1 : vt->cols - 1); x++)
            blank_cell(cell_at(vt, x, y));
}

static void scroll_up(vtterm *vt, int n) {
    vtgrid *gd = vt->g;
    int top = gd->scroll_top, bot = gd->scroll_bot;
    if (n < 1) return;
    if (n > bot - top + 1) n = bot - top + 1;
    for (int y = top; y <= bot - n; y++)
        memcpy(&gd->cells[(size_t)y * vt->cols],
               &gd->cells[(size_t)(y + n) * vt->cols],
               (size_t)vt->cols * sizeof(vtcell));
    for (int y = bot - n + 1; y <= bot; y++)
        memset(&gd->cells[(size_t)y * vt->cols], 0, (size_t)vt->cols * sizeof(vtcell));
}

static void scroll_down(vtterm *vt, int n) {
    vtgrid *gd = vt->g;
    int top = gd->scroll_top, bot = gd->scroll_bot;
    if (n < 1) return;
    if (n > bot - top + 1) n = bot - top + 1;
    for (int y = bot; y >= top + n; y--)
        memcpy(&gd->cells[(size_t)y * vt->cols],
               &gd->cells[(size_t)(y - n) * vt->cols],
               (size_t)vt->cols * sizeof(vtcell));
    for (int y = top; y < top + n; y++)
        memset(&gd->cells[(size_t)y * vt->cols], 0, (size_t)vt->cols * sizeof(vtcell));
}

static void line_feed(vtterm *vt) {
    vtgrid *gd = vt->g;
    if (gd->cy == gd->scroll_bot)
        scroll_up(vt, 1);
    else if (gd->cy < vt->rows - 1)
        gd->cy++;
}

static void reverse_line_feed(vtterm *vt) {
    vtgrid *gd = vt->g;
    if (gd->cy == gd->scroll_top)
        scroll_down(vt, 1);
    else if (gd->cy > 0)
        gd->cy--;
}

static void put_glyph(vtterm *vt, const unsigned char *b, int len) {
    vtgrid *gd = vt->g;
    if (gd->cx >= vt->cols) {
        if (vt->autowrap) { gd->cx = 0; line_feed(vt); }
        else gd->cx = vt->cols - 1;
    }
    vtcell *c = cell_at(vt, gd->cx, gd->cy);
    if (len > 4) len = 4;
    memcpy(c->bytes, b, (size_t)len);
    c->len = (unsigned char)len;
    c->fg = vt->cur_fg;
    c->bg = vt->cur_bg;
    c->bold = vt->cur_bold;
    gd->cx++;
}

static void clampxy(vtterm *vt) {
    vtgrid *gd = vt->g;
    if (gd->cx < 0) gd->cx = 0;
    if (gd->cx > vt->cols - 1) gd->cx = vt->cols - 1;
    if (gd->cy < 0) gd->cy = 0;
    if (gd->cy > vt->rows - 1) gd->cy = vt->rows - 1;
}

/* --- CSI param helpers ------------------------------------------- */

static int param_at(vtterm *vt, int idx, int deflt) {
    int seen = 0;
    const char *p = vt->params;
    if (*p == '?') p++;
    /* walk to the idx-th ';'-separated field */
    for (int i = 0; i < idx; i++) {
        const char *semi = strchr(p, ';');
        if (!semi) return deflt;
        p = semi + 1;
        seen = 1;
    }
    (void)seen;
    if (*p == '\0' || *p == ';') return deflt;
    int v = atoi(p);
    return v;
}

static bool params_private(vtterm *vt) { return vt->params[0] == '?'; }

/* --- alternate screen ------------------------------------------- */

static void enter_alt(vtterm *vt) {
    if (vt->in_alt) return;
    vt->in_alt = true;
    vt->saw_alt = true;
    vt->g = &vt->alt;
    grid_clear(vt, &vt->alt);
    vt->alt.cx = vt->alt.cy = 0;
    vt->alt.scroll_top = 0;
    vt->alt.scroll_bot = vt->rows - 1;
}

static void leave_alt(vtterm *vt) {
    if (!vt->in_alt) return;
    vt->in_alt = false;
    vt->g = &vt->primary;
}

/* --- SGR -------------------------------------------------------- */

static void apply_sgr(vtterm *vt) {
    const char *p = vt->params;
    if (*p == '\0') { vt->cur_fg = vt->cur_bg = vt->cur_bold = 0; return; }
    while (*p) {
        int v = atoi(p);
        if (v == 0) { vt->cur_fg = vt->cur_bg = vt->cur_bold = 0; }
        else if (v == 1) vt->cur_bold = 1;
        else if (v == 22) vt->cur_bold = 0;
        else if (v == 39) vt->cur_fg = 0;
        else if (v == 49) vt->cur_bg = 0;
        else if ((v >= 30 && v <= 37) || (v >= 90 && v <= 97)) vt->cur_fg = (unsigned char)v;
        else if ((v >= 40 && v <= 47) || (v >= 100 && v <= 107)) vt->cur_bg = (unsigned char)v;
        else if (v == 38 || v == 48) {
            /* 38;5;n  or 38;2;r;g;b — approximate by leaving colour as
             * is and skipping the extra fields. */
            const char *semi = strchr(p, ';');
            if (semi) { p = semi + 1; int mode = atoi(p);
                int skip = (mode == 5) ? 1 : (mode == 2) ? 3 : 0;
                for (int i = 0; i <= skip; i++) {
                    semi = strchr(p, ';');
                    if (!semi) { p = ""; break; }
                    p = semi + 1;
                }
                continue;
            }
        }
        const char *semi = strchr(p, ';');
        if (!semi) break;
        p = semi + 1;
    }
}

/* --- CSI dispatch --------------------------------------------- */

static void dispatch_csi(vtterm *vt, char final) {
    vtgrid *gd = vt->g;
    switch (final) {
    case 'A': gd->cy -= param_at(vt, 0, 1) < 1 ? 1 : param_at(vt, 0, 1); clampxy(vt); break;
    case 'B': gd->cy += param_at(vt, 0, 1) < 1 ? 1 : param_at(vt, 0, 1); clampxy(vt); break;
    case 'C': gd->cx += param_at(vt, 0, 1) < 1 ? 1 : param_at(vt, 0, 1); clampxy(vt); break;
    case 'D': gd->cx -= param_at(vt, 0, 1) < 1 ? 1 : param_at(vt, 0, 1); clampxy(vt); break;
    case 'E': gd->cx = 0; gd->cy += param_at(vt, 0, 1) < 1 ? 1 : param_at(vt, 0, 1); clampxy(vt); break;
    case 'F': gd->cx = 0; gd->cy -= param_at(vt, 0, 1) < 1 ? 1 : param_at(vt, 0, 1); clampxy(vt); break;
    case 'G': case '`': gd->cx = param_at(vt, 0, 1) - 1; clampxy(vt); break;
    case 'd': gd->cy = param_at(vt, 0, 1) - 1; clampxy(vt); break;
    case 'H': case 'f':
        gd->cy = param_at(vt, 0, 1) - 1;
        gd->cx = param_at(vt, 1, 1) - 1;
        clampxy(vt);
        break;
    case 'J': {
        int m = param_at(vt, 0, 0);
        if (m == 0) erase_range(vt, gd->cx, gd->cy, vt->cols - 1, vt->rows - 1);
        else if (m == 1) erase_range(vt, 0, 0, gd->cx, gd->cy);
        else erase_range(vt, 0, 0, vt->cols - 1, vt->rows - 1);
        break;
    }
    case 'K': {
        int m = param_at(vt, 0, 0);
        if (m == 0) erase_range(vt, gd->cx, gd->cy, vt->cols - 1, gd->cy);
        else if (m == 1) erase_range(vt, 0, gd->cy, gd->cx, gd->cy);
        else erase_range(vt, 0, gd->cy, vt->cols - 1, gd->cy);
        break;
    }
    case 'X': {
        int nn = param_at(vt, 0, 1); if (nn < 1) nn = 1;
        for (int x = gd->cx; x < gd->cx + nn && x < vt->cols; x++)
            blank_cell(cell_at(vt, x, gd->cy));
        break;
    }
    case 'P': { /* delete chars */
        int nn = param_at(vt, 0, 1); if (nn < 1) nn = 1;
        for (int x = gd->cx; x < vt->cols; x++) {
            if (x + nn < vt->cols) *cell_at(vt, x, gd->cy) = *cell_at(vt, x + nn, gd->cy);
            else blank_cell(cell_at(vt, x, gd->cy));
        }
        break;
    }
    case '@': { /* insert blanks */
        int nn = param_at(vt, 0, 1); if (nn < 1) nn = 1;
        for (int x = vt->cols - 1; x >= gd->cx; x--) {
            if (x - nn >= gd->cx) *cell_at(vt, x, gd->cy) = *cell_at(vt, x - nn, gd->cy);
            else blank_cell(cell_at(vt, x, gd->cy));
        }
        break;
    }
    case 'L': { /* insert lines at cursor row within scroll region */
        int nn = param_at(vt, 0, 1); if (nn < 1) nn = 1;
        int saved = gd->scroll_top; gd->scroll_top = gd->cy;
        if (gd->cy <= gd->scroll_bot) scroll_down(vt, nn);
        gd->scroll_top = saved;
        break;
    }
    case 'M': { /* delete lines */
        int nn = param_at(vt, 0, 1); if (nn < 1) nn = 1;
        int saved = gd->scroll_top; gd->scroll_top = gd->cy;
        if (gd->cy <= gd->scroll_bot) scroll_up(vt, nn);
        gd->scroll_top = saved;
        break;
    }
    case 'S': scroll_up(vt, param_at(vt, 0, 1)); break;
    case 'T': scroll_down(vt, param_at(vt, 0, 1)); break;
    case 'r': {
        int top = param_at(vt, 0, 1) - 1;
        int bot = param_at(vt, 1, vt->rows) - 1;
        if (top < 0) top = 0;
        if (bot > vt->rows - 1) bot = vt->rows - 1;
        if (top < bot) { gd->scroll_top = top; gd->scroll_bot = bot; }
        gd->cx = 0; gd->cy = 0;
        break;
    }
    case 'm': apply_sgr(vt); break;
    case 's': gd->save_cx = gd->cx; gd->save_cy = gd->cy; break;
    case 'u': gd->cx = gd->save_cx; gd->cy = gd->save_cy; clampxy(vt); break;
    case 'h': case 'l': {
        if (!params_private(vt)) break;
        int v = param_at(vt, 0, 0);
        bool set = (final == 'h');
        if (v == 1049 || v == 1047 || v == 47) { set ? enter_alt(vt) : leave_alt(vt); }
        else if (v == 7) vt->autowrap = set;
        /* 25 (cursor vis), 2004 (bracketed paste), others: ignored */
        break;
    }
    default: break;
    }
}

/* --- feed ------------------------------------------------------- */

static void feed_byte(vtterm *vt, unsigned char c);

void vtterm_feed(vtterm *vt, const char *buf, size_t len) {
    if (!vt || !buf) return;
    for (size_t i = 0; i < len; i++)
        feed_byte(vt, (unsigned char)buf[i]);
}

static void feed_byte(vtterm *vt, unsigned char c) {
    /* mid-UTF-8 continuation */
    if (vt->utf_need) {
        if ((c & 0xc0) == 0x80) {
            vt->utf[vt->utf_have++] = c;
            if (vt->utf_have == vt->utf_need) {
                put_glyph(vt, vt->utf, vt->utf_need);
                vt->utf_need = vt->utf_have = 0;
            }
            return;
        }
        /* malformed — drop pending, fall through to handle c */
        vt->utf_need = vt->utf_have = 0;
    }

    switch (vt->state) {
    case ST_GROUND:
        if (c == 0x1b) { vt->state = ST_ESC; return; }
        if (c == '\r') { vt->g->cx = 0; return; }
        if (c == '\n' || c == 0x0b || c == 0x0c) { vt->g->cx = 0; line_feed(vt); return; }
        if (c == '\b') { if (vt->g->cx > 0) vt->g->cx--; return; }
        if (c == '\t') {
            int nx = (vt->g->cx / 8 + 1) * 8;
            vt->g->cx = nx > vt->cols - 1 ? vt->cols - 1 : nx;
            return;
        }
        if (c == 0x07 || c < 0x20) return; /* other C0: ignore */
        if (c < 0x80) { unsigned char b = c; put_glyph(vt, &b, 1); return; }
        /* UTF-8 lead */
        if ((c & 0xe0) == 0xc0) { vt->utf_need = 2; }
        else if ((c & 0xf0) == 0xe0) { vt->utf_need = 3; }
        else if ((c & 0xf8) == 0xf0) { vt->utf_need = 4; }
        else { unsigned char b = c; put_glyph(vt, &b, 1); return; }
        vt->utf[0] = c; vt->utf_have = 1;
        return;

    case ST_ESC:
        switch (c) {
        case '[': vt->state = ST_CSI; vt->nparams = 0; vt->params[0] = '\0'; return;
        case ']': vt->state = ST_OSC; return;
        case '(': case ')': case '*': case '+': vt->state = ST_CHARSET; return;
        case '7': vt->g->save_cx = vt->g->cx; vt->g->save_cy = vt->g->cy; vt->state = ST_GROUND; return;
        case '8': vt->g->cx = vt->g->save_cx; vt->g->cy = vt->g->save_cy; clampxy(vt); vt->state = ST_GROUND; return;
        case 'M': reverse_line_feed(vt); vt->state = ST_GROUND; return;
        case 'D': line_feed(vt); vt->state = ST_GROUND; return;
        case 'E': vt->g->cx = 0; line_feed(vt); vt->state = ST_GROUND; return;
        case 'c': /* RIS full reset */
            grid_clear(vt, vt->g); vt->g->cx = vt->g->cy = 0;
            vt->cur_fg = vt->cur_bg = vt->cur_bold = 0;
            vt->state = ST_GROUND; return;
        default: vt->state = ST_GROUND; return;
        }

    case ST_CSI:
        if ((c >= 0x40 && c <= 0x7e)) {
            vt->params[vt->nparams] = '\0';
            dispatch_csi(vt, (char)c);
            vt->state = ST_GROUND;
            return;
        }
        /* parameter / intermediate bytes */
        if (vt->nparams + 1 < sizeof(vt->params))
            vt->params[vt->nparams++] = (char)c;
        return;

    case ST_OSC:
        /* terminated by BEL or ST (ESC \). Consume the ESC of ST here;
         * the trailing '\' lands in GROUND and is harmlessly printed as
         * a normal char only if ST was malformed. */
        if (c == 0x07) { vt->state = ST_GROUND; return; }
        if (c == 0x1b) { vt->state = ST_GROUND; return; }
        return;

    case ST_CHARSET:
        vt->state = ST_GROUND;
        return;
    }
}

/* --- render --------------------------------------------------- */

static void sgr_for(const vtcell *c, char *buf, size_t sz) {
    /* Emit a full reset then the cell's attrs, so callers never need to
     * track a running pen. */
    if (!c->fg && !c->bg && !c->bold) { snprintf(buf, sz, "\x1b[0m"); return; }
    char parts[32]; size_t o = 0;
    parts[0] = '\0';
    if (c->bold) o += (size_t)snprintf(parts + o, sizeof(parts) - o, "1;");
    if (c->fg)   o += (size_t)snprintf(parts + o, sizeof(parts) - o, "%d;", c->fg);
    if (c->bg)   o += (size_t)snprintf(parts + o, sizeof(parts) - o, "%d;", c->bg);
    if (o && parts[o - 1] == ';') parts[o - 1] = '\0';
    snprintf(buf, sz, "\x1b[0m\x1b[%sm", parts);
}

static bool cell_blank(const vtcell *c) {
    return c->len == 0 || (c->len == 1 && c->bytes[0] == ' ');
}

char *vtterm_render(const vtterm *vt, bool with_color) {
    if (!vt) return NULL;
    /* Once the stream has used the alternate screen, that frame is what
     * the user was looking at - render it even after the app switched
     * back on exit (a pager quitting), since the restored primary screen
     * is not what the command "showed". */
    const vtgrid *gd = vt->saw_alt ? &vt->alt : vt->g;

    /* last non-empty row */
    int last_row = -1;
    for (int y = 0; y < vt->rows; y++) {
        for (int x = 0; x < vt->cols; x++) {
            if (!cell_blank(&gd->cells[(size_t)y * vt->cols + x])) { last_row = y; break; }
        }
    }
    if (last_row < 0) return strdup("");

    size_t cap = (size_t)(last_row + 1) * (vt->cols * 20 + 2) + 16;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t o = 0;

    for (int y = 0; y <= last_row; y++) {
        const vtcell *row = &gd->cells[(size_t)y * vt->cols];
        int last_col = -1;
        for (int x = 0; x < vt->cols; x++)
            if (!cell_blank(&row[x])) last_col = x;

        unsigned char pf = 0, pb = 0, pbo = 0;
        bool pen_dirty = false;
        for (int x = 0; x <= last_col; x++) {
            const vtcell *c = &row[x];
            if (with_color && (c->fg != pf || c->bg != pb || c->bold != pbo)) {
                char sgr[48];
                sgr_for(c, sgr, sizeof(sgr));
                size_t sl = strlen(sgr);
                if (o + sl + 1 >= cap) break;
                memcpy(out + o, sgr, sl); o += sl;
                pf = c->fg; pb = c->bg; pbo = c->bold;
                pen_dirty = (pf || pb || pbo);
            }
            if (c->len == 0) { out[o++] = ' '; }
            else { memcpy(out + o, c->bytes, c->len); o += c->len; }
        }
        if (with_color && pen_dirty) {
            const char *r = "\x1b[0m";
            memcpy(out + o, r, 4); o += 4;
        }
        if (y < last_row) out[o++] = '\n';
    }
    out[o] = '\0';
    return out;
}
