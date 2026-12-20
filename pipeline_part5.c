// PART 4 + 5: pipeline with a dedicated signal-control thread (sigwaitinfo)
// and metrics output (CSV) so we can compare "nobp" vs "bp".
//
// Usage: ./pipeline <nobp|bp> <steady|bursty> [process_us] [outdir]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include "ringbuf.h"
#include "util.h"

#define N_ITEMS        2000
#define CAPACITY_BP    128      // bounded queue when backpressure is ON
#define CAPACITY_NOBP  4096     // "unbounded" queue when it is OFF
#define HIGH_MARK      32
#define LOW_MARK       8
#define SAMPLE_US      50000    // sample queue depth every 50 ms
#define MAX_SAMPLES    4000

typedef struct { int use_bp, bursty, process_us; const char *outdir; } config_t;
static config_t cfg;

static ringbuf_t q1, q2;
static long long latency_ns[N_ITEMS];
static atomic_int sink_done = 0;
static long long t_done_ns = 0;
static size_t peak_depth = 0;
static int n_throttle = 0, n_release = 0;     // counted by the control thread

/* ---------- the "gate": lets the source pause/resume without polling ---------- */
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  gate_cv   = PTHREAD_COND_INITIALIZER;
static int gate_throttled = 0;

static void gate_wait(void) {                  // called by the source
    pthread_mutex_lock(&gate_lock);
    while (gate_throttled) pthread_cond_wait(&gate_cv, &gate_lock);
    pthread_mutex_unlock(&gate_lock);
}
static void gate_set(int throttled) {          // called by the control thread
    pthread_mutex_lock(&gate_lock);
    gate_throttled = throttled;
    if (!throttled) pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_lock);
}
static int gate_get(void) {
    pthread_mutex_lock(&gate_lock);
    int v = gate_throttled;
    pthread_mutex_unlock(&gate_lock);
    return v;
}

/* ---------- control thread: the ONLY thread that receives signals ---------- */
static void *control(void *arg) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);   // throttle
    sigaddset(&set, SIGUSR2);   // release
    sigaddset(&set, SIGTERM);   // shut down
    siginfo_t info;
    for (;;) {
        int sig = sigwaitinfo(&set, &info);    // sleeps until a signal arrives
        if (sig < 0) { if (errno == EINTR) continue; break; }
        if (sig == SIGTERM) break;
        if (sig == SIGUSR1) { gate_set(1); n_throttle++; }
        else                { gate_set(0); n_release++;  }
        // info.si_value.sival_int = queue depth sent along by sigqueue()
    }
    return NULL;
}

static void send_ctl(int sig, int depth) {
    union sigval v; v.sival_int = depth;
    if (sigqueue(getpid(), sig, v) != 0) perror("sigqueue");
}

/* ---------- pipeline stages ---------- */
static int source_delay_us(int i) {
    if (!cfg.bursty) return 1000;                       // steady: 1 item / ms
    return ((i / 200) % 2 == 0) ? 500 : 3000;           // bursty: fast 200, slow 200
}

static void *source(void *arg) {
    for (int i = 0; i < N_ITEMS; i++) {
        if (cfg.use_bp) gate_wait();                    // paused while throttled
        item_t it = { .id = i, .t_created_ns = now_ns() };
        rb_push(&q1, it);
        usleep(source_delay_us(i));
    }
    return NULL;
}

static void *process(void *arg) {
    int sent_throttle = 0;
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = rb_pop(&q1);
        size_t depth = rb_count(&q1);
        if (depth + 1 > peak_depth) peak_depth = depth + 1;
        if (cfg.use_bp) {
            if (!sent_throttle && depth >= HIGH_MARK) { send_ctl(SIGUSR1, (int)depth); sent_throttle = 1; }
            else if (sent_throttle && depth <= LOW_MARK) { send_ctl(SIGUSR2, (int)depth); sent_throttle = 0; }
        }
        usleep(cfg.process_us);
        rb_push(&q2, it);
    }
    return NULL;
}

static void *sink(void *arg) {
    for (int i = 0; i < N_ITEMS; i++) {
        item_t it = rb_pop(&q2);
        latency_ns[i] = now_ns() - it.t_created_ns;
    }
    t_done_ns = now_ns();
    atomic_store(&sink_done, 1);
    return NULL;
}

