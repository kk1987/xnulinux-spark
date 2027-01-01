// Lets one process of the hosted macOS read kern.hv_vmm_present as 1. Text recognition (Live Text, Photos' OCR) asks for
// the Neural Engine alone unless it believes it is in a virtual machine; then it uses the CPU. docs/setup.md, section 6,
// says how to have mediaanalysisd load this. Don't set the sysctl to 1 for the whole system: AMFI, AirDrop and
// WindowServer depend on the 0.
//
// Build: clang -O2 -dynamiclib -arch arm64 -arch arm64e -o hvvmm.dylib hvvmm.c
// For tests: HVVMM_LOG=1 prints who asks; HVVMM_ONLY=<substring> answers 1 only to images whose path contains it.
// arm64e signs the return address, so it is stripped before dladdr.
#include <sys/sysctl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <dlfcn.h>
#include <ptrauth.h>
static int hv(const char *n, void *o, size_t *l, void *w, size_t wl) {
  int rc = sysctlbyname(n, o, l, w, wl);
  if (rc || !n || !o || !l || *l < sizeof(int) || strcmp(n, "kern.hv_vmm_present")) return rc;
  const char *only = getenv("HVVMM_ONLY");
  Dl_info f = {0};
  if (only) dladdr(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address), &f);
  int hit = !only || (f.dli_fname && strstr(f.dli_fname, only));
  if (hit) *(int *)o = 1;
  if (getenv("HVVMM_LOG")) fprintf(stderr, "## vmm asked by %s -> %d\n", f.dli_fname ? strrchr(f.dli_fname, '/') + 1 : "?", hit);
  return 0;
}
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *a, *b; } ip = {(const void *)hv, (const void *)sysctlbyname};
