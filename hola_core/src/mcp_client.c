/* mcp_client.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/*
 * mcp_client.c — Model Context Protocol client for Hola Agent.
 *
 * Implements stdio transport for MCP servers: spawns a child process,
 * speaks JSON-RPC 2.0 over its stdin/stdout, and exposes tool discovery
 * and invocation.
 */

#include "hola/mcp_client.h"
#include "hola/fs.h"
#include "hola/hola_dir.h"
#include "hola/http_ca.h"
#include "hola/http_transport.h"
#include "hola/str.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include <time.h>

#define MCP_BUF_SIZE 65536
/* Hard cap on a single stdio JSON-RPC line. Screenshot/image results are
 * base64 blobs of several MB, so the read buffer grows on demand up to
 * this; anything larger is almost certainly a runaway server. */
#define MCP_MAX_LINE_SIZE (256u * 1024u * 1024u)
#define MCP_FALLBACK_TIMEOUT_MS (30 * 60 * 1000)

static int mcp_default_timeout_ms(void) {
    const char *v = getenv("HOLA_MCP_TIMEOUT_MS");
    if (!v || !*v) return MCP_FALLBACK_TIMEOUT_MS;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v || *end != '\0' || n < 1000 || n > 21600000)
        return MCP_FALLBACK_TIMEOUT_MS;
    return (int)n;
}

struct hola_mcp_server {
    char *name;
    char *url;
    char **headers;
    bool http_transport;
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    int next_id;
    char *last_error;
    char *read_buf;      /* grows on demand, see read_line() */
    size_t read_cap;
    size_t read_len;
    bool desynchronized;
    bool stale_fragment;
};

typedef struct {
    bool (*cancelled)(void *);
    void *userdata;
} mcp_cancel_t;

static bool mcp_cancelled(const mcp_cancel_t *cancel) {
    return cancel && cancel->cancelled && cancel->cancelled(cancel->userdata);
}

static long long monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int mcp_curl_abort_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                             curl_off_t ultotal, curl_off_t ulnow) {
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    return mcp_cancelled((const mcp_cancel_t *)clientp) ? 1 : 0;
}

typedef struct {
    char *data;
    size_t size;
} http_buf_t;

static void set_error(hola_mcp_server_t *s, const char *fmt, ...) {
    if (!s) return;
    free(s->last_error);
    s->last_error = malloc(512);
    if (!s->last_error) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->last_error, 512, fmt, ap);
    va_end(ap);
}

static void clear_error(hola_mcp_server_t *s) {
    if (!s) return;
    free(s->last_error);
    s->last_error = NULL;
}

static size_t http_write_cb(void *contents, size_t size, size_t nmemb, void *userdata) {
    size_t realsize = size * nmemb;
    http_buf_t *buf = (http_buf_t *)userdata;
    char *p = realloc(buf->data, buf->size + realsize + 1);
    if (!p) return 0;
    buf->data = p;
    memcpy(buf->data + buf->size, contents, realsize);
    buf->size += realsize;
    buf->data[buf->size] = '\0';
    return realsize;
}

static cJSON *parse_http_json_or_sse(hola_mcp_server_t *s, const char *body) {
    if (!body) return NULL;
    const char *p = body;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '{' || *p == '[') return cJSON_Parse(p);

    const char *line = body;
    while (line && *line) {
        const char *next = strchr(line, '\n');
        size_t len = next ? (size_t)(next - line) : strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
        if (len >= 5 && strncmp(line, "data:", 5) == 0) {
            const char *data = line + 5;
            size_t data_len = len - 5;
            while (data_len > 0 && (*data == ' ' || *data == '\t')) {
                data++;
                data_len--;
            }
            if (data_len == 6 && strncmp(data, "[DONE]", 6) == 0) {
                line = next ? next + 1 : NULL;
                continue;
            }
            char *tmp = malloc(data_len + 1);
            if (!tmp) return NULL;
            memcpy(tmp, data, data_len);
            tmp[data_len] = '\0';
            cJSON *json = cJSON_Parse(tmp);
            free(tmp);
            if (json) return json;
        }
        line = next ? next + 1 : NULL;
    }
    set_error(s, "remote server returned invalid JSON/SSE");
    return NULL;
}

/* Oversized screenshot/base64 replies can grow a server receive buffer
 * toward MCP_MAX_LINE_SIZE. Keeping that spare capacity until process exit
 * is retained memory, not an unreachable leak, but can still freeze a small
 * machine. Release or shrink it as soon as the buffered bytes no longer need it. */
