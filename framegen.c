// FRAME-GENERATION MODEL + SMOOTHNESS TEST
//
//  Game/Render --q1--> FrameGen --q2--> Display
//   (60 fps)         (slow stage)       (120 Hz refresh, fixed ticks)
//
// FrameGen takes each real frame, makes an in-between (generated) frame,
// and outputs BOTH: generated first, then the real one. That is exactly why
// interpolation adds delay: a real frame is shown one refresh later.
// The display wakes every refresh tick; if no new frame is ready it must
// repeat the old one (a "missed refresh" = visible stutter).
//
// Scenarios: smooth, spikes, overload, and "intensive" - a scripted heavy-graphics
// sequence (calm -> scene ramp-up -> sustained heavy combat with shader-compile
// hitches -> asset-streaming burst -> recovery -> calm) laid out over the run.
//
// Usage: ./framegen <nobp|bp> <smooth|spikes|overload|intensive> [seconds] [outdir] [high_mark]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <math.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include "ringbuf.h"
#include "util.h"

#define RENDER_NS    16666667LL     // game renders 60 real frames/s
#define REFRESH_NS    8333333LL     // display refreshes at 120 Hz
#define HITCH_NS     25000000LL     // gap between new frames longer than this = hitch
#define Q1_BP        64
#define Q1_NOBP      4096
#define Q2_CAP       6              // small "present queue" before the display
#define LOW_DIV      3              // low mark = high / 3 (min 1)
#define MAX_OUT      9000
#define SAMPLE_US    50000

enum { SMOOTH, SPIKES, OVERLOAD, INTENSIVE };
static int use_bp = 0, scenario = SMOOTH, duration_s = 10;
static atomic_int high_mark = 3, low_mark = 1;
static ringbuf_t q1, q2;
static int g_live = 0;
static long long g_t0 = 0;

/* results recorded by the display thread */
static long long out_t[MAX_OUT], out_lat[MAX_OUT], out_int[MAX_OUT]; static unsigned char out_gen[MAX_OUT];
static int n_out = 0;
static long long miss_t[MAX_OUT]; static int n_miss = 0;
static long long ticks = 0;
static atomic_int display_done = 0;
static atomic_llong last_lat_ns = 0;
static long long t_display_end = 0;
static int rendered = 0;
static size_t peak_q1 = 0;
static int n_throttle = 0, n_release = 0;

static void sleep_until(long long t_ns) {
    struct timespec ts = { t_ns / 1000000000LL, t_ns % 1000000000LL };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

/* ---------- gate + control thread (same design as pipeline.c) ---------- */
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  gate_cv   = PTHREAD_COND_INITIALIZER;
static int gate_throttled = 0;
static void gate_wait(void) {
    pthread_mutex_lock(&gate_lock);
    while (gate_throttled) pthread_cond_wait(&gate_cv, &gate_lock);
    pthread_mutex_unlock(&gate_lock);
}
static void gate_set(int v) {
    pthread_mutex_lock(&gate_lock);
    gate_throttled = v;
    if (!v) pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_lock);
}
static int gate_get(void) { pthread_mutex_lock(&gate_lock); int v = gate_throttled; pthread_mutex_unlock(&gate_lock); return v; }

static void *control(void *arg) {
    sigset_t set; sigemptyset(&set);
    sigaddset(&set, SIGUSR1); sigaddset(&set, SIGUSR2); sigaddset(&set, SIGTERM);
    siginfo_t info;
    for (;;) {
        int sig = sigwaitinfo(&set, &info);
        if (sig < 0) { if (errno == EINTR) continue; break; }
        if (sig == SIGTERM) break;
        if (sig == SIGUSR1) { gate_set(1); n_throttle++;
            if (g_live) { printf("E,%.3f,THROTTLE,%d\n", (now_ns() - g_t0) / 1e9, info.si_value.sival_int); fflush(stdout); } }
        else { gate_set(0); n_release++;
            if (g_live) { printf("E,%.3f,RELEASE,%d\n", (now_ns() - g_t0) / 1e9, info.si_value.sival_int); fflush(stdout); } }
    }
    return NULL;
}
static void send_ctl(int sig, int depth) {
    union sigval v; v.sival_int = depth;
    if (sigqueue(getpid(), sig, v) != 0) perror("sigqueue");
}

