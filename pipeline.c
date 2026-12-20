// PART 4 + 5 + 6: pipeline with a signal-control thread (sigwaitinfo),
// metrics output (CSV), and an ADAPTIVE watermark controller (timer signal).
//
// Usage: ./pipeline <nobp|bp|adapt> <steady|bursty> [process_us] [outdir]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include "ringbuf.h"
#include "util.h"

#define MAX_ITEMS      20000
static int n_items = 2000;       // can be changed with env PIPE_ITEMS
#define CAPACITY_BP    128      // bounded queue when backpressure is ON
#define CAPACITY_NOBP  4096     // "unbounded" queue when it is OFF
#define HIGH_START     32       // starting high watermark
#define HIGH_MIN       16       // adaptive limits
#define HIGH_MAX       96
#define TICK_MS        100      // controller wakes every 100 ms (SIGALRM)
#define LAT_BUDGET_MS  110.0    // if the worst latency in a tick goes above this, shrink the queue
#define STARVE_FRAC    0.10     // if the process stage idles >10% of a tick, allow more queue
#define SAMPLE_US      50000    // sample queue depth every 50 ms
#define MAX_SAMPLES    4000

typedef struct { int use_bp, adaptive, bursty, process_us; const char *outdir; } config_t;
static config_t cfg;

static ringbuf_t q1, q2;
static long long latency_ns[MAX_ITEMS];
static atomic_int sink_done = 0;
static long long t_done_ns = 0;
static size_t peak_depth = 0;
static int g_live = 0;                 // PIPE_LIVE=1 -> stream live lines to stdout for the GUI
static long long g_t0 = 0;
static int n_throttle = 0, n_release = 0;     // counted by the control thread

// Adaptive state: written by the control thread, read by the other threads.
static atomic_int high_mark = HIGH_START;
static atomic_int low_mark  = HIGH_START / 4;
static atomic_llong wait_ns  = 0;     // time the process stage spent waiting for input
static atomic_llong lat_max  = 0;     // worst latency of items finished this tick
static int n_up = 0, n_down = 0;      // how often the controller grew / shrank the queue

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
    sigaddset(&set, SIGALRM);   // timer tick (adaptive mode only)
    sigaddset(&set, SIGTERM);   // shut down
    siginfo_t info;
    for (;;) {
        int sig = sigwaitinfo(&set, &info);
        if (sig < 0) { if (errno == EINTR) continue; break; }
        if (sig == SIGTERM) break;
        if (sig == SIGUSR1) { gate_set(1); n_throttle++;
            if (g_live) { printf("E,%.3f,THROTTLE,%d\n", (now_ns() - g_t0) / 1e9, info.si_value.sival_int); fflush(stdout); } }
        else if (sig == SIGUSR2) { gate_set(0); n_release++;
            if (g_live) { printf("E,%.3f,RELEASE,%d\n", (now_ns() - g_t0) / 1e9, info.si_value.sival_int); fflush(stdout); } }
        else if (sig == SIGALRM) {
            // --- PART 6: adjust the watermarks from what we measured ---
            long long w  = atomic_exchange(&wait_ns, 0);
            long long lm = atomic_exchange(&lat_max, 0);
            double starve = (double)w / (TICK_MS * 1e6);          // fraction of tick spent idle
            double worst_ms = lm / 1e6;                           // worst latency this tick
            int hi = atomic_load(&high_mark);
            if (worst_ms > LAT_BUDGET_MS)                                  { hi -= 4; n_down++; }   // over budget: shrink
            else if (starve > STARVE_FRAC && worst_ms < 0.8 * LAT_BUDGET_MS) { hi += 4; n_up++;   }   // starving and room left: grow
            if (hi < HIGH_MIN) hi = HIGH_MIN;
            if (hi > HIGH_MAX) hi = HIGH_MAX;
            atomic_store(&high_mark, hi);
            atomic_store(&low_mark, hi / 4);
        }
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
    for (int i = 0; i < n_items; i++) {
        if (cfg.use_bp) gate_wait();                    // paused while throttled
        item_t it = { .id = i, .t_created_ns = now_ns() };
        rb_push(&q1, it);
        usleep(source_delay_us(i));
    }
    return NULL;
}