/* ---------- main: set up, observe, write results ---------- */
static double q_t[MAX_SAMPLES]; static int q_d[MAX_SAMPLES], q_g[MAX_SAMPLES]; static int n_samples = 0;

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <nobp|bp> <steady|bursty> [process_us] [outdir]\n", argv[0]); return 1; }
    cfg.use_bp     = strcmp(argv[1], "bp") == 0;
    cfg.bursty     = strcmp(argv[2], "bursty") == 0;
    cfg.process_us = argc > 3 ? atoi(argv[3]) : 2000;
    cfg.outdir     = argc > 4 ? argv[4] : "results";
    mkdir(cfg.outdir, 0755);
    const char *mode = cfg.use_bp ? "bp" : "nobp", *wl = cfg.bursty ? "bursty" : "steady";

    // Block the control signals in THIS thread BEFORE creating others.
    // New threads inherit the mask, so only the control thread (which
    // uses sigwaitinfo) will ever consume them.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1); sigaddset(&set, SIGUSR2); sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    rb_init(&q1, cfg.use_bp ? CAPACITY_BP : CAPACITY_NOBP);
    rb_init(&q2, CAPACITY_BP);

    pthread_t tc, ts, tp, tk;
    long long t0 = now_ns();
    if (cfg.use_bp) pthread_create(&tc, NULL, control, NULL);
    pthread_create(&ts, NULL, source,  NULL);
    pthread_create(&tp, NULL, process, NULL);
    pthread_create(&tk, NULL, sink,    NULL);

    while (!atomic_load(&sink_done) && n_samples < MAX_SAMPLES) {
        usleep(SAMPLE_US);
        q_t[n_samples] = (now_ns() - t0) / 1e9;
        q_d[n_samples] = (int)rb_count(&q1);
        q_g[n_samples] = gate_get();
        n_samples++;
    }
    pthread_join(ts, NULL); pthread_join(tp, NULL); pthread_join(tk, NULL);
    if (cfg.use_bp) { kill(getpid(), SIGTERM); pthread_join(tc, NULL); }

    // ---- write per-run CSVs ----
    char path[256];
    snprintf(path, sizeof path, "%s/%s_%s_queue.csv", cfg.outdir, mode, wl);
    FILE *f = fopen(path, "w");
    fprintf(f, "t_s,q1_depth,throttled\n");
    for (int i = 0; i < n_samples; i++) fprintf(f, "%.3f,%d,%d\n", q_t[i], q_d[i], q_g[i]);
    fclose(f);

    snprintf(path, sizeof path, "%s/%s_%s_latency.csv", cfg.outdir, mode, wl);
    f = fopen(path, "w");
    fprintf(f, "id,latency_ms\n");
    for (int i = 0; i < N_ITEMS; i++) fprintf(f, "%d,%.3f\n", i, latency_ns[i] / 1e6);
    fclose(f);

    // ---- summary row ----
    qsort(latency_ns, N_ITEMS, sizeof(long long), cmp_ll);
    double elapsed = (t_done_ns - t0) / 1e9;
    double p50 = latency_ns[N_ITEMS / 2] / 1e6, p95 = latency_ns[(int)(N_ITEMS * 0.95)] / 1e6;
    double p99 = latency_ns[(int)(N_ITEMS * 0.99)] / 1e6, pmax = latency_ns[N_ITEMS - 1] / 1e6;

    snprintf(path, sizeof path, "%s/summary.csv", cfg.outdir);
    f = fopen(path, "a");
    fseek(f, 0, SEEK_END);
    if (ftell(f) == 0)
        fprintf(f, "mode,workload,items,elapsed_s,throughput_per_s,p50_ms,p95_ms,p99_ms,max_ms,peak_q1,throttles\n");
    fprintf(f, "%s,%s,%d,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%zu,%d\n",
            mode, wl, N_ITEMS, elapsed, N_ITEMS / elapsed, p50, p95, p99, pmax, peak_depth, n_throttle);
    fclose(f);

    printf("%-5s %-7s  throughput=%.0f/s  p50=%.1fms  p95=%.1fms  p99=%.1fms  max=%.1fms  peak_q1=%zu  throttles=%d\n",
           mode, wl, N_ITEMS / elapsed, p50, p95, p99, pmax, peak_depth, n_throttle);

    rb_destroy(&q1); rb_destroy(&q2);
    return 0;
}
