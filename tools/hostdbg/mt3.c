// Interpose __fortify_fail to capture the offender's stack, then die as usual.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
void __fortify_fail(const char *msg) {
    static void* (*real_abort)(void) = 0;
    void* frames[20];
    int n = backtrace(frames, 20);
    char** syms = backtrace_symbols(frames, n);
    FILE* f = fopen("/tmp/opencode/mt/fort.log", "w");
    if (f) {
        fprintf(f, "FORTIFY: %s\n", msg);
        for (int i = 0; i < n; i++) fprintf(f, "  #%d %s\n", i, syms[i]);
        fclose(f);
    }
    if (!real_abort) real_abort = dlsym(RTLD_NEXT, "abort");
    real_abort();
}