static void release_oversized_read_buffer(hola_mcp_server_t *s) {
    if (!s || !s->read_buf || s->read_cap <= MCP_BUF_SIZE * 4u) return;
    if (s->read_len == 0) {
        free(s->read_buf);
        s->read_buf = NULL;
        s->read_cap = 0;
        return;
    }
    size_t target = MCP_BUF_SIZE;
    while (target <= s->read_len && target < MCP_MAX_LINE_SIZE / 2u)
        target *= 2u;
    if (target <= s->read_len) target = s->read_len + 1u;
    if (target >= s->read_cap) return;
    char *nb = realloc(s->read_buf, target);
    if (nb) {
        s->read_buf = nb;
        s->read_cap = target;
    }
}

/* Read one newline-terminated JSON-RPC message from a stdio server. The
 * buffer is heap-allocated and grows as needed (up to MCP_MAX_LINE_SIZE)
 * because tool results carrying images can be many MB on one line. On any
 * error the pending buffer is discarded so a single oversized/garbled
 * message can't poison every subsequent call on the same server. */
static char *read_line(hola_mcp_server_t *s, int timeout_ms,
                       const mcp_cancel_t *cancel) {
    if (!s || s->stdout_fd < 0) return NULL;

    struct pollfd pfd = { .fd = s->stdout_fd, .events = POLLIN };
    size_t scan_from = 0;
    long long deadline = monotonic_ms() + timeout_ms;

    for (;;) {
        if (mcp_cancelled(cancel)) {
            if (s->read_len > 0) s->stale_fragment = true;
            s->read_len = 0;
            set_error(s, "interrupted while waiting for server response");
            return NULL;
        }
        /* Scan the unread part of the buffer for a newline. */
        for (size_t i = scan_from; i < s->read_len; i++) {
            if (s->read_buf[i] == '\n') {
                char *line = malloc(i + 1);
                if (!line) { s->read_len = 0; release_oversized_read_buffer(s); return NULL; }
                memcpy(line, s->read_buf, i);
                line[i] = '\0';
                /* Shift remaining buffer. */
                size_t rest = s->read_len - (i + 1);
                memmove(s->read_buf, s->read_buf + i + 1, rest);
                s->read_len = rest;
                if (s->read_buf && rest < s->read_cap) s->read_buf[rest] = '\0';
                release_oversized_read_buffer(s);
                return line;
            }
        }
        scan_from = s->read_len;

        /* Need more data - make room first. */
        if (s->read_len + 1 >= s->read_cap) {
            if (s->read_cap >= MCP_MAX_LINE_SIZE) {
                s->read_len = 0;
                release_oversized_read_buffer(s);
                set_error(s, "server sent line exceeding %u MB limit",
                          (unsigned)(MCP_MAX_LINE_SIZE / (1024 * 1024)));
                return NULL;
            }
            size_t ncap = s->read_cap ? s->read_cap * 2 : MCP_BUF_SIZE;
            if (ncap > MCP_MAX_LINE_SIZE) ncap = MCP_MAX_LINE_SIZE;
            char *nb = realloc(s->read_buf, ncap);
            if (!nb) {
                s->read_len = 0;
                release_oversized_read_buffer(s);
                set_error(s, "out of memory growing read buffer");
                return NULL;
            }
            s->read_buf = nb;
            s->read_cap = ncap;
        }

        long long remaining = deadline - monotonic_ms();
        if (remaining <= 0) {
            s->read_len = 0;
            set_error(s, "timeout waiting for server response");
            return NULL;
        }
        int ready = poll(&pfd, 1, remaining < 100 ? (int)remaining : 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            s->read_len = 0;
            set_error(s, "poll failed: %s", strerror(errno));
            return NULL;
        }
        if (ready == 0) continue;

        ssize_t n = read(s->stdout_fd, s->read_buf + s->read_len,
                         s->read_cap - s->read_len - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            s->read_len = 0;
            set_error(s, "read failed: %s", strerror(errno));
            return NULL;
        }
        if (n == 0) {
            s->read_len = 0;
            set_error(s, "server closed stdout");
            return NULL;
        }
        s->read_len += (size_t)n;
        s->read_buf[s->read_len] = '\0';
    }
}

