/* tests/alloc_fail.c - host-only (glibc/dlfcn) LD_PRELOAD allocation fault
 * injector for tests/setters_oom.sh. Exactly one allocation per process
 * (the MOTIRIS_OOM_SWEEP'th malloc/calloc/realloc since process start)
 * fails and everything else passes through to the real allocator. A crash,
 * abort or unexpected exit tells the sweep driver the OOM contract broke.
 *
 * Classic bootstrap handling: dlsym() itself allocates while resolving the
 * real allocator functions, so recursion during resolution is served from
 * a fixed private arena and never counted; free() of arena memory is a
 * no-op. Test infrastructure only - production core code paths remain
 * pure C11 and know nothing about this shim. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef void *(*real_malloc_t)(size_t);
typedef void *(*real_calloc_t)(size_t, size_t);
typedef void *(*real_realloc_t)(void *, size_t);
typedef void (*real_free_t)(void *);

static real_malloc_t real_malloc_;
static real_calloc_t real_calloc_;
static real_realloc_t real_realloc_;
static real_free_t real_free_;

static long fail_nth = -2; /* -2 = unread, <=0 = disabled */
static long counted;
static int resolving;

static long fail_target(void) {
  if (fail_nth == -2) {
    const char *s = getenv("MOTIRIS_OOM_SWEEP");
    fail_nth = (s && *s) ? strtol(s, NULL, 10) : 0;
  }
  return fail_nth;
}

static char arena[32768];
static size_t arena_used;

static int in_arena(const void *p) {
  return (const char *)p >= arena && (const char *)p < arena + sizeof arena;
}

static void *arena_take(size_t n) {
  /* shim misbehaviour, not a product failure: never happens in practice */
  if (arena_used + n > sizeof arena) raise(SIGABRT);
  void *p = arena + arena_used;
  arena_used += (n + 15) & ~(size_t)15;
  return p;
}

static void resolve_all(void) {
  if (real_malloc_) return;
  if (resolving) return;
  resolving = 1;
  real_malloc_ = (real_malloc_t)dlsym(RTLD_NEXT, "malloc");
  real_calloc_ = (real_calloc_t)dlsym(RTLD_NEXT, "calloc");
  real_realloc_ = (real_realloc_t)dlsym(RTLD_NEXT, "realloc");
  real_free_ = (real_free_t)dlsym(RTLD_NEXT, "free");
  resolving = 0;
  if (!real_malloc_ || !real_calloc_ || !real_realloc_ || !real_free_)
    raise(SIGABRT);
}

/* Fail exactly the MOTIRIS_OOM_SWEEP'th product-visible allocation. */
static int hit(void) {
  return fail_target() > 0 && ++counted == fail_nth;
}

void *malloc(size_t n) {
  if (!real_malloc_) resolve_all();
  if (resolving) return arena_take(n ? n : 1);
  if (hit()) return NULL;
  return real_malloc_(n);
}

void *calloc(size_t n, size_t s) {
  if (!real_calloc_) resolve_all();
  if (resolving) return arena_take(n && s ? n * s : 1);
  if (hit()) return NULL;
  return real_calloc_(n, s);
}

void *realloc(void *p, size_t n) {
  if (!real_realloc_) resolve_all();
  if (resolving) {
    /* realloc of live non-arena memory during bootstrap does not occur in
     * the sweep scenario; arena memory is returned unmodified instead. */
    return in_arena(p) ? p : arena_take(n ? n : 1);
  }
  if (hit()) return NULL;
  return real_realloc_(p, n);
}

void free(void *p) {
  if (!p || in_arena(p)) return;
  if (!real_free_) return; /* pre-resolution free: stay quiet, test process */
  real_free_(p);
}
