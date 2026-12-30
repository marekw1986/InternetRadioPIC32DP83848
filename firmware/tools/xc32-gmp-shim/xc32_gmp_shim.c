/* LD_PRELOAD shim: XC32 v5.00/v6.00 statically link a GMP built for BMI2/ADX
 * CPUs. Redirect those functions, in memory, to the system libgmp.so.10. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static const char *const names[] = {
#define X(n) n,
#include "syms.h"
};
__attribute__((constructor)) static void init(void)
{
    void *exe = dlopen(NULL, RTLD_NOW);
    if (!exe || !dlsym(exe, "__gmpz_sizeinbase")) return;   /* not cc1/cc1plus/lto1 */
    Dl_info di; struct link_map *lm = NULL;
    if (!dladdr1(dlsym(exe, "__gmpz_sizeinbase"), &di, (void **)&lm, RTLD_DL_LINKMAP) ||
        !lm || lm->l_name[0]) return;                       /* only the main program */
    void *lib = dlopen("libgmp.so.10", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "xc32_gmp_shim: %s\n", dlerror()); return; }
    int dbg = getenv("XC32_GMP_SHIM_DEBUG") != NULL, done = 0;
    long pg = sysconf(_SC_PAGESIZE);
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        uint8_t *from = dlsym(exe, names[i]); void *to = dlsym(lib, names[i]);
        const ElfW(Sym) *sym = NULL;
        if (!from) continue;
        if (!to || to == (void *)from || !dladdr1(from, &di, (void **)&sym, RTLD_DL_SYMENT) ||
            !sym ||
            /* tiny functions: only if 16-aligned, so padding follows them */
            (sym->st_size < 14 && ((uintptr_t)from & 15))) {
            if (dbg) fprintf(stderr, "skip %s size=%ld lib=%p\n", names[i], sym ? (long)sym->st_size : -1L, to);
            continue;
        }
        uint8_t j[14] = {0xff, 0x25, 0, 0, 0, 0};           /* jmp *0(%rip) */
        memcpy(j + 6, &to, 8);
        uintptr_t a = (uintptr_t)from & -pg, e = ((uintptr_t)from + 14 + pg - 1) & -pg;
        if (mprotect((void *)a, e - a, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("xc32_gmp_shim: mprotect"); return; }
        memcpy(from, j, 14);
        mprotect((void *)a, e - a, PROT_READ | PROT_EXEC);
        done++;
    }
    if (dbg) fprintf(stderr, "patched %d\n", done);
}