static int send_json(hola_mcp_server_t *s, cJSON *json, int timeout_ms,
                     const mcp_cancel_t *cancel) {
    if (!s || s->stdin_fd < 0) return -1;
    char *text = cJSON_PrintUnformatted(json);
    if (!text) return -1;
    size_t len = strlen(text);
    char *buf = malloc(len + 3);
    if (!buf) { free(text); return -1; }
    memcpy(buf, text, len);
    buf[len] = '\n';
    buf[len + 1] = '\0';
    free(text);

    int old_flags = fcntl(s->stdin_fd, F_GETFL);
    if (old_flags < 0 || fcntl(s->stdin_fd, F_SETFL, old_flags | O_NONBLOCK) < 0) {
        free(buf);
        set_error(s, "could not make server pipe interruptible");
        return -1;
    }
    long long deadline = monotonic_ms() + timeout_ms;
    size_t off = 0;
    int rc = 0;
    while (off < len + 1) {
        if (mcp_cancelled(cancel)) {
            set_error(s, "interrupted while sending server request");
            rc = -1;
            break;
        }
        ssize_t n = write(s->stdin_fd, buf + off, len + 1 - off);
        if (n == 0) {
            set_error(s, "server pipe closed while sending request");
            rc = -1;
            break;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                long long remaining = deadline - monotonic_ms();
                if (remaining <= 0) {
                    set_error(s, "timeout sending server request");
                    rc = -1;
                    break;
                }
                struct pollfd pfd = { .fd = s->stdin_fd, .events = POLLOUT };
                (void)poll(&pfd, 1, remaining < 100 ? (int)remaining : 100);
                continue;
            }
            set_error(s, "write failed: %s", strerror(errno));
            rc = -1;
            break;
        }
        off += (size_t)n;
    }
    (void)fcntl(s->stdin_fd, F_SETFL, old_flags);
    free(buf);
    return rc;
}

static cJSON *send_http_request(hola_mcp_server_t *s, cJSON *req, int timeout_ms,
                                const mcp_cancel_t *cancel) {
    if (!s || !s->url || !req) return NULL;
    char *body = cJSON_PrintUnformatted(req);
    if (!body) return NULL;

    CURL *curl = curl_easy_init();
    hola_curl_apply_ca_bundle(curl);
    if (!curl) {
        free(body);
        set_error(s, "curl initialization failed");
        return NULL;
    }

    http_buf_t resp = {0};
    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: application/json, text/event-stream");
    if (s->headers) {
        for (char **h = s->headers; *h; h++) hdrs = curl_slist_append(hdrs, *h);
    }

    curl_easy_setopt(curl, CURLOPT_URL, s->url);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    if (cancel && cancel->cancelled) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, mcp_curl_abort_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);
    }

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(body);

    if (rc != CURLE_OK) {
        if (mcp_cancelled(cancel)) set_error(s, "interrupted while waiting for remote server");
        else set_error(s, "remote request failed: %s", curl_easy_strerror(rc));
        free(resp.data);
        return NULL;
    }
    if (status < 200 || status >= 300) {
        set_error(s, "remote HTTP %ld: %.360s", status, resp.data ? resp.data : "");
        free(resp.data);
        return NULL;
    }

    cJSON *json = parse_http_json_or_sse(s, resp.data);
    free(resp.data);
    return json;
}

