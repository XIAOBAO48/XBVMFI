/*
 * cli/main.c — libpvm 的命令行驱动（用于本机 / CI 冒烟测试）
 *
 * 与旧版 main.c 的区别：所有 I/O 都走 pvm.h 的公开接口，
 * 因此这个二进制验证的东西和 iOS App 里跑的是同一份代码路径。
 */
#include "pvm.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern Pvm *g_dbg_pvm;

static void on_alarm(int sig)
{
    (void)sig;
    fprintf(stderr, "\n[HANG] 超时，insn=%llu pc=%llx\n",
            (unsigned long long)pvm_insn_count(g_dbg_pvm),
            (unsigned long long)pvm_pc(g_dbg_pvm));
    _exit(7);
}

int main(int argc, char **argv)
{
    const char *kernel = NULL, *disk = NULL, *append = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-kernel") && i + 1 < argc) kernel = argv[++i];
        else if (!strcmp(argv[i], "-disk") && i + 1 < argc) disk = argv[++i];
        else if (!strcmp(argv[i], "-append") && i + 1 < argc) append = argv[++i];
        else { fprintf(stderr, "usage: %s -kernel <Image> [-disk <img>] [-append cmdline]\n", argv[0]); return 1; }
    }
    if (!kernel) { fprintf(stderr, "need -kernel\n"); return 1; }

    Pvm *vm = pvm_create();
    if (!vm) { fprintf(stderr, "pvm_create failed\n"); return 1; }
    g_dbg_pvm = vm;
    if (pvm_init_from_files(vm, kernel, disk, append) != PVM_OK) {
        fprintf(stderr, "pvm_init failed\n");
        return 1;
    }

    const char *hang = getenv("PVM_HANG");
    if (hang) { signal(SIGALRM, on_alarm); alarm((unsigned)atoi(hang)); }

    char buf[8192];
    for (;;) {
        int rc = pvm_step(vm, 400000ULL, 4096);
        size_t n;
        while ((n = pvm_get_output(vm, buf, sizeof(buf))) > 0) {
            fwrite(buf, 1, n, stdout);
            fflush(stdout);
        }
        if (rc == PVM_HALTED) break;
        if (rc == PVM_ERR) break;

        /* 把 stdin 转发进 guest */
        struct pollfd p = { 0, POLLIN, 0 };
        if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) {
            char in[256];
            ssize_t k = read(0, in, sizeof(in));
            if (k > 0) pvm_send_input(vm, in, (size_t)k);
            else if (k == 0) pvm_send_input(vm, "\x04", 1);   /* EOF → Ctrl-D */
        }
    }
    fprintf(stderr, "\n[libpvm] halted, exit_code=%d\n", pvm_exit_code(vm));
    pvm_destroy(vm);
    return 0;
}