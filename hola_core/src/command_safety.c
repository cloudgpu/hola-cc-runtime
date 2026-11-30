/*
 * command_safety.c — Command risk classification and secret redaction.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistributed it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hola/command_safety.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *hola_command_risk_name(hola_command_risk_t risk) {
    switch (risk) {
        case HOLA_RISK_SAFE: return "SAFE";
        case HOLA_RISK_LOW: return "LOW";
        case HOLA_RISK_MEDIUM: return "MEDIUM";
        case HOLA_RISK_HIGH: return "HIGH";
        case HOLA_RISK_DANGEROUS: return "DANGEROUS";
    }
    return "UNKNOWN";
}

bool hola_command_risk_needs_approval(hola_command_risk_t risk) {
    return risk == HOLA_RISK_MEDIUM || risk == HOLA_RISK_HIGH;
}

/* Case-insensitive substring search (ASCII). */
static bool stristr(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    size_t nlen = strlen(needle);
    size_t hlen = strlen(haystack);
    if (nlen > hlen) return false;
    for (size_t i = 0; i <= hlen - nlen; i++) {
        size_t j = 0;
        for (; j < nlen; j++) {
            if (tolower((unsigned char)haystack[i + j]) != tolower((unsigned char)needle[j]))
                break;
        }
        if (j == nlen) return true;
    }
    return false;
}

/* Return true if token is exactly cmd (case-insensitive), ignoring leading path. */
static bool is_cmd(const char *token, const char *cmd) {
    if (!token || !cmd) return false;
    const char *p = strrchr(token, '/');
    if (p) token = p + 1;
    size_t len = strlen(cmd);
    if (strncasecmp(token, cmd, len) != 0) return false;
    return token[len] == '\0' || token[len] == ' ' || token[len] == '\t';
}

/* Quick check for recursive/broad deletion patterns. */
static bool target_is_dangerous(const char *tok) {
    if (!tok || !*tok) return false;
    if (strcmp(tok, "/") == 0) return true;
    if (strcmp(tok, "~") == 0) return true;
    if (strncmp(tok, "~/", 2) == 0) return true;
    if (strcmp(tok, "/*") == 0) return true;
    if (strcmp(tok, "~/*") == 0) return true;
    return false;
}

static bool is_recursive_destructive(const char *cmd, const char *rest) {
    (void)cmd;
    if (!rest) return false;
    if (stristr(rest, " --no-preserve-root"))
        return true;
    bool has_recursive = stristr(rest, " -r") || stristr(rest, " -R") ||
                         stristr(rest, " -f");
    if (!has_recursive) return false;

    /* Tokenize and inspect targets */
    char *copy = strdup(rest);
    if (!copy) return false;
    bool dangerous = false;
    char *save = NULL;
    char *tok = strtok_r(copy, " \t", &save);
    while (tok) {
        if (target_is_dangerous(tok)) {
            dangerous = true;
            break;
        }
        tok = strtok_r(NULL, " \t", &save);
    }
    free(copy);
    return dangerous;
}

