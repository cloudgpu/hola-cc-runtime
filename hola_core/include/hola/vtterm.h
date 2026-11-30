/* vtterm.h — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/*
 * vtterm.h — Headless VT/ANSI screen emulator for rendering captured
 * terminal output as its settled visible frame.
 *
 * Two entry points:
 *   - vtterm_collapse_cr(): cheap single-pass fix for plain output that
 *     only uses carriage-return overstrike (progress bars). Keeps full
 *     scrollback; preserves \n structure and SGR colour bytes.
 *   - vtterm (struct): a real fixed-size screen grid for output that is
 *     screen-oriented (cursor addressing, erases, the alternate screen).
 */

#ifndef HOLA_VTTERM_H
#define HOLA_VTTERM_H

#include <stddef.h>
#include <stdbool.h>

/* Collapse carriage-return overstrike within each physical line:
 *   "12%\r45%\r100%"  -> "100%"
 *   "loading...\rdone" -> "done...."   (shorter write leaves the tail)
 * A trailing CSI-K (erase to end of line) after the last \r truncates the
 * line at the cursor, so "12345\r99\x1b[K" -> "99". All other bytes,
 * including \n and SGR sequences, are passed through untouched.
 * Returns a newly allocated string; caller frees. NULL only on OOM. */
char *vtterm_collapse_cr(const char *s);

/* --- full screen emulator ------------------------------------------- */

typedef struct vtterm vtterm;

/* New screen, `cols` x `rows`, filled with blanks. Both clamped to >= 1.
 * The grid is fixed height, like a real terminal: content past the last
 * row scrolls the top away. */
vtterm *vtterm_new(int cols, int rows);
void    vtterm_free(vtterm *vt);

/* Feed captured output. May be called repeatedly; parser state persists. */
void    vtterm_feed(vtterm *vt, const char *buf, size_t len);

/* True if the stream ever switched to the alternate screen (DECSET 1049/
 * 47/1047). Callers use this to decide the alt frame is the whole story. */
bool    vtterm_saw_altscreen(const vtterm *vt);

/* The visible screen as UTF-8 text, rows joined by '\n'. Per-row trailing
 * whitespace and trailing blank rows are trimmed. When `with_color`, the
 * minimal SGR sequences needed to reproduce cell colours are emitted.
 * Returns a newly allocated string; caller frees. */
char   *vtterm_render(const vtterm *vt, bool with_color);

#endif /* HOLA_VTTERM_H */
