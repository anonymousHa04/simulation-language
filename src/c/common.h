/* Shared helpers for the C implementation (SPEC.md section 0). */
#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

/* ---- xorshift32 RNG (SPEC 0.1) ---------------------------------------- */

typedef struct {
    uint32_t state;
} XorShift32;

static inline XorShift32 rng_new(uint32_t seed) {
    XorShift32 r = {seed};
    return r;
}

static inline uint32_t rng_next(XorShift32 *r) {
    uint32_t x = r->state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    r->state = x;
    return x;
}

static inline double rng_f64(XorShift32 *r) {
    return (double)(rng_next(r) >> 8) / 16777216.0;
}

/* ---- FNV-1a 32 (SPEC 1, hashing) -------------------------------------- */

#define FNV_OFFSET 2166136261u
#define FNV_PRIME 16777619u

static inline uint32_t fnv1a32_update(uint32_t h, const uint8_t *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= data[i];
        h *= FNV_PRIME;
    }
    return h;
}

/* ---- double bit pattern ------------------------------------------------ */

static inline uint64_t f64_bits(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

/* ---- monotonic clock --------------------------------------------------- */

/* macOS: CLOCK_UPTIME_RAW via clock_gettime_nsec_np gives true ns resolution
 * (CLOCK_MONOTONIC there is only microsecond-granular) and excludes sleep.
 * Elsewhere fall back to CLOCK_MONOTONIC. */
static inline int64_t now_ns(void) {
#ifdef __APPLE__
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

/* ---- counting allocator -------------------------------------------------
 * Every heap allocation made by benchmark code goes through these wrappers.
 * They abort on out-of-memory, so callers never check for NULL.
 * The counters are plain globals: all allocations happen on the main thread.
 */

extern uint64_t g_alloc_count;
extern uint64_t g_alloc_bytes;

void *xmalloc(size_t n);
void *xcalloc(size_t count, size_t size);
void *xrealloc(void *p, size_t n);
void xfree(void *p);

#endif /* BENCH_COMMON_H */