static hola_command_risk_t base_risk(const char *cmd) {
    if (!cmd || !*cmd) return HOLA_RISK_SAFE;

    /* Read-only / info commands */
    static const char *safe_cmds[] = {
        "ls", "pwd", "cat", "bat", "less", "more", "head", "tail", "grep", "rg",
        "find", "fd", "which", "whereis", "whoami", "id", "groups", "uname",
        "date", "uptime", "history", "env", "printenv", "echo", "printf",
        "stat", "file", "du", "df", "ps", "top", "htop", "pgrep", "pkill", /* pkill can kill */
        "git", "docker", "kubectl", "tmux", "screen", "vim", "nvim",
        "tmux", "sqlite3", "test", "[", "]",
        NULL
    };
    /* Build / test / run user code (can write build artifacts but expected) */
    static const char *low_cmds[] = {
        "make", "cmake", "ninja", "node", "npx",
        "python", "python3", "pytest", "tox", "cargo", "rustc", "go",
        "gradle", "mvn", "javac", "java", "bundle", "rake", "mix", "elixir",
        "mix", "swift", "xcodebuild", "dotnet", "csc", "php", "composer",
        "bash", "sh", "zsh", "fish", "./",
        NULL
    };
    /* File writes, package installs, service restarts, config edits */
    static const char *medium_cmds[] = {
        "cp", "mv", "rm", "install", "touch", "mkdir", "rmdir", "ln",
        "chmod", "chown", "chgrp", "setfacl", "chattr",
        "sed", "awk", "perl", "tee", "crontab",
        "tar", "unzip", "gzip", "gunzip", "zip", "7z", "rsync", "scp", "sftp",
        "curl", "wget", "http", "pip", "pip3", "gem",
        "apt", "apt-get", "dnf", "yum", "pacman", "zypper", "brew", "nix",
        "systemctl", "service", "rc-service", "launchctl",
        "git", "gh", "hub", "ssh", "ssh-copy-id",
        "nvim", "vim", "vi", "nano", "emacs",
        NULL
    };
    /* System/network/disk changes */
    static const char *high_cmds[] = {
        "sudo", "su", "doas", "pkexec", "sudoedit",
        "fdisk", "gdisk", "parted", "mkfs", "mkswap", "swapon", "swapoff",
        "dd", "hdparm", "smartctl", "fsck",
        "iptables", "nftables", "ufw", "firewalld",
        "sysctl", "modprobe", "insmod", "rmmod", "depmod",
        "mount", "umount", "mountpoint",
        "reboot", "shutdown", "halt", "poweroff", "init",
        "useradd", "usermod", "userdel", "groupadd", "groupmod", "groupdel",
        "passwd", "chpasswd", "chsh", "chfn",
        "apt-get", "dpkg", "rpm", "dnf", "yum", "pacman", "zypper",
        "ss", "netstat", "ip", "ifconfig", "route", "iw", "iwconfig",
        "nc", "netcat", "ncat", "telnet", "nmap", "masscan",
        "socat", "ssh", "sftp", "scp", "rsync",
        NULL
    };
    /* Always blocked by default */
    static const char *dangerous_cmds[] = {
        "mkfs", "mkfs.ext", "mkfs.xfs", "mkfs.btrfs", "mkfs.vfat", "mkfs.fat",
        "mke2fs", "tune2fs", "debugfs",
        "dd", "shred", "wipefs", "blkdiscard",
        "userdel", "groupdel", "deluser", "delgroup",
        "fsck", /* fsck on live root is dangerous */
        NULL
    };

    for (size_t i = 0; dangerous_cmds[i]; i++)
        if (is_cmd(cmd, dangerous_cmds[i])) return HOLA_RISK_DANGEROUS;
    for (size_t i = 0; high_cmds[i]; i++)
        if (is_cmd(cmd, high_cmds[i])) return HOLA_RISK_HIGH;
    for (size_t i = 0; medium_cmds[i]; i++)
        if (is_cmd(cmd, medium_cmds[i])) return HOLA_RISK_MEDIUM;
    for (size_t i = 0; low_cmds[i]; i++)
        if (is_cmd(cmd, low_cmds[i])) return HOLA_RISK_LOW;
    for (size_t i = 0; safe_cmds[i]; i++)
        if (is_cmd(cmd, safe_cmds[i])) return HOLA_RISK_SAFE;

    /* Unknown commands treated as LOW by default (could be user scripts) */
    return HOLA_RISK_LOW;
}

