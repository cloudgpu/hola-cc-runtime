/*
 * rt_main.c — Process entry for compiled executables (libraries do without it).
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "hl_rt.h"
#include "gc.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

void hl_agents_describe(void) __attribute__((weak));

static uintptr_t g_stack_top, g_stack_limit;

static void on_segv(int sig, siginfo_t *si, void *ctx) {
    (void)ctx;
    uintptr_t a = (uintptr_t)si->si_addr;
    if (g_stack_limit && a < g_stack_top && g_stack_top - a <= g_stack_limit + (1u << 20)) {
        static const char msg[] = "panic: stack overflow (recursion too deep)\n";
        ssize_t w = write(2, msg, sizeof(msg) - 1);
        (void)w;
        _exit(2);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_stack_guard(void *top) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) return;
    static char alt[64 * 1024];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof(alt), .ss_flags = 0};
    if (sigaltstack(&ss, NULL) != 0) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return;
    g_stack_top = (uintptr_t)top;
    g_stack_limit = (uintptr_t)rl.rlim_cur;
}

int main(int argc, char **argv) {
    GC_INIT();
    install_stack_guard(&argc);
    hl_rt_decrypt_strings();
    hl_rt_set_args(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--hola-agents") == 0) {
        if (hl_agents_describe) hl_agents_describe();
        else puts("[]");
        return 0;
    }
    hl_fn_main();
    fflush(stdout);
    return 0;
}