static cJSON *send_request(hola_mcp_server_t *s, const char *method,
                           const cJSON *params, int timeout_ms,
                           const mcp_cancel_t *cancel) {
    if (!s || !method) return NULL;
    clear_error(s);
    if (s->desynchronized) {
        set_error(s, "server connection needs restart after an interrupted call");
        return NULL;
    }
    if (mcp_cancelled(cancel)) {
        set_error(s, "interrupted before server request");
        return NULL;
    }

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    int request_id = s->next_id++;
    cJSON_AddNumberToObject(req, "id", request_id);
    cJSON_AddStringToObject(req, "method", method);
    if (params) cJSON_AddItemToObject(req, "params", cJSON_Duplicate(params, true));

    if (s->http_transport) {
        cJSON *resp = send_http_request(s, req, timeout_ms, cancel);
        cJSON_Delete(req);
        if (!resp) return NULL;

        cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
        if (err && !cJSON_IsNull(err)) {
            cJSON *msg = cJSON_GetObjectItemCaseSensitive(err, "message");
            set_error(s, "server error: %s",
                      cJSON_IsString(msg) ? msg->valuestring : "unknown");
            cJSON_Delete(resp);
            return NULL;
        }

        cJSON *result = cJSON_GetObjectItemCaseSensitive(resp, "result");
        if (!result) {
            set_error(s, "server response missing result");
            cJSON_Delete(resp);
            return NULL;
        }
        cJSON *dup = cJSON_Duplicate(result, true);
        cJSON_Delete(resp);
        return dup;
    }

    if (send_json(s, req, timeout_ms, cancel) != 0) {
        cJSON_Delete(req);
        s->desynchronized = true;
        return NULL;
    }
    cJSON_Delete(req);

    /* Skip non-JSON lines (some servers still write chatter on stdout). */
    for (;;) {
        char *line = read_line(s, timeout_ms, cancel);
        if (!line) return NULL;

        const char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p != '{' && *p != '[') {
            free(line);
            continue;
        }

        cJSON *resp = cJSON_Parse(line);
        free(line);
        if (!resp) {
            if (s->stale_fragment) {
                s->stale_fragment = false;
                continue;
            }
            set_error(s, "server returned invalid JSON");
            return NULL;
        }

        /* Ignore unrelated notifications until we get our response. */
        cJSON *id = cJSON_GetObjectItemCaseSensitive(resp, "id");
        if (!cJSON_IsNumber(id) || id->valueint != request_id) {
            cJSON_Delete(resp);
            continue;
        }
        s->stale_fragment = false;

        cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
        if (err && !cJSON_IsNull(err)) {
            cJSON *msg = cJSON_GetObjectItemCaseSensitive(err, "message");
            set_error(s, "server error: %s",
                      cJSON_IsString(msg) ? msg->valuestring : "unknown");
            cJSON_Delete(resp);
            return NULL;
        }

        cJSON *result = cJSON_GetObjectItemCaseSensitive(resp, "result");
        if (!result) {
            set_error(s, "server response missing result");
            cJSON_Delete(resp);
            return NULL;
        }
        cJSON *dup = cJSON_Duplicate(result, true);
        cJSON_Delete(resp);
        return dup;
    }
}

hola_mcp_server_t *hola_mcp_server_spawn(const char *command,
                                          char **args,
                                          char **env,
                                          const char *name) {
    if (!command || !command[0]) return NULL;

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) return NULL;

    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        return NULL;
    }

    if (pid == 0) {
        /* Child */
        close(in_pipe[1]);
        close(out_pipe[0]);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        /* Keep stderr separate from the JSON-RPC pipe. Proxies like
         * mcp-remote log progress to stderr; if merged into stdout, Hola
         * reads log lines as RPC and the handshake fails.
         *
         * "Separate from the pipe" used to mean "left inherited from
         * hola-coder's own stderr" - which meant every MCP server's
         * Python `logging` output (INFO/WARNING/ERROR, httpx request
         * logs, etc.) printed straight into the user's terminal on every
         * startup. Redirect to a per-server log file instead: still
         * inspectable, no longer noise. */
        close(in_pipe[0]);
        close(out_pipe[1]);
        {
            int redirected = 0;
            const char *home = hola_home_dir();
            if (home && *home) {
                char logdir[PATH_MAX];
                snprintf(logdir, sizeof(logdir), "%s/.hola/logs", home);
                mkdir(logdir, 0755); /* fine if it already exists */
                char logpath[PATH_MAX];
                snprintf(logpath, sizeof(logpath), "%.4000s/mcp-%.64s.log", logdir,
                         (name && *name) ? name : "server");
                int lf = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (lf >= 0) {
                    dup2(lf, STDERR_FILENO);
                    close(lf);
                    redirected = 1;
                }
            }
            if (!redirected) {
                int devnull = open("/dev/null", O_WRONLY);
                if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
            }
        }

        /* Apply optional extra env vars. */
        if (env) {
            for (char **e = env; *e; e++) putenv(*e);
        }

        execvp(command, args ? args : (char *[]){(char *)command, NULL});
        _exit(127);
    }

    /* Parent */
    close(in_pipe[0]);
    close(out_pipe[1]);

    hola_mcp_server_t *s = calloc(1, sizeof(*s));
    if (!s) {
        close(in_pipe[1]);
        close(out_pipe[0]);
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    s->name = strdup(name ? name : command);
    s->pid = pid;
    s->stdin_fd = in_pipe[1];
    s->stdout_fd = out_pipe[0];
    s->next_id = 1;
    return s;
}

