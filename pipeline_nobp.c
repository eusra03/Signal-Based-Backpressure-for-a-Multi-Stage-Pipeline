// PART 2: source -> [q1] -> process -> [q2] -> sink, NO backpressure.
// The process stage is slower than the source, so q1 keeps growing.
#include <stdio.h>
#include <unistd.h>
#include <stdatomic.h>
#include "ringbuf.h"
#include "util.h"

#define N_ITEMS     2000
#define SOURCE_US   1000    // source makes 1 item every 1 ms
#define PROCESS_US  2000    // process takes 2 ms per item (slower!)

static ringbuf_t q1, q2;
static long long latency[N_ITEMS];
static atomic_int sink_done = 0;

static void *source(void *arg) {
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = { .id = i, .t_created_ns = now_ns() };
        rb_push(&q1, it);
        usleep(SOURCE_US);
    }
    return NULL;
}

static void *process(void *arg) {
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = rb_pop(&q1);
        usleep(PROCESS_US);          // pretend to do slow work
        rb_push(&q2, it);
    }
    return NULL;
}

static void *sink(void *arg) {
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = rb_pop(&q2);
        latency[i] = now_ns() - it.t_created_ns;   // end-to-end latency
    }
    atomic_store(&sink_done, 1);
    return NULL;
}

int main(void) {
    rb_init(&q1, 4096);   // huge: effectively never blocks
    rb_init(&q2, 4096);

    pthread_t ts, tp, tk;
    long long t0 = now_ns();
    pthread_create(&ts, NULL, source,  NULL);
    pthread_create(&tp, NULL, process, NULL);
    pthread_create(&tk, NULL, sink,    NULL);

    // main thread = observer: print queue depth every 500 ms
    while (!atomic_load(&sink_done)) {
        usleep(500000);
        printf("t=%.1fs  q1 depth=%zu\n", (now_ns() - t0) / 1e9, rb_count(&q1));
    }
    pthread_join(ts, NULL); pthread_join(tp, NULL); pthread_join(tk, NULL);

    print_latency_stats(latency, N_ITEMS);
    rb_destroy(&q1); rb_destroy(&q2);
    return 0;
}