/* Look for tokens that escalate risk regardless of base command. */
static hola_command_risk_t modifier_risk(const char *command) {
    hola_command_risk_t risk = HOLA_RISK_SAFE;
    if (stristr(command, "sudo ") || stristr(command, "doas ") ||
        stristr(command, "pkexec ")) {
        risk = HOLA_RISK_HIGH;
    }
    if (stristr(command, "--no-preserve-root")) {
        return HOLA_RISK_DANGEROUS;
    }
    if (stristr(command, "mkfs ") || stristr(command, "mkfs.") ||
        stristr(command, "mke2fs ") || stristr(command, "wipefs ") ||
        stristr(command, "blkdiscard ")) {
        risk = HOLA_RISK_DANGEROUS;
    }
    if (stristr(command, "dd ") && stristr(command, " of=/dev")) {
        risk = HOLA_RISK_DANGEROUS;
    }
    if (stristr(command, "userdel ") || stristr(command, "groupdel ") ||
        stristr(command, "deluser ") || stristr(command, "delgroup ")) {
        risk = HOLA_RISK_DANGEROUS;
    }
    if (stristr(command, "apt-get upgrade") || stristr(command, "apt-get dist-upgrade") ||
        stristr(command, "dnf update") || stristr(command, "pacman -Syu") ||
        stristr(command, "zypper update") || stristr(command, "pacman -Syyu")) {
        if (risk < HOLA_RISK_HIGH) risk = HOLA_RISK_HIGH;
    }
    if (stristr(command, "reboot") || stristr(command, "shutdown") ||
        stristr(command, "halt") || stristr(command, "poweroff")) {
        if (risk < HOLA_RISK_HIGH) risk = HOLA_RISK_HIGH;
    }
    return risk;
}

/* Check command+subcommand pairs for read-only variants that should be SAFE. */
static bool is_read_only_git(const char *cmd) {
    return stristr(cmd, "git status") || stristr(cmd, "git diff") ||
           stristr(cmd, "git log") || stristr(cmd, "git show") ||
           stristr(cmd, "git branch") || stristr(cmd, "git tag") ||
           stristr(cmd, "git remote -v") || stristr(cmd, "git stash list") ||
           stristr(cmd, "git config --list") || stristr(cmd, "git ls-files");
}

static bool is_read_only_docker(const char *cmd) {
    return stristr(cmd, "docker ps") || stristr(cmd, "docker images") ||
           stristr(cmd, "docker inspect") || stristr(cmd, "docker logs") ||
           stristr(cmd, "docker network ls") || stristr(cmd, "docker volume ls");
}

static bool is_read_only_kubectl(const char *cmd) {
    return stristr(cmd, "kubectl get") || stristr(cmd, "kubectl describe") ||
           stristr(cmd, "kubectl logs") || stristr(cmd, "kubectl top");
}

hola_command_risk_t hola_command_classify(const char *command) {
    if (!command || !*command) return HOLA_RISK_SAFE;

    /* Copy and normalize newlines to spaces. */
    size_t len = strlen(command);
    char *work = malloc(len + 1);
    if (!work) return HOLA_RISK_HIGH;
    for (size_t i = 0; i < len; i++)
        work[i] = (command[i] == '\n' || command[i] == '\r') ? ' ' : command[i];
    work[len] = '\0';

    /* Extract first token for base risk. */
    char *s = work;
    while (*s && isspace((unsigned char)*s)) s++;
    char first[256] = {0};
    size_t k = 0;
    while (*s && !isspace((unsigned char)*s) && k < sizeof(first) - 1)
        first[k++] = *s++;
    first[k] = '\0';

    hola_command_risk_t risk = base_risk(first);
    hola_command_risk_t mod = modifier_risk(work);
    if (mod > risk) risk = mod;

    /* Read-only subcommands downgrade some tools. */
    if (risk > HOLA_RISK_SAFE) {
        if (is_read_only_git(work) || is_read_only_docker(work) ||
            is_read_only_kubectl(work)) {
            risk = HOLA_RISK_SAFE;
        }
    }

    /* npm/yarn/pnpm: safe build/test subcommands are LOW, otherwise MEDIUM */
    if (is_cmd(first, "npm") || is_cmd(first, "yarn") || is_cmd(first, "pnpm")) {
        if (stristr(work, " test") || stristr(work, " build") ||
            stristr(work, " run") || stristr(work, " start") ||
            stristr(work, " audit") || stristr(work, " ls") ||
            stristr(work, " list") || stristr(work, " info")) {
            if (risk > HOLA_RISK_LOW) risk = HOLA_RISK_LOW;
        } else {
            if (risk < HOLA_RISK_MEDIUM) risk = HOLA_RISK_MEDIUM;
        }
    }

    /* Recursive rm outside a narrow path is dangerous. */
    if (is_cmd(first, "rm") && is_recursive_destructive(first, work)) {
        risk = HOLA_RISK_DANGEROUS;
    } else if (is_cmd(first, "rm") &&
               (stristr(work, " -r") || stristr(work, " -R")) &&
               risk < HOLA_RISK_HIGH) {
        risk = HOLA_RISK_HIGH;
    }

    free(work);
    return risk;
}