/* ---------- stages ---------- */
static void *render(void *arg) {                       // the "game"
    long long next = now_ns();
    int n = 0;
    while ((now_ns() - g_t0) < (long long)duration_s * 1000000000LL) {
        sleep_until(next);
        if (use_bp) {
            long long w = now_ns();
            gate_wait();                                // paused by SIGUSR1
            if (now_ns() - w > 1000000LL) next = now_ns();   // after a pause: no catch-up burst
        }
        item_t it = { .id = n++, .t_created_ns = now_ns() };   // input sampled now
        rb_push(&q1, it);
        rendered++;
        next += RENDER_NS;
    }
    item_t end = { .id = -1, .t_created_ns = 0 };
    rb_push(&q1, end);
    return NULL;
}

/* Intensive GFX sequence: the GPU cost of frame generation follows a scripted timeline
 * (fraction f of the run), as if the player moved through a demanding game scene.
 * Cost is a function of scene time, not frame number, so nobp and bp face the same load.
 *   0-15%   calm          8 ms    menu / exploration
 *  15-30%   ramp-up       8->18   heavy scene loading in (lerp)
 *  30-60%   heavy combat  15-21   particles, RT, plus a 45 ms shader-compile hitch every 40 frames
 *  60-70%   streaming     35 ms   asset-streaming burst, ~2x the frame budget
 *  70-85%   recovery      12 ms
 *  85-100%  calm          9 ms
 * Heavy-phase average (~18 ms) exceeds the 16.7 ms game frame interval, so queues grow. */
static long long intensive_cost_ns(int n, double f) {
    double jitter = (double)(((unsigned)n * 2654435761u >> 16) % 1000) / 1000.0;   // deterministic 0..1
    double ms;
    if      (f < 0.15) ms = 8.0;
    else if (f < 0.30) ms = 8.0 + (f - 0.15) / 0.15 * 10.0;
    else if (f < 0.60) ms = (n % 40 == 39) ? 45.0 : 15.0 + jitter * 6.0;
    else if (f < 0.70) ms = 35.0;
    else if (f < 0.85) ms = 12.0;
    else               ms = 9.0;
    return (long long)(ms * 1e6);
}

static long long fg_cost_ns(int n) {
    if (scenario == SMOOTH)  return 10000000LL;                          // 10 ms: easily keeps up
    if (scenario == SPIKES)  return ((n % 120) >= 108) ? 30000000LL      // 12 slow frames every 120
                                                      : 10000000LL;      // (average 12 ms)
    if (scenario == INTENSIVE) {
        double f = (double)(now_ns() - g_t0) / ((double)duration_s * 1e9);
        return intensive_cost_ns(n, f < 0 ? 0 : f > 1 ? 1 : f);
    }
    return 20000000LL;                                                    // overload: 20 ms > 16.7 ms
}

static void *framegen(void *arg) {
    long long prev_t = 0; int sent_throttle = 0;
    for (;;) {
        item_t r = rb_pop(&q1);
        if (r.id < 0) { rb_push(&q2, r); break; }
        int n = r.id;
        size_t depth = rb_count(&q1);
        if (depth + 1 > peak_q1) peak_q1 = depth + 1;
        if (use_bp) {
            if (!sent_throttle && (int)depth >= atomic_load(&high_mark)) { send_ctl(SIGUSR1, (int)depth); sent_throttle = 1; }
            else if (sent_throttle && (int)depth <= atomic_load(&low_mark)) { send_ctl(SIGUSR2, (int)depth); sent_throttle = 0; }
        }
        usleep(fg_cost_ns(n) / 1000);                   // "GPU work" for the generated frame
        if (n > 0) {                                    // generated frame sits halfway in time
            item_t g = { .id = n * 2 + 1, .t_created_ns = (prev_t + r.t_created_ns) / 2 };
            rb_push(&q2, g);
        }
        item_t real = { .id = n * 2, .t_created_ns = r.t_created_ns };
        rb_push(&q2, real);
        prev_t = r.t_created_ns;
    }
    return NULL;
}

