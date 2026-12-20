// PART 3: same pipeline, now WITH backpressure using signals.
// When q1 is too full, the process stage sends SIGUSR1 to the source
// (throttle). When q1 drains, it sends SIGUSR2 (release).
#define _GNU_SOURCE
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <stdatomic.h>
#include "ringbuf.h"
#include "util.h"

#define N_ITEMS     2000
#define SOURCE_US   1000
#define PROCESS_US  2000
#define CAPACITY    128     // hard limit of q1
#define HIGH_MARK   32      // at or above this -> throttle the source
#define LOW_MARK    8       // at or below this -> release the source

static ringbuf_t q1, q2;
static long long latency[N_ITEMS];
static atomic_int sink_done = 0;
static pthread_t source_tid;

// Set by the signal handler, read by the source thread.
// sig_atomic_t is the only type that is safe to share with a handler.
static volatile sig_atomic_t throttled = 0;

// Signal handler: keep it tiny. Only set a flag (async-signal-safe).
static void on_signal(int sig) {
    if (sig == SIGUSR1) throttled = 1;
    else if (sig == SIGUSR2) throttled = 0;
}

static void *source(void *arg) {
    // Install the handler (this runs for signals sent to THIS thread)
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);

    for (int i = 0; i < N_ITEMS; i++) {
        while (throttled) usleep(200);               // paused by SIGUSR1
        item_t it = { .id = i, .t_created_ns = now_ns() };  // made only when allowed
        rb_push(&q1, it);
        usleep(SOURCE_US);
    }
    return NULL;
}

static void *process(void *arg) {
    int sent_throttle = 0;       // are we currently telling source to stop?
    int n_throttle = 0, n_release = 0;
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = rb_pop(&q1);

        size_t depth = rb_count(&q1);
        if (!sent_throttle && depth >= HIGH_MARK) {
            pthread_kill(source_tid, SIGUSR1);       // throttle
            sent_throttle = 1; n_throttle++;
        } else if (sent_throttle && depth <= LOW_MARK) {
            pthread_kill(source_tid, SIGUSR2);       // release
            sent_throttle = 0; n_release++;
        }

        usleep(PROCESS_US);
        rb_push(&q2, it);
    }
    printf("throttle signals sent: %d, release signals sent: %d\n",
           n_throttle, n_release);
    return NULL;
}

static void *sink(void *arg) {
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = rb_pop(&q2);
        latency[i] = now_ns() - it.t_created_ns;
    }
    atomic_store(&sink_done, 1);
    return NULL;
}

int main(void) {
    rb_init(&q1, CAPACITY);
    rb_init(&q2, CAPACITY);

    pthread_t tp, tk;
    long long t0 = now_ns();
    pthread_create(&source_tid, NULL, source,  NULL);
    pthread_create(&tp, NULL, process, NULL);
    pthread_create(&tk, NULL, sink,    NULL);

    while (!atomic_load(&sink_done)) {
        usleep(500000);
        printf("t=%.1fs  q1 depth=%zu  throttled=%d\n",
               (now_ns() - t0) / 1e9, rb_count(&q1), (int)throttled);
    }
    pthread_join(source_tid, NULL); pthread_join(tp, NULL); pthread_join(tk, NULL);

    print_latency_stats(latency, N_ITEMS);
    rb_destroy(&q1); rb_destroy(&q2);
    return 0;
}