static void *process(void *arg) {
    int sent_throttle = 0;
    for (int i = 0; i < n_items; i++) {
        long long tw = now_ns();
        item_t it = rb_pop(&q1);
        atomic_fetch_add(&wait_ns, now_ns() - tw);       // time spent waiting for input
        size_t depth = rb_count(&q1);
        if (depth + 1 > peak_depth) peak_depth = depth + 1;
        if (cfg.use_bp) {
            if (!sent_throttle && (int)depth >= atomic_load(&high_mark)) { send_ctl(SIGUSR1, (int)depth); sent_throttle = 1; }
            else if (sent_throttle && (int)depth <= atomic_load(&low_mark)) { send_ctl(SIGUSR2, (int)depth); sent_throttle = 0; }
        }
        usleep(cfg.process_us);
        rb_push(&q2, it);
    }
    return NULL;
}

static void *sink(void *arg) {
    for (int i = 0; i < n_items; i++) {
        item_t it = rb_pop(&q2);
        latency_ns[i] = now_ns() - it.t_created_ns;
        long long cur = atomic_load(&lat_max);
        while (latency_ns[i] > cur && !atomic_compare_exchange_weak(&lat_max, &cur, latency_ns[i])) {}
    }
    t_done_ns = now_ns();
    atomic_store(&sink_done, 1);
    return NULL;
}