static void *display(void *arg) {                      // fixed refresh ticks
    long long next = now_ns() + REFRESH_NS, last_new = 0;
    for (;;) {
        sleep_until(next); next += REFRESH_NS;
        ticks++;
        item_t it;
        long long now = now_ns();
        if (rb_try_pop(&q2, &it)) {
            if (it.id < 0) break;
            long long lat = now - it.t_created_ns;            // input -> screen
            long long iv  = last_new ? now - last_new : 0;    // gap since previous NEW frame
            if (n_out < MAX_OUT) { out_t[n_out] = now - g_t0; out_lat[n_out] = lat; out_int[n_out] = iv; out_gen[n_out] = (it.id & 1); n_out++; }
            last_new = now;
            atomic_store(&last_lat_ns, lat);
            if (g_live) { printf("F,%.4f,%.2f,%.2f,%d\n", (now - g_t0) / 1e9, lat / 1e6, iv / 1e6, it.id & 1); fflush(stdout); }
        } else {                                                // nothing new: repeat old frame
            if (n_miss < MAX_OUT) miss_t[n_miss++] = now - g_t0;
            if (g_live) { printf("X,%.4f\n", (now - g_t0) / 1e9); fflush(stdout); }
        }
    }
    t_display_end = now_ns();
    atomic_store(&display_done, 1);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <nobp|bp> <smooth|spikes|overload|intensive> [seconds] [outdir] [high_mark]\n", argv[0]); return 1; }
    use_bp   = strcmp(argv[1], "bp") == 0;
    scenario = strcmp(argv[2], "spikes") == 0 ? SPIKES : strcmp(argv[2], "overload") == 0 ? OVERLOAD
             : strcmp(argv[2], "intensive") == 0 ? INTENSIVE : SMOOTH;
    duration_s = argc > 3 ? atoi(argv[3]) : 10; if (duration_s < 3) duration_s = 3; if (duration_s > 30) duration_s = 30;
    const char *outdir = argc > 4 ? argv[4] : "results/frame";
    if (argc > 5) { int h = atoi(argv[5]); if (h < 2) h = 2; atomic_store(&high_mark, h); atomic_store(&low_mark, h / LOW_DIV < 1 ? 1 : h / LOW_DIV); }
    g_live = getenv("PIPE_LIVE") != NULL;
    mkdir("results", 0755); mkdir(outdir, 0755);
    const char *mode = use_bp ? "bp" : "nobp", *scn = scenario == SMOOTH ? "smooth" : scenario == SPIKES ? "spikes" : scenario == INTENSIVE ? "intensive" : "overload";

    sigset_t set; sigemptyset(&set);
    sigaddset(&set, SIGUSR1); sigaddset(&set, SIGUSR2); sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    rb_init(&q1, use_bp ? Q1_BP : Q1_NOBP);
    rb_init(&q2, Q2_CAP);

    pthread_t tc, tr, tf, td;
    g_t0 = now_ns();
    if (use_bp) pthread_create(&tc, NULL, control, NULL);
    pthread_create(&td, NULL, display,  NULL);
    pthread_create(&tf, NULL, framegen, NULL);
    pthread_create(&tr, NULL, render,   NULL);

    while (!atomic_load(&display_done)) {
        usleep(SAMPLE_US);
        if (g_live) { printf("S,%.3f,%zu,%zu,%d\n", (now_ns() - g_t0) / 1e9, rb_count(&q1), rb_count(&q2), gate_get()); fflush(stdout); }
    }
    pthread_join(tr, NULL); pthread_join(tf, NULL); pthread_join(td, NULL);
    if (use_bp) { kill(getpid(), SIGTERM); pthread_join(tc, NULL); }

    /* ---------- metrics ---------- */
    long long *lat = malloc(sizeof(long long) * (n_out + 1)), *iv = malloc(sizeof(long long) * (n_out + 1));
    int nl = 0, ni = 0, hitches = 0; double sum = 0, sumsq = 0;
    for (int i = 0; i < n_out; i++) {
        lat[nl++] = out_lat[i];
        if (out_int[i] > 0) { iv[ni++] = out_int[i]; sum += out_int[i] / 1e6; sumsq += (out_int[i] / 1e6) * (out_int[i] / 1e6);
                              if (out_int[i] > HITCH_NS) hitches++; }
    }
    qsort(lat, nl, sizeof(long long), cmp_ll); qsort(iv, ni, sizeof(long long), cmp_ll);
    double l50 = lat[nl / 2] / 1e6, l95 = lat[(int)(nl * 0.95)] / 1e6, l99 = lat[(int)(nl * 0.99)] / 1e6, lmax = lat[nl - 1] / 1e6;
    double mean = ni ? sum / ni : 0, sd = ni ? sqrt(fmax(0, sumsq / ni - mean * mean)) : 0;
    double p99iv = ni ? iv[(int)(ni * 0.99)] / 1e6 : 0, low1fps = p99iv > 0 ? 1000.0 / p99iv : 0;
    double elapsed = (t_display_end - g_t0) / 1e9;
    double fps_out = n_out / elapsed, game_fps = rendered / (double)duration_s;
    double miss_pct = ticks ? 100.0 * n_miss / ticks : 0;

    char path[300];
    snprintf(path, sizeof path, "%s/%s_%s_frames.csv", outdir, mode, scn);
    FILE *f = fopen(path, "w");
    fprintf(f, "t_s,latency_ms,interval_ms,generated\n");
    for (int i = 0; i < n_out; i++) fprintf(f, "%.4f,%.2f,%.2f,%d\n", out_t[i] / 1e9, out_lat[i] / 1e6, out_int[i] / 1e6, out_gen[i]);
    fclose(f);

    snprintf(path, sizeof path, "%s/summary.csv", outdir);
    f = fopen(path, "a"); fseek(f, 0, SEEK_END);
    if (ftell(f) == 0) fprintf(f, "mode,scenario,lat_p50_ms,lat_p95_ms,lat_p99_ms,lat_max_ms,displayed_fps,game_fps,missed_refresh_pct,hitches,frame_time_jitter_ms,one_pct_low_fps,peak_q1,throttles\n");
    fprintf(f, "%s,%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.2f,%.1f,%zu,%d\n", mode, scn, l50, l95, l99, lmax, fps_out, game_fps, miss_pct, hitches, sd, low1fps, peak_q1, n_throttle);
    fclose(f);

    if (g_live) {
        printf("R,%s,%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.2f,%.1f,%zu,%d\n", mode, scn, l50, l95, l99, lmax, fps_out, game_fps, miss_pct, hitches, sd, low1fps, peak_q1, n_throttle);
        fflush(stdout);
    } else {
        printf("%-5s %-8s latency p50=%.0f p99=%.0f max=%.0f ms | shown=%.0f fps game=%.0f fps | missed refresh=%.1f%% hitches=%d jitter=%.2fms 1%%low=%.0ffps | peak_q1=%zu throttles=%d\n",
               mode, scn, l50, l99, lmax, fps_out, game_fps, miss_pct, hitches, sd, low1fps, peak_q1, n_throttle);
    }
    rb_destroy(&q1); rb_destroy(&q2);
    return 0;
}
