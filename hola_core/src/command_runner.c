/*
 * command_runner.c — Safer subprocess execution with timeout and output limits.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/command_runner.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void hola_command_result_free(hola_command_result_t *r) {
    if (!r) return;
    free(r->output);
    free(r->blocked_reason);
    free(r);
}

static unsigned now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (unsigned)(tv.tv_sec * 1000ULL + tv.tv_usec / 1000);
    }
    return (unsigned)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000);
}

static hola_command_result_t *blocked_result(hola_command_risk_t risk,
                                              const char *reason) {
    hola_command_result_t *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->exit_code = -1;
    r->blocked = true;
    r->risk = risk;
    r->blocked_reason = strdup(reason);
    return r;
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

hola_command_result_t *hola_command_run(const char *command,
                                        const hola_command_options_t *options) {
    hola_command_options_t opt = options ? *options : hola_command_options_default();
    if (opt.timeout_ms == 0) opt.timeout_ms = 30u * 60u * 1000u;
    if (opt.max_output_bytes == 0) opt.max_output_bytes = 128 * 1024;

    if (!command || !*command) {
        return blocked_result(HOLA_RISK_SAFE, "empty command");
    }

    if (opt.risk == HOLA_RISK_DANGEROUS && opt.block_dangerous) {
        return blocked_result(HOLA_RISK_DANGEROUS,
                              "DANGEROUS command blocked by policy");
    }
    if (hola_command_risk_needs_approval(opt.risk)) {
        if (opt.on_approval_required) {
            char reason[128];
            snprintf(reason, sizeof(reason),
                     "%s command requires explicit approval",
                     hola_command_risk_name(opt.risk));
            if (!opt.on_approval_required(command, opt.risk, reason,
                                           opt.approval_userdata)) {
                return blocked_result(opt.risk, "approval denied by callback");
            }
        } else if (opt.require_approval) {
            char reason[128];
            snprintf(reason, sizeof(reason),
                     "%s command requires approval but no callback was provided",
                     hola_command_risk_name(opt.risk));
            return blocked_result(opt.risk, reason);
        }
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return blocked_result(HOLA_RISK_SAFE, "pipe creation failed");
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return blocked_result(HOLA_RISK_SAFE, "fork failed");
    }

    if (pid == 0) {
        /* Child */
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
        if (opt.capture_stderr) {
            if (dup2(pipefd[1], STDERR_FILENO) < 0) _exit(126);
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        if (pipefd[1] != STDOUT_FILENO && pipefd[1] != STDERR_FILENO)
            close(pipefd[1]);

        if (opt.cwd && chdir(opt.cwd) != 0) _exit(125);

        if (opt.env) {
            for (char **p = opt.env; *p; p++) {
                char *eq = strchr(*p, '=');
                if (eq) {
                    *eq = '\0';
                    setenv(*p, eq + 1, 1);
                    *eq = '=';
                }
            }
        }

        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }

    /* Parent */
    close(pipefd[1]);
    set_nonblocking(pipefd[0]);

    hola_command_result_t *res = calloc(1, sizeof(*res));
    if (!res) {
        close(pipefd[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    res->risk = opt.risk;

    size_t cap = 4096;
    res->output = malloc(cap);
    if (!res->output) {
        close(pipefd[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        free(res);
        return NULL;
    }

    unsigned start = now_ms();
    size_t total = 0;
    bool draining = false;
    char buf[4096];

    for (;;) {
        unsigned elapsed = now_ms() - start;
        if (elapsed >= opt.timeout_ms) {
            res->timed_out = true;
            kill(pid, SIGTERM);
            /* Give it a brief grace period */
            struct timespec ts = {0, 100000000}; /* 100ms */
            nanosleep(&ts, NULL);
            kill(pid, SIGKILL);
            break;
        }

        struct pollfd pfd = {.fd = pipefd[0], .events = POLLIN};
        int remaining = (int)(opt.timeout_ms - elapsed);
        if (remaining < 0) remaining = 0;
        int pret = poll(&pfd, 1, remaining);
        if (pret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pret == 0) {
            /* Timeout */
            res->timed_out = true;
            kill(pid, SIGTERM);
            struct timespec ts = {0, 100000000};
            nanosleep(&ts, NULL);
            kill(pid, SIGKILL);
            break;
        }

        if (pfd.revents & POLLIN) {
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                break;
            }
            if (n == 0) break;

            if (!draining) {
                size_t add = (size_t)n;
                if (total + add > opt.max_output_bytes) {
                    add = opt.max_output_bytes - total;
                    res->truncated = true;
                    draining = true;
                }
                if (add > 0) {
                    if (total + add >= cap) {
                        size_t new_cap = cap * 2;
                        while (new_cap <= total + add) new_cap *= 2;
                        char *tmp = realloc(res->output, new_cap);
                        if (!tmp) {
                            res->truncated = true;
                            draining = true;
                        } else {
                            res->output = tmp;
                            cap = new_cap;
                        }
                    }
                    if (!draining) {
                        memcpy(res->output + total, buf, add);
                        total += add;
                    }
                }
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR)) break;
    }

    /* Drain any remaining output */
    for (;;) {
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n <= 0) break;
        if (!draining && total < opt.max_output_bytes) {
            size_t add = (size_t)n;
            if (total + add > opt.max_output_bytes) {
                add = opt.max_output_bytes - total;
                res->truncated = true;
                draining = true;
            }
            if (total + add >= cap) {
                size_t new_cap = cap * 2;
                char *tmp = realloc(res->output, new_cap);
                if (!tmp) {
                    res->truncated = true;
                    draining = true;
                } else {
                    res->output = tmp;
                    cap = new_cap;
                }
            }
            if (!draining) {
                memcpy(res->output + total, buf, add);
                total += add;
            }
        }
    }
    close(pipefd[0]);

    int status;
    pid_t w = waitpid(pid, &status, 0);
    if (w < 0) {
        res->exit_code = -1;
    } else if (WIFEXITED(status)) {
        res->exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res->exit_code = 128 + WTERMSIG(status);
        res->killed = true;
    } else {
        res->exit_code = -1;
    }

    res->output_len = total;
    if (res->output) res->output[total] = '\0';
    res->runtime_ms = now_ms() - start;

    return res;
}

static bool is_shell_keyword(const char *s) {
    static const char *kw[] = {
        "if", "then", "else", "elif", "fi", "for", "while", "until",
        "do", "done", "case", "esac", "function", "select", "time", NULL
    };
    for (const char **k = kw; *k; k++) {
        if (strcmp(s, *k) == 0) return true;
    }
    return false;
}

bool hola_command_exists(const char *cmd) {
    if (!cmd || !*cmd) return false;

    /* Only verify simple command tokens.  Punctuation-heavy or quoted tokens
     * may be shell syntax; trust the model rather than retrying. */
    for (const char *p = cmd; *p; p++) {
        if (!isalnum((unsigned char)*p) &&
            *p != '_' && *p != '-' && *p != '.' && *p != '/') {
            return true;
        }
    }

    char check[4096];
    snprintf(check, sizeof(check), "command -v '%s' >/dev/null 2>&1", cmd);
    hola_command_options_t opt = hola_command_options_default();
    opt.timeout_ms = 5000;
    opt.max_output_bytes = 1;
    opt.capture_stderr = false;

    hola_command_result_t *r = hola_command_run(check, &opt);
    if (!r) return true; /* be permissive on internal errors */
    bool exists = r->exit_code == 0 && !r->blocked && !r->timed_out && !r->killed;
    hola_command_result_free(r);
    return exists;
}

char *hola_command_first_token(const char *cmdline) {
    if (!cmdline || !*cmdline) return NULL;
    char *buf = strdup(cmdline);
    if (!buf) return NULL;

    char *save = NULL;
    char *tok = strtok_r(buf, " \t\n\r", &save);
    while (tok) {
        /* Skip common prefixes that are not the actual command. */
        if (strcmp(tok, "sudo") == 0 || strcmp(tok, "doas") == 0 ||
            strcmp(tok, "env") == 0 || strcmp(tok, "nice") == 0 ||
            strcmp(tok, "nohup") == 0 || strcmp(tok, "time") == 0 ||
            strcmp(tok, "sh") == 0 || strcmp(tok, "bash") == 0 ||
            strcmp(tok, "zsh") == 0 || strcmp(tok, "fish") == 0) {
            tok = strtok_r(NULL, " \t\n\r", &save);
            continue;
        }
        /* Skip variable assignments like VAR=value. */
        if (strchr(tok, '=') != NULL) {
            tok = strtok_r(NULL, " \t\n\r", &save);
            continue;
        }
        /* Shell constructs are not simple commands; do not verify them. */
        if (is_shell_keyword(tok)) {
            free(buf);
            return NULL;
        }
        char *out = strdup(tok);
        free(buf);
        return out;
    }
    free(buf);
    return NULL;
}