/* ---------- main: set up, observe, write results ---------- */
static double q_t[MAX_SAMPLES]; static int q_d[MAX_SAMPLES], q_g[MAX_SAMPLES], q_h[MAX_SAMPLES]; static int n_samples = 0;

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <nobp|bp> <steady|bursty> [process_us] [outdir]\n", argv[0]); return 1; }
    cfg.adaptive   = strcmp(argv[1], "adapt") == 0;
    cfg.use_bp     = cfg.adaptive || strcmp(argv[1], "bp") == 0;
    cfg.bursty     = strcmp(argv[2], "bursty") == 0;
    cfg.process_us = argc > 3 ? atoi(argv[3]) : 2000;
    cfg.outdir     = argc > 4 ? argv[4] : "results";
    if (argc > 5) { int h = atoi(argv[5]); atomic_store(&high_mark, h); atomic_store(&low_mark, h / 4); }
    if (getenv("PIPE_ITEMS")) { n_items = atoi(getenv("PIPE_ITEMS")); if (n_items < 200) n_items = 200; if (n_items > MAX_ITEMS) n_items = MAX_ITEMS; }
    g_live = getenv("PIPE_LIVE") != NULL;
    mkdir(cfg.outdir, 0755);
    const char *mode = cfg.adaptive ? "adapt" : (cfg.use_bp ? "bp" : "nobp"), *wl = cfg.bursty ? "bursty" : "steady";

    // Block the control signals in THIS thread BEFORE creating others.
    // New threads inherit the mask, so only the control thread (which
    // uses sigwaitinfo) will ever consume them.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1); sigaddset(&set, SIGUSR2); sigaddset(&set, SIGTERM); sigaddset(&set, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    rb_init(&q1, cfg.use_bp ? CAPACITY_BP : CAPACITY_NOBP);
    rb_init(&q2, CAPACITY_BP);

    pthread_t tc, ts, tp, tk;
    long long t0 = now_ns();
    g_t0 = t0;
    if (cfg.use_bp) pthread_create(&tc, NULL, control, NULL);

    // PART 6: a POSIX timer that delivers SIGALRM to the control thread every TICK_MS
    timer_t timer;
    if (cfg.adaptive) {
        struct sigevent sev = {0};
        sev.sigev_notify = SIGEV_SIGNAL;
        sev.sigev_signo  = SIGALRM;
        timer_create(CLOCK_MONOTONIC, &sev, &timer);
        struct itimerspec its = { .it_interval = { 0, TICK_MS * 1000000L },
                                  .it_value    = { 0, TICK_MS * 1000000L } };
        timer_settime(timer, 0, &its, NULL);
    }
    pthread_create(&ts, NULL, source,  NULL);
    pthread_create(&tp, NULL, process, NULL);
    pthread_create(&tk, NULL, sink,    NULL);

    while (!atomic_load(&sink_done) && n_samples < MAX_SAMPLES) {
        usleep(SAMPLE_US);
        q_t[n_samples] = (now_ns() - t0) / 1e9;
        q_d[n_samples] = (int)rb_count(&q1);
        q_g[n_samples] = gate_get();
        q_h[n_samples] = atomic_load(&high_mark);
        if (g_live) { printf("S,%.3f,%d,%d,%d\n", q_t[n_samples], q_d[n_samples], q_g[n_samples], q_h[n_samples]); fflush(stdout); }
        n_samples++;
    }
    pthread_join(ts, NULL); pthread_join(tp, NULL); pthread_join(tk, NULL);
    if (cfg.adaptive) timer_delete(timer);
    if (cfg.use_bp) { kill(getpid(), SIGTERM); pthread_join(tc, NULL); }

    // ---- write per-run CSVs ----
    char path[256];
    snprintf(path, sizeof path, "%s/%s_%s_queue.csv", cfg.outdir, mode, wl);
    FILE *f = fopen(path, "w");
    fprintf(f, "t_s,q1_depth,throttled,high_mark\n");
    for (int i = 0; i < n_samples; i++) fprintf(f, "%.3f,%d,%d,%d\n", q_t[i], q_d[i], q_g[i], q_h[i]);
    fclose(f);

    snprintf(path, sizeof path, "%s/%s_%s_latency.csv", cfg.outdir, mode, wl);
    f = fopen(path, "w");
    fprintf(f, "id,latency_ms\n");
    for (int i = 0; i < n_items; i++) fprintf(f, "%d,%.3f\n", i, latency_ns[i] / 1e6);
    fclose(f);

    // ---- summary row ----
    qsort(latency_ns, n_items, sizeof(long long), cmp_ll);
    double elapsed = (t_done_ns - t0) / 1e9;
    double p50 = latency_ns[n_items / 2] / 1e6, p95 = latency_ns[(int)(n_items * 0.95)] / 1e6;
    double p99 = latency_ns[(int)(n_items * 0.99)] / 1e6, pmax = latency_ns[n_items - 1] / 1e6;

    snprintf(path, sizeof path, "%s/summary.csv", cfg.outdir);
    f = fopen(path, "a");
    fseek(f, 0, SEEK_END);
    if (ftell(f) == 0)
        fprintf(f, "mode,workload,items,elapsed_s,throughput_per_s,p50_ms,p95_ms,p99_ms,max_ms,peak_q1,throttles,avg_high\n");
    double avg_high = 0; for (int i = 0; i < n_samples; i++) avg_high += q_h[i];
    avg_high = n_samples ? avg_high / n_samples : 0;
    fprintf(f, "%s,%s,%d,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%zu,%d,%.1f\n",
            mode, wl, n_items, elapsed, n_items / elapsed, p50, p95, p99, pmax, peak_depth, n_throttle, avg_high);
    fclose(f);

    if (g_live) {
        printf("R,%s,%s,%.0f,%.1f,%.1f,%.1f,%.1f,%zu,%d,%.0f\n", mode, wl, n_items / elapsed, p50, p95, p99, pmax, peak_depth, n_throttle, avg_high);
        fflush(stdout);
    } else
    printf("%-5s %-7s  throughput=%.0f/s  p50=%.1fms  p95=%.1fms  p99=%.1fms  max=%.1fms  peak_q1=%zu  throttles=%d  avg_high=%.0f\n",
           mode, wl, n_items / elapsed, p50, p95, p99, pmax, peak_depth, n_throttle, avg_high);

    rb_destroy(&q1); rb_destroy(&q2);
    return 0;
}
