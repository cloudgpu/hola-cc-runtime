/* cli_helpers.h — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
#ifndef HOLA_CLI_HELPERS_H
#define HOLA_CLI_HELPERS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Read the entire contents of a file into a newly allocated NUL-terminated
 * string. Returns NULL on error. Caller must free the returned pointer. */
char *hola_cli_read_file(const char *path);

/* Tee all subsequent stdout and stderr output to both the terminal and the
 * given file. Output continues to be printed normally. Returns 0 on success,
 * -1 on error. This function must be called before any output is produced. */
int hola_cli_tee_output(const char *path);

/* Clean a raw model response for hola-suggest.  Strips markdown fences, XML
 * tags, thinking blocks, and pseudo-function-call wrappers.  Returns a newly
 * allocated string with the first non-empty line, or NULL if nothing usable
 * remains (e.g. the model emitted only a bare shell name).  Caller frees the
 * returned pointer. */
char *hola_cli_clean_suggest_result(const char *raw);

/* Return non-zero if the first whitespace-separated token of cmd exists as an
 * executable on this system, otherwise 0. */
int hola_cli_command_exists(const char *cmd);

/* ------------------------------------------------------------------ */
/* Terminal color helpers                                             */
/* ------------------------------------------------------------------ */

/* Non-zero if ANSI color should be used for stderr output: stderr is a TTY
 * and NO_COLOR / HOLA_NO_COLOR are not set. Cached after first call. */
int hola_cli_color_enabled(void);

/* Same as hola_cli_color_enabled() but checks stdout's TTY state instead
 * of stderr's - use this for anything printed to stdout (e.g. streamed
 * assistant content), since the two can differ (one piped, one not). */
int hola_cli_stdout_color_enabled(void);

/* Wrap `text` in the given SGR code (e.g. "32" for green) when color is
 * enabled, otherwise return `text` unchanged. Returns a pointer into a
 * small internal rotating buffer pool - safe for use as an immediate
 * fprintf argument, not for storage. */
const char *hola_cli_colorize(const char *sgr_code, const char *text);

#define HOLA_SGR_DIM     "2"
#define HOLA_SGR_RED     "31"
#define HOLA_SGR_GREEN   "32"
#define HOLA_SGR_YELLOW  "33"
#define HOLA_SGR_CYAN    "36"
#define HOLA_SGR_MAGENTA "35"
#define HOLA_SGR_BLUE    "34"

#ifdef __cplusplus
}
#endif

#endif /* HOLA_CLI_HELPERS_H */
