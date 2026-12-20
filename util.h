#ifndef UTIL_H
#define UTIL_H
#include <time.h>
#include <stdio.h>
#include <stdlib.h>

static inline long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int cmp_ll(const void *a, const void *b) {
    long long x = *(const long long *)a, y = *(const long long *)b;
    return (x > y) - (x < y);
}

// Sort the latency array and print p50 / p99 / max (in milliseconds)
static inline void print_latency_stats(long long *lat, int n) {
    qsort(lat, n, sizeof(long long), cmp_ll);
    printf("latency ms:  p50=%.1f  p99=%.1f  max=%.1f\n",
           lat[n / 2] / 1e6, lat[(int)(n * 0.99)] / 1e6, lat[n - 1] / 1e6);
}
#endif