hola_mcp_server_t *hola_mcp_server_connect_http(const char *url,
                                                 char **headers,
                                                 const char *name) {
    if (!url || !*url) return NULL;
    hola_mcp_server_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->name = strdup(name ? name : url);
    s->url = strdup(url);
    s->headers = hola_str_array_dup((const char *const *)headers);
    s->http_transport = true;
    s->pid = -1;
    s->stdin_fd = -1;
    s->stdout_fd = -1;
    s->next_id = 1;
    if (!s->name || !s->url) {
        hola_mcp_server_stop(s);
        return NULL;
    }
    return s;
}

void hola_mcp_server_stop(hola_mcp_server_t *s) {
    if (!s) return;
    if (s->stdin_fd >= 0) close(s->stdin_fd);
    if (s->stdout_fd >= 0) close(s->stdout_fd);
    if (s->pid > 0) {
        kill(s->pid, SIGTERM);
        int status;
        waitpid(s->pid, &status, 0);
    }
    free(s->name);
    free(s->url);
    free(s->read_buf);
    hola_str_array_free(s->headers);
    free(s->last_error);
    free(s);
}

bool hola_mcp_server_alive(const hola_mcp_server_t *s) {
    if (s && s->http_transport) return true;
    if (!s || s->pid <= 0) return false;
    int status;
    pid_t r = waitpid(s->pid, &status, WNOHANG);
    return r == 0;
}

int hola_mcp_server_initialize(hola_mcp_server_t *s) {
    if (!s) return -1;
    cJSON *params = cJSON_Parse(
        "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"hola\",\"version\":\"0.5.19\"}}");
    if (!params) return -1;
    cJSON *res = send_request(s, "initialize", params, mcp_default_timeout_ms(), NULL);
    cJSON_Delete(params);
    if (!res) return -1;
    cJSON_Delete(res);

    /* Send initialized notification. */
    cJSON *note = cJSON_CreateObject();
    cJSON_AddStringToObject(note, "jsonrpc", "2.0");
    cJSON_AddStringToObject(note, "method", "notifications/initialized");
    send_json(s, note, mcp_default_timeout_ms(), NULL);
    cJSON_Delete(note);
    return 0;
}

cJSON *hola_mcp_server_list_tools(hola_mcp_server_t *s) {
    if (!s) return NULL;
    return send_request(s, "tools/list", NULL, mcp_default_timeout_ms(), NULL);
}

cJSON *hola_mcp_server_call_tool(hola_mcp_server_t *s,
                                  const char *tool_name,
                                  const cJSON *arguments) {
    return hola_mcp_server_call_tool_cancellable(s, tool_name, arguments, NULL, NULL);
}

cJSON *hola_mcp_server_call_tool_cancellable(hola_mcp_server_t *s,
                                              const char *tool_name,
                                              const cJSON *arguments,
                                              bool (*cancelled)(void *),
                                              void *cancel_userdata) {
    if (!s || !tool_name) return NULL;
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "name", tool_name);
    if (arguments) cJSON_AddItemToObject(params, "arguments", cJSON_Duplicate(arguments, true));
    mcp_cancel_t cancel = { cancelled, cancel_userdata };
    cJSON *res = send_request(s, "tools/call", params, mcp_default_timeout_ms(), &cancel);
    cJSON_Delete(params);
    return res;
}

const char *hola_mcp_server_last_error(const hola_mcp_server_t *s) {
    return s ? s->last_error : NULL;
}

void hola_mcp_merge_config_file(cJSON *servers, const char *path) {
    if (!cJSON_IsObject(servers) || !path || !*path) return;
    if (!hola_fs_is_file(path)) return;
    char *data = hola_read_file(path, 0, NULL);
    if (!data) return;
    cJSON *j = cJSON_Parse(data);
    free(data);
    if (!j) return;
    cJSON *s = cJSON_GetObjectItemCaseSensitive(j, "servers");
    if (cJSON_IsObject(s)) {
        cJSON *item;
        cJSON_ArrayForEach(item, s) {
            if (!cJSON_IsObject(item)) continue;
            /* A later file wins for same-named servers. */
            if (cJSON_GetObjectItem(servers, item->string)) {
                cJSON_DeleteItemFromObject(servers, item->string);
            }
            cJSON_AddItemToObject(servers, item->string, cJSON_Duplicate(item, true));
        }
    }
    cJSON_Delete(j);
}
