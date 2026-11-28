#include "common.h"

#include <stdio.h>
#include <stdlib.h>

uint64_t g_alloc_count = 0;
uint64_t g_alloc_bytes = 0;

static void oom(size_t n) {
    fprintf(stderr, "out of memory (%zu bytes)\n", n);
    exit(3);
}

void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p && n) oom(n);
    g_alloc_count++;
    g_alloc_bytes += n;
    return p;
}

void *xcalloc(size_t count, size_t size) {
    void *p = calloc(count, size);
    if (!p && count && size) oom(count * size);
    g_alloc_count++;
    g_alloc_bytes += count * size;
    return p;
}

/* Counts a realloc as one allocation of the new size. */
void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q && n) oom(n);
    g_alloc_count++;
    g_alloc_bytes += n;
    return q;
}

void xfree(void *p) { free(p); }