/* Secret redaction patterns. Simple keyword + token replacement. */
char *hola_command_redact_secrets(const char *command) {
    if (!command) return NULL;
    char *out = strdup(command);
    if (!out) return NULL;

    static const char *sensitive_keys[] = {
        "api_key", "apikey", "api-key",
        "auth_token", "authtoken", "auth-token", "token",
        "access_token", "access-token",
        "secret", "secret_key", "secret-key", "client_secret",
        "password", "passwd", "pass",
        "bearer", "authorization",
        "ghp_", "github_token", "glpat-",
        "sk-", "sk_live_", "sk_test_",
        "AKIA", "ASIA",
        NULL
    };

    char *p = out;
    while (*p) {
        bool matched = false;
        for (size_t i = 0; sensitive_keys[i]; i++) {
            const char *key = sensitive_keys[i];
            size_t klen = strlen(key);
            /* Match key as prefix or as KEY=... */
            if (strncasecmp(p, key, klen) == 0) {
                const char *start = p;
                const char *end = p + klen;
                /* Skip whitespace or = after key */
                while (*end && isspace((unsigned char)*end)) end++;
                if (*end == '=' || *end == ':' || *end == ' ' || *end == '\t') {
                    if (*end == '=' || *end == ':') end++;
                    while (*end && isspace((unsigned char)*end)) end++;
                    /* Skip common value prefixes like 'Bearer ' */
                    if (strncasecmp(end, "bearer ", 7) == 0) end += 7;
                    else if (strncasecmp(end, "basic ", 6) == 0) end += 6;
                    /* Redact until whitespace, quote, or end */
                    const char *val_end = end;
                    while (*val_end && !isspace((unsigned char)*val_end) &&
                           *val_end != '"' && *val_end != '\'')
                        val_end++;
                    /* Replace [start, val_end) with key=[REDACTED] */
                    size_t prefix_len = start - out;
                    size_t suffix_len = strlen(val_end);
                    size_t new_len = prefix_len + klen + 12 + suffix_len;
                    char *tmp = malloc(new_len + 1);
                    if (!tmp) break;
                    memcpy(tmp, out, prefix_len);
                    memcpy(tmp + prefix_len, key, klen);
                    memcpy(tmp + prefix_len + klen, "=[REDACTED]", 11);
                    memcpy(tmp + prefix_len + klen + 11, val_end, suffix_len + 1);
                    free(out);
                    out = tmp;
                    p = out + prefix_len + klen + 11;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) p++;
    }
    return out;
}

char *hola_shell_quote(const char *arg) {
    if (!arg) return strdup("''");
    size_t n = strlen(arg);
    size_t quote_count = 0;
    for (size_t i = 0; i < n; i++) if (arg[i] == '\'') quote_count++;
    /* ' -> '\''  (replace each quote with quote-backslash-quote-quote) */
    size_t out_len = 1 + n + quote_count * 3 + 2;
    char *out = malloc(out_len);
    if (!out) return strdup("''");
    size_t off = 0;
    out[off++] = '\'';
    for (size_t i = 0; i < n; i++) {
        if (arg[i] == '\'') {
            out[off++] = '\'';
            out[off++] = '\\';
            out[off++] = '\'';
            out[off++] = '\'';
        } else {
            out[off++] = arg[i];
        }
    }
    out[off++] = '\'';
    out[off] = '\0';
    return out;
}
